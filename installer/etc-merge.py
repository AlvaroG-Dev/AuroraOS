#!/usr/bin/python3 -I
"""etc-merge: lleva a /etc los cambios de una actualizacion sin perder nada del usuario.

  etc-merge status     que haria (no escribe)
  etc-merge apply      lo hace (copia de seguridad previa)
  etc-merge rollback   deshace el ultimo apply (lo editado despues se respeta)

Compara tres versiones de cada fichero:
  nueva   /usr/share/aurora/etc/F        la que trae el sistema (va en el paquete firmado)
  base    /data/update/etc-base/F        la que traia cuando se fusiono por ultima vez
  actual  /etc/F                         la que hay ahora
Reglas:
  - no existe y nunca la hubo        -> se crea
  - no existe pero la hubo           -> la borro el usuario: no se vuelve a crear
  - actual == base                   -> el usuario no la ha tocado: se actualiza
  - actual != base                   -> solo se anaden o cambian lineas que el usuario NO ha
                                        tocado; sus lineas ganan siempre y nunca se borra ninguna
  - distinta y sin base conocida     -> no se toca; la propuesta queda en etc-new/
  - passwd y group                   -> solo se anaden cuentas y grupos de sistema que falten
  - un fichero que el sistema deja de traer se queda donde esta
"""
import difflib, json, os, re, shutil, stat, sys, time

ROOT = os.environ.get("AURORA_UPDATE_ROOT", "")
STATE = os.environ.get("AURORA_UPDATE_STATE", "/data/update")
ETC, NEWD = ROOT + "/etc", ROOT + "/usr/share/aurora/etc"
BASE, BACK, PROP = STATE + "/etc-base", STATE + "/etc-backup", STATE + "/etc-new"
KEEP = 5  # copias de seguridad que se conservan

# Propios de cada equipo o generados: no se tocan aunque vinieran en el paquete.
NEVER = {"shadow", "gshadow", "fstab", "resolv.conf", "hostname", "machine-id", "localtime",
         "timezone", "ld.so.cache", "mtab", "sudo-nopasswd", "aurora/sandbox"}


def log(msg):
    print("[etc] " + msg)


def read(p):
    """Contenido, o None si no existe. Un enlace se compara por su destino."""
    try:
        if os.path.islink(p):
            return b"\0link\0" + os.fsencode(os.readlink(p))
        with open(p, "rb") as f:
            return f.read()
    except (FileNotFoundError, NotADirectoryError):
        return None


def write(p, data, like=None):
    """Sustituye p de forma atomica, con el modo y dueno de `like`."""
    os.makedirs(os.path.dirname(p), exist_ok=True)
    tmp = p + ".aurora-etc"
    if os.path.lexists(tmp):
        os.unlink(tmp)
    if data.startswith(b"\0link\0"):
        os.symlink(os.fsdecode(data[6:]), tmp)
    else:
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        st = os.stat(like) if like and os.path.exists(like) else None
        if st and os.geteuid() == 0:
            os.chown(tmp, st.st_uid, st.st_gid)
        os.chmod(tmp, stat.S_IMODE(st.st_mode) if st else 0o644)
    os.replace(tmp, p)


def text(b):
    if b is None or b"\0" in b:
        return None
    try:
        return b.decode("utf-8").splitlines(keepends=True)
    except UnicodeDecodeError:
        return None


KEY = re.compile(r"\s*([A-Za-z_][\w.:-]*)\s*(?:=|\s)")


def key(line):
    m = KEY.match(line)
    return m.group(1) if m else None


def merge3(base, new, cur):
    """Aplica base->new sobre cur. Devuelve (lineas, cambios hechos, cambios omitidos)."""
    pos = {}  # linea de base -> linea de cur, si sigue igual
    for a, b, n in difflib.SequenceMatcher(None, base, cur, autojunk=False).get_matching_blocks():
        for k in range(n):
            pos[a + k] = b + k
    kept = set(pos.values())
    ukeys = {key(l) for i, l in enumerate(cur) if i not in kept} - {None}  # lineas del usuario
    edits, done, skipped = [], 0, 0
    for op, i1, i2, j1, j2 in difflib.SequenceMatcher(None, base, new, autojunk=False).get_opcodes():
        if op == "equal":
            continue
        lines = new[j1:j2]
        if op == "delete":  # nunca se quitan lineas de un fichero que el usuario edita
            skipped += 1
            continue
        ok, nk = [key(l) for l in base[i1:i2]], [key(l) for l in lines]
        if op == "replace" and None not in ok + nk and len(set(ok)) == len(ok) and len(set(nk)) == len(nk):
            # Bloque de ajustes clave=valor: se decide uno a uno, no el bloque entero.
            p = pos[i1 - 1] + 1 if i1 - 1 in pos else None
            for k, l in zip(nk, lines):
                b = i1 + ok.index(k) if k in ok else None
                if b is not None and base[b] == l:
                    p = pos[b] + 1 if b in pos else p
                elif k in ukeys:
                    skipped += 1
                    p = next(i for i, c in enumerate(cur) if key(c) == k) + 1
                elif b is not None and b in pos:
                    edits.append((pos[b], pos[b] + 1, [l]))
                    p = pos[b] + 1
                    done += 1
                elif b is None and p is not None:
                    edits.append((p, p, [l]))
                    done += 1
                else:
                    skipped += 1
            skipped += sum(k not in nk for k in ok)
            continue
        if len(lines) < i2 - i1:  # sustituir por menos lineas tambien seria quitar
            skipped += 1
            continue
        if any(key(l) in ukeys for l in lines if key(l)):  # el usuario ya decidio ese ajuste
            skipped += 1
            continue
        if op == "replace":
            at = [pos.get(i) for i in range(i1, i2)]
            if None in at or at != list(range(at[0], at[0] + len(at))):
                skipped += 1
                continue
            edits.append((at[0], at[-1] + 1, lines))
        else:
            if i1 > 0 and i1 - 1 in pos:
                p = pos[i1 - 1] + 1
            elif i1 < len(base) and i1 in pos:
                p = pos[i1]
            elif not base:
                p = len(cur)
            else:
                skipped += 1
                continue
            if all(l in cur for l in lines):
                continue
            edits.append((p, p, lines))
        done += 1
    out = list(cur)
    # De abajo arriba. En un mismo punto, primero lo que sustituye y luego lo insertado, en orden.
    for _, a, b, lines in sorted(((n, *e) for n, e in enumerate(edits)),
                                 key=lambda e: (e[1], e[2], e[0]), reverse=True):
        if a == len(out) and out and not out[-1].endswith("\n"):
            out[-1] += "\n"
        if b < len(out) and lines and not lines[-1].endswith("\n"):
            lines = lines[:-1] + [lines[-1] + "\n"]
        out[a:b] = lines
    return out, done, skipped


def accounts(name, new, cur):
    """passwd/group: anade las entradas de sistema (id < 1000) que falten."""
    rows = [l.rstrip("\n").split(":") for l in cur if l.strip() and not l.startswith("#")]
    names, ids = {r[0] for r in rows}, {r[2] for r in rows if len(r) > 2}
    video = next((r[3] for r in rows if name == "group" and r[0] == "video" and len(r) > 3), "")
    out, added = list(cur), []
    for l in new:
        r = l.rstrip("\n").split(":")
        if len(r) < 4 or r[0] in names or not r[2].isdigit() or int(r[2]) >= 1000:
            continue
        if r[2] in ids:
            log(f"{name}: no anado {r[0]}, su numero {r[2]} ya esta en uso")
            continue
        if name == "group":
            r[3] = video if r[0] == "audio" else ""
        if out and not out[-1].endswith("\n"):
            out[-1] += "\n"
        out.append(":".join(r) + "\n")
        added.append(r[0])
    return out, added


def plan():
    """Lista de (ruta, contenido nuevo para /etc o None, descripcion, es propuesta)."""
    res, seen = [], []
    for d, _, fs in os.walk(NEWD):
        for f in fs:
            rel = os.path.relpath(os.path.join(d, f), NEWD)
            if rel not in NEVER and not f.endswith((".aurora-etc", ".aurora-new")):
                seen.append(rel)
    for rel in sorted(seen):
        new, cur, base = (read(os.path.join(x, rel)) for x in (NEWD, ETC, BASE))
        if cur == new:
            continue
        if rel in ("passwd", "group"):
            tn, tc = text(new), text(cur)
            if tn and tc:
                out, added = accounts(rel, tn, tc)
                if added:
                    res.append((rel, "".join(out).encode(), "anado " + ", ".join(added), False))
            continue
        if cur is None:
            if base is None:
                res.append((rel, new, "fichero nuevo", False))
            continue
        if base == new:
            continue  # nada nuevo desde la ultima vez: lo que difiere es del usuario
        if base is None:
            res.append((rel, None, "distinto y sin version de referencia: no lo toco", True))
            continue
        if cur == base:
            res.append((rel, new, "actualizado (no lo habias cambiado)", False))
            continue
        tb, tn, tc = text(base), text(new), text(cur)
        if None in (tb, tn, tc):
            res.append((rel, None, "lo has cambiado y no es texto: no lo toco", True))
            continue
        out, done, skipped = merge3(tb, tn, tc)
        data = "".join(out).encode()
        extra = f"; {skipped} sin aplicar para respetar lo tuyo" if skipped else ""
        if done and data != cur:
            res.append((rel, data, f"{done} cambios anadidos a tu version{extra}", bool(skipped)))
        else:
            res.append((rel, None, f"conservo tu version{extra}", True))
    return res, seen


def cmd_apply(dry):
    if not os.path.isdir(NEWD):
        return 0
    res, seen = plan()
    if dry:
        for rel, data, why, _ in res:
            log(f"/etc/{rel}: {why}")
        if not res:
            log("/etc al dia")
        return 0
    try:
        os.makedirs(BASE, exist_ok=True)
    except OSError as e:
        log(f"sin sitio donde guardar la referencia ({e}): /etc no se toca")
        return 0
    os.chmod(STATE, 0o755)
    writes = [(r, d, w) for r, d, w, _ in res if d is not None]
    bases = [r for r in seen if read(os.path.join(BASE, r)) != read(os.path.join(NEWD, r))]
    if writes or bases:
        # Primero la copia completa y su diario; hasta que estan en disco no cambia nada.
        os.makedirs(BACK, exist_ok=True)
        os.chmod(BACK, 0o700)
        bk = os.path.join(BACK, time.strftime("%Y%m%d-%H%M%S"))
        while os.path.exists(bk):
            bk += "x"
        os.makedirs(bk)
        j = {"files": [], "bases": []}
        import hashlib
        for rel, data, _ in writes:
            old = os.path.join(ETC, rel)
            had = os.path.lexists(old)
            if had:
                dst = os.path.join(bk, "etc", rel)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(old, dst, follow_symlinks=False)
                if os.geteuid() == 0 and not os.path.islink(old):
                    st = os.stat(old)
                    os.chown(dst, st.st_uid, st.st_gid)
            j["files"].append([rel, had, hashlib.sha256(data).hexdigest()])
        for rel in bases:
            had = os.path.lexists(os.path.join(BASE, rel))
            if had:
                dst = os.path.join(bk, "base", rel)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(os.path.join(BASE, rel), dst, follow_symlinks=False)
            j["bases"].append([rel, had])
        with open(os.path.join(bk, "journal.json"), "w") as f:
            json.dump(j, f)
            f.flush()
            os.fsync(f.fileno())
        os.sync()
    failed = set()
    for rel, data, why, prop in res:
        if prop:
            write(os.path.join(PROP, rel), read(os.path.join(NEWD, rel)))
            why += f" (version del sistema en {PROP}/{rel})"
        if data is not None:
            dst = os.path.join(ETC, rel)
            try:
                write(dst, data, dst if os.path.exists(dst) else os.path.join(NEWD, rel))
            except OSError as e:
                failed.add(rel)
                why = f"no se pudo escribir ({e}): queda como estaba"
        log(f"/etc/{rel}: {why}")
    for rel in bases:
        if rel not in failed:
            write(os.path.join(BASE, rel), read(os.path.join(NEWD, rel)))
    if any(r == "ld.so.conf" or r.startswith("ld.so.conf.d/") for r, _, _ in writes) and not ROOT:
        os.system("ldconfig 2>/dev/null")
    if os.path.isdir(BACK):
        for old in sorted(os.listdir(BACK))[:-KEEP]:
            shutil.rmtree(os.path.join(BACK, old), ignore_errors=True)
    os.sync()
    return 1 if failed else 0


def cmd_rollback():
    import hashlib
    bks = sorted(os.listdir(BACK)) if os.path.isdir(BACK) else []
    bks = [b for b in bks if os.path.exists(os.path.join(BACK, b, "journal.json"))]
    if not bks:
        return 0
    bk = os.path.join(BACK, bks[-1])
    with open(os.path.join(bk, "journal.json")) as f:
        j = json.load(f)
    for rel, had, h in j["files"]:
        p = os.path.join(ETC, rel)
        cur = read(p)
        if cur is None or hashlib.sha256(cur).hexdigest() != h:
            log(f"/etc/{rel}: cambiado despues de actualizar, lo dejo como esta")
            continue
        if had:
            src = os.path.join(bk, "etc", rel)
            write(p, read(src), src)
        else:
            os.unlink(p)
        log(f"/etc/{rel}: restaurado")
    for rel, had in j["bases"]:
        p = os.path.join(BASE, rel)
        if had:
            write(p, read(os.path.join(bk, "base", rel)))
        elif os.path.lexists(p):
            os.unlink(p)
    shutil.rmtree(bk)
    os.sync()
    return 0


if __name__ == "__main__":
    c = sys.argv[1] if len(sys.argv) == 2 else ""
    if c in ("status", "apply"):
        sys.exit(cmd_apply(c == "status"))
    if c == "rollback":
        sys.exit(cmd_rollback())
    sys.exit(__doc__)
