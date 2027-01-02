#!/usr/bin/env python3
"""Cambio de tamaño y diálogos con apps reales contra aurora-wayland, sin QEMU.

El mock pinta de rojo lo que la ventana descubre al crecer; la app pinta de verde.
Si al terminar queda rojo (sin repintar) o negro (buffer a medias), hay fallo.
Paquetes: los de clip-host.py.  python3 tests/wayland/resize-host.py"""
import os, signal, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
W = tempfile.mkdtemp(prefix="resize-host-")
RT = W + "/rt"; os.mkdir(RT, 0o700)
CTL = W + "/ctl"; os.mkfifo(CTL)
DISP = str(100 + os.getpid() % 900)
ENV = dict(os.environ, XDG_RUNTIME_DIR=RT, WAYLAND_DISPLAY="wayland-0", DISPLAY=":" + DISP,
           HOME=W, LC_ALL="C.UTF-8", NO_AT_BRIDGE="1", GTK_A11Y="none")
ENV.pop("DBUS_SESSION_BUS_ADDRESS", None)
PY = next((p for p in ("/usr/bin/python3", "/usr/bin/python3.12") if os.path.exists(p) and
           subprocess.run([p, "-c", "import gi"], capture_output=True).returncode == 0), "python3")
bad = 0


def check(name, ok, extra=""):
    global bad
    bad += not ok
    print(("OK    " if ok else "FALLO ") + name + (f"  ({extra})" if extra else ""), flush=True)


def ctl(line):
    with open(CTL, "w") as f:
        f.write(line + "\n")


def wins():
    out = W + "/ans"
    if os.path.exists(out):
        os.unlink(out)
    ctl("wins " + out)
    for _ in range(100):
        if os.path.exists(out):
            break
        time.sleep(0.02)
    return {t: (int(i), int(w), int(h)) for i, w, h, t in
            (l.split(" ", 3) for l in open(out, errors="replace").read().splitlines())}


def wait(cond, secs=15):
    end = time.time() + secs
    while time.time() < end:
        v = cond()
        if v:
            return v
        time.sleep(0.1)
    return None


def shot(wid):
    """(ancho, alto, píxeles verdes, negros, rojos) de la ventana."""
    p = f"{W}/aw-mock-{wid}.ppm"
    if os.path.exists(p):
        os.unlink(p)
    os.kill(srv.pid, signal.SIGUSR1)
    time.sleep(0.15)
    d = open(p, "rb").read()
    hdr = d.split(b"\n", 3)
    w, h = map(int, hdr[1].split())
    px = hdr[3]
    n = {"v": 0, "n": 0, "r": 0}
    for i in range(0, w * h * 3, 3):
        c = px[i:i + 3]
        if c == b"\0\xff\0": n["v"] += 1
        elif c == b"\0\0\0": n["n"] += 1
        elif c == b"\xff\0\0": n["r"] += 1
    return w, h, n["v"], n["n"], n["r"]


slog = open(W + "/srv.log", "wb")
srv = subprocess.Popen([ROOT + "/precompiled/usr/bin/aurora-wayland", "wayland-0"], stdout=slog,
                       stderr=slog, env=dict(ENV, AW_MOCK="1", AW_MOCK_DIR=W, AW_MOCK_CTL=CTL, AW_XDISPLAY=DISP))
time.sleep(1.5)
apps = []
try:
    for back in sys.argv[1:] or ["wayland", "x11"]:
        p = subprocess.Popen([PY, ROOT + "/tests/wayland/resize-app.py"],
                             env=dict(ENV, GDK_BACKEND=back, **({"WAYLAND_DEBUG": "1"} if os.environ.get("AW_DEBUG") else {})), stdin=subprocess.PIPE, text=True,
                             stderr=open(f"{W}/{back}.log", "wb"))
        apps.append(p)

        def say(s):
            p.stdin.write(s + "\n")
            p.stdin.flush()

        v = wait(lambda: wins().get("prueba"), 30)
        check(f"{back}: abre", bool(v), str(v))
        if not v:
            continue
        wid = v[0]
        time.sleep(1)
        say("size 700 420")
        v = wait(lambda: wins()["prueba"][1:] == (700, 420), 4)
        time.sleep(0.5)
        s = shot(wid)
        check(f"{back}: crece ella sola, sin huecos", bool(v) and s[2] == s[0] * s[1], str(s))
        say("size 400 260")
        v = wait(lambda: wins()["prueba"][1:] == (400, 260), 4)
        check(f"{back}: encoge ella sola", bool(v), str(wins()["prueba"]))
        # Arrastre de 1,5 s a ~60 por segundo, mirando a mitad de camino.
        black = 0
        for k in range(90):
            ctl(f"resize {wid} {400 + k * 5} {260 + k * 3} 1")
            time.sleep(0.016)
            if k % 20 == 19:
                black += shot(wid)[3]
        ctl(f"resize {wid} 850 530 0")
        check(f"{back}: nada negro mientras se arrastra", black == 0, f"{black} px")
        time.sleep(1.2)
        s = shot(wid)
        check(f"{back}: al soltar, todo pintado", s[:2] == (850, 530) and s[2] == 850 * 530, str(s))
        say("dialog")
        d = wait(lambda: wins().get("dialogo"), 8)
        time.sleep(0.5)
        log = open(W + "/srv.log", errors="replace").read()
        check(f"{back}: el diálogo cuelga de su ventana",
              bool(d) and f"[mock] ventana {d[0]} padre {wid} modal" in log, str(d))
        if back == "x11":
            check("x11: y es modal", bool(d) and f"ventana {d[0]} padre {wid} modal 1" in log)
        check(f"{back}: el mínimo llega al kernel", f"[mock] ventana {wid} minimo 320x200" in log)
        say("quit")
        p.wait(10)
        wait(lambda: not wins(), 5)
finally:
    for p in apps + [srv]:
        if p.poll() is None:
            p.kill()
print("registros en", W)
sys.exit(1 if bad else 0)
