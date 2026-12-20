#!/usr/bin/env python3
"""Registra en dpkg los paquetes Ubuntu cuyas librerias YA trae la ISO.

La ISO lleva GTK, Mesa, X11, GLib, cairo... copiados a mano (libs/, precompiled/), sin que
dpkg lo sepa. Cuando un .deb depende de ellos, apt los descarga y los instala encima (decenas
de MB, libllvm incluida) y puede dejar la ISO a medias. Aqui se decide, con el indice
"Contents" de Ubuntu, que paquetes tienen TODAS sus librerias (nombres lib*.so.N) en el
sysroot: esos constan como instalados y retenidos (hold), igual que los 80 de installer/apt/status.

Uso: gen-apt-status.py SYSROOT STATUS_BASE STATUS_OUT [CACHE_DIR]
Sin red (o si algo falla) no cambia nada: STATUS_OUT queda igual que STATUS_BASE."""
import gzip, os, re, shutil, sys, time, urllib.request

sysroot, base, out = sys.argv[1:4]
cache = sys.argv[4] if len(sys.argv) > 4 else "build/apt/contents"
MIRROR = os.environ.get("UBUNTU_MIRROR", "http://archive.ubuntu.com/ubuntu")
UA = {"User-Agent": "aurora-build/1.0 (gen-apt-status)"}
MAX_AGE = 30 * 86400
LIBDIRS = ["lib/x86_64-linux-gnu", "usr/lib/x86_64-linux-gnu", "lib64", "usr/lib64", "lib", "usr/lib"]
# Nunca se registran: paquetes que el usuario puede querer instalar de verdad aunque la ISO
# traiga alguna de sus librerias (p. ej. versiones de desarrollo o con servicios).
NEVER = re.compile(r"^(libc6.*|systemd.*|udev|dpkg|apt|libapt.*)$")

def fetch(suite):
    os.makedirs(cache, exist_ok=True)
    f = os.path.join(cache, f"Contents-{suite}.gz")
    if os.path.exists(f) and time.time() - os.path.getmtime(f) < MAX_AGE:
        return f
    url = f"{MIRROR}/dists/{suite}/Contents-amd64.gz"
    print(f"[apt-status] bajando {url}", file=sys.stderr)
    with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=120) as r, open(f + ".part", "wb") as o:
        shutil.copyfileobj(r, o)
    os.replace(f + ".part", f)
    return f

def installed(path):
    return {m.group(1) for m in re.finditer(r"^Package: (\S+)", open(path).read(), re.M)}

try:
    have = installed(base)
    pat = re.compile(rb"^usr/lib/x86_64-linux-gnu/(lib[^/\s]+\.so\.\d+)\s+(\S.*)$")
    libs = {}   # paquete -> {soname}
    for suite in ("noble", "noble-updates"):
        with gzip.open(fetch(suite), "rb") as g:
            for line in g:
                if b"x86_64-linux-gnu/lib" not in line:
                    continue
                m = pat.match(line.rstrip())
                if not m:
                    continue
                so = m.group(1).decode()
                for ent in m.group(2).decode().split(","):
                    libs.setdefault(ent.rsplit("/", 1)[-1].strip(), set()).add(so)
    present = set()
    for d in LIBDIRS:
        p = os.path.join(sysroot, d)
        if os.path.isdir(p):
            present.update(os.listdir(p))
    new = sorted(p for p, s in libs.items()
                 if p not in have and not NEVER.match(p) and s and s <= present)
    # Versiones: las del indice de paquetes si ya esta descargado (el wrapper las vuelve a
    # igualar a la candidata antes de cada apt); si no, "1".
    ver = {}
    idx = os.path.join(os.path.dirname(os.path.abspath(cache)), "debs", ".index")
    if not os.path.isdir(idx):  # aun no se ha bajado ningun .deb: se pide el indice aqui
        idx = os.path.join(cache, "index")
        os.makedirs(idx, exist_ok=True)
    for suite in ("noble-updates", "noble-security", "noble"):
        for comp in ("main", "universe"):
            f = os.path.join(idx, f"{suite}-{comp}.gz")
            if not os.path.exists(f) or time.time() - os.path.getmtime(f) > MAX_AGE:
                try:
                    u = f"{MIRROR}/dists/{suite}/{comp}/binary-amd64/Packages.gz"
                    with urllib.request.urlopen(urllib.request.Request(u, headers=UA), timeout=120) as r, open(f + ".part", "wb") as o:
                        shutil.copyfileobj(r, o)
                    os.replace(f + ".part", f)
                except Exception:
                    pass
            if not os.path.exists(f):
                continue
            with gzip.open(f, "rt", errors="replace") as g:
                name = None
                for line in g:
                    if line.startswith("Package: "):
                        name = line[9:].strip()
                    elif line.startswith("Version: ") and name:
                        ver.setdefault(name, line[9:].strip())
    # Los *t64 proveen su nombre antiguo con version (libasound2 (= v)): los .deb de terceros
    # (code, etc.) dependen de ese nombre. El wrapper lo vuelve a igualar antes de cada apt,
    # pero se deja ya puesto por si ese paso falla.
    def prov(block):
        m = re.search(r"^Package: (\S+)", block, re.M)
        v = re.search(r"^Version: (\S+)", block, re.M)
        if not m or not v or not m.group(1).endswith("t64") or re.search(r"^Provides:", block, re.M):
            return block
        pv = f"{m.group(1)[:-3]} (= {v.group(1)})"
        q = re.match(r"(\d+)\.(\d+)\.(\d+)", v.group(1))
        if m.group(1) == "libqt5core5t64" and q:   # libqt5gui5t64 etc. dependen de qtbase-abi-X-Y-Z
            pv += ", qtbase-abi-%s-%s-%s" % q.groups()
        return block.rstrip("\n") + f"\nProvides: {pv}\n"
    blocks = [prov(b) for b in re.split(r"\n{2,}", open(base).read().strip("\n"))]
    for p in new:
        blocks.append(prov(f"Package: {p}\nStatus: hold ok installed\nPriority: optional\nSection: libs\n"
                           f"Installed-Size: 1\nMaintainer: AuroraOS <noreply@aurora.invalid>\nArchitecture: amd64\n"
                           f"Version: {ver.get(p, '1')}\nDescription: ya incluido en la ISO de AuroraOS (no gestionado por dpkg)"))
    with open(out, "w") as o:
        o.write("\n\n".join(b.rstrip("\n") for b in blocks) + "\n\n")
    print(f"[apt-status] {len(new)} paquetes de la ISO registrados en hold", file=sys.stderr)
except Exception as e:
    print(f"[apt-status] AVISO: {e}; se usa installer/apt/status tal cual", file=sys.stderr)
    shutil.copyfile(base, out)
