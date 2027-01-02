#!/usr/bin/env python3
"""Programas de Windows (32 y 64 bits) pidiendo archivos en el host con el Wine de la ISO ya
parcheado, aurora-wayland simulado y un selector que contesta lo que se le diga.

  python3 tests/portal/wine_host.py RAIZ [PREFIJO [64|32]]

RAIZ: árbol con usr/lib/wine pasado por scripts/patch-wine.py. El prefijo se crea si falta (~1 min).
Paquetes: g++-mingw-w64 xwayland."""
import os, pathlib, subprocess, sys, tempfile, time
ROOT = pathlib.Path(__file__).resolve().parents[2]
TREE = pathlib.Path(sys.argv[1]).resolve()
W = pathlib.Path(tempfile.mkdtemp(prefix="wine-host-"))
PFX = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else W / "pfx"
RT = W / "rt"; RT.mkdir(0o700); os.mkfifo(W / "ctl")
DISP = str(100 + os.getpid() % 900)
sel = W / "selector"
sel.write_text(f"#!/bin/sh\ncat > {W}/pide\nsleep .2\ncat {W}/contesta\nexit $(cat {W}/codigo)\n"); sel.chmod(0o755)
ENV = dict(os.environ, XDG_RUNTIME_DIR=str(RT), DISPLAY=":" + DISP, HOME=str(W), WINEPREFIX=str(PFX), WINEDEBUG="-all", LC_ALL="C.UTF-8",
           WINEDLLOVERRIDES="mscoree,mshtml=", AURORA_SELECTOR=str(sel), AURORA_PORTAL=str(ROOT / "precompiled/usr/libexec/aurora-portal"))
ENV.pop("WAYLAND_DISPLAY", None)
WINE = TREE / "usr/bin/wine"
bad = 0
log = open(W / "srv.log", "wb")
srv = subprocess.Popen([ROOT / "precompiled/usr/bin/aurora-wayland", "wayland-0"], stdout=log, stderr=log,
                       env=dict(ENV, AW_MOCK="1", AW_MOCK_DIR=str(W), AW_MOCK_CTL=str(W / "ctl"), AW_XDISPLAY=DISP, AW_MOCK_SCREEN="1366x768"))


def check(name, ok, extra=""):
    global bad
    bad += not ok
    print("OK   " if ok else "FALLO", name, "" if ok else f"\n      {extra}", flush=True)


def ask(exe, kind, answer, code=0):
    (W / "pide").unlink(missing_ok=True)
    (W / "contesta").write_bytes(b"".join(a.encode() + b"\0" for a in answer)); (W / "codigo").write_text(str(code))
    p = subprocess.Popen([WINE, exe, kind], env=ENV, stdout=subprocess.PIPE, stderr=open(W / "app.log", "ab"))
    try:
        out = p.communicate(timeout=12)[0].decode(errors="replace").strip()
    except subprocess.TimeoutExpired:
        p.kill(); out = "NO TERMINA"
    f = W / "pide"
    return f.read_text().split("\0")[:-1] if f.exists() else ["NO SE PIDIÓ"], out


try:
    time.sleep(1.5)
    if not (PFX / "system.reg").exists():
        subprocess.run([TREE / "usr/bin/wineboot", "-i"], env=ENV, stdout=log, stderr=log, timeout=600)
    for bits, cc in ((64, "x86_64"), (32, "i686")):
        if len(sys.argv) > 3 and sys.argv[3] != str(bits):
            continue
        exe = W / f"app{bits}.exe"
        subprocess.run([f"{cc}-w64-mingw32-g++", "-w", "-O1", "-static", "-o", exe, ROOT / "tests/portal/wine-app.cpp", "-lcomdlg32", "-lole32", "-luuid", "-lshell32", "-luser32"], check=True)
        v = f"Windows {bits} bits"
        req, out = ask(exe, "save", ["file=/tmp/otro ñ", "filter=0"])
        check(f"{v}: GetSaveFileNameW", all(r in req for r in ("title=Guardar wine", "save=1", "dir=/tmp", "name=a.txt", "filter=Texto (*.txt)\x1f*.txt;*.md", "filter=Todos\x1f*", "current=1"))
              and any(r.startswith("parent=") and int(r[7:]) >= 0 for r in req) and out == "1 Z:\\tmp\\otro ñ.txt otro ñ.txt 1 otro ñ.txt txt 1 0", (req, out))
        req, out = ask(exe, "multi", ["file=/tmp/a 1", "file=/tmp/b"])
        check(f"{v}: GetOpenFileNameA, varios archivos y gancho del programa", "multi=1" in req and out == "1 [Z:\\tmp] [a 1] [b] init done ok:Z:\\tmp\\a 1 ok:Z:\\tmp\\a 1", (req, out))
        req, out = ask(exe, "small", ["file=/tmp/largo.txt"])
        check(f"{v}: no cabe la ruta", out == "0 3003 17", (req, out))
        req, out = ask(exe, "small", [], 1)
        check(f"{v}: cancelar", out == "0 0 0", (req, out))
        req, out = ask(exe, "plantilla", ["file=/tmp/p"])
        check(f"{v}: los controles del programa salen después", "title=Con plantilla" in req and out == "1 Z:\\tmp\\p casilla=1", (req, out))
        open("/tmp/aurora-wine-a.png", "w").close(); open("/tmp/aurora-wine-b.png", "w").close()
        req, out = ask(exe, "com", ["file=/tmp/aurora-wine-a.png", "file=/tmp/aurora-wine-b.png", "filter=1", "choice=7\x1ftrue", "choice=8\x1f2"])
        check(f"{v}: IFileOpenDialog con opciones", all(r in req for r in ("title=Abrir com", "accept=Importar", "multi=1", "filter=Imágenes\x1f*.png;*.jpg", "filter=Todo\x1f*", "choice=7\x1fSolo lectura\x1ffalse", "opt=2\x1fLatin1"))
              and out == "0 Z:\\tmp\\aurora-wine-a.png Z:\\tmp\\aurora-wine-b.png 1 2 2", (req, out))
        req, out = ask(exe, "com", [], 1)
        check(f"{v}: IFileOpenDialog cancelado", out.startswith("800704c7"), (req, out))
        req, out = ask(exe, "dir", ["file=/usr/share"])
        check(f"{v}: elegir carpeta", "folder=1" in req and "title=Elige carpeta" in req and "dir=/tmp" in req and out == "1 Z:\\usr\\share share", (req, out))
finally:
    subprocess.run([TREE / "usr/bin/wineserver", "-k"], env=ENV)
    srv.terminate()
print("registros en", W)
sys.exit(1 if bad else 0)
