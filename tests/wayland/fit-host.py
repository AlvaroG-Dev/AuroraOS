#!/usr/bin/env python3
"""Ventanas que no caben en la pantalla, contra aurora-wayland sin QEMU.

Pantalla simulada de 1366x768 (la de un portátil): ninguna ventana puede medir más
que la zona útil y el botón de abajo se tiene que poder pulsar donde se ve.
Paquetes: los de resize-host.py.  python3 tests/wayland/fit-host.py"""
import os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = ROOT + "/tests/wayland/"
W = tempfile.mkdtemp(prefix="fit-host-")
RT = W + "/rt"; os.mkdir(RT, 0o700)
CTL = W + "/ctl"; os.mkfifo(CTL)
DISP = str(100 + os.getpid() % 900)
MAXW, MAXH = 1366, 768 - 28 - 96 - 38
ENV = dict(os.environ, XDG_RUNTIME_DIR=RT, WAYLAND_DISPLAY="wayland-0", DISPLAY=":" + DISP,
           HOME=W, LC_ALL="C.UTF-8", NO_AT_BRIDGE="1", GTK_A11Y="none")
ENV.pop("DBUS_SESSION_BUS_ADDRESS", None)
PY = next(p for p in ("/usr/bin/python3.12", "/usr/bin/python3") if os.path.exists(p) and
          subprocess.run([p, "-c", "import gi"], capture_output=True).returncode == 0)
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


slog = open(W + "/srv.log", "wb")
srv = subprocess.Popen([ROOT + "/precompiled/usr/bin/aurora-wayland", "wayland-0"], stdout=slog, stderr=slog,
                       env=dict(ENV, AW_MOCK="1", AW_MOCK_DIR=W, AW_MOCK_CTL=CTL, AW_XDISPLAY=DISP,
                                AW_MOCK_SCREEN="1366x768"))
time.sleep(1.5)
apps = []
TK = """import tkinter as t
r=t.Tk();r.title('base');r.geometry('300x200')
d=t.Toplevel(r);d.title('alto');d.transient(r)
t.Frame(d,width=600,height=860).pack()
t.Button(d,text='Guardar',command=lambda:(print('PULSADO',flush=True),r.destroy())).pack(fill='x')
r.mainloop()"""
try:
    for name, cmd, env in (
            ("GTK Wayland", [HERE + "fit-app.py", "alto"], {"GDK_BACKEND": "wayland"}),
            ("GTK X11", [HERE + "fit-app.py", "alto"], {"GDK_BACKEND": "x11"}),
            ("Tk X11", ["-c", TK], {})):
        p = subprocess.Popen([PY] + cmd, env=dict(ENV, **env), stdout=subprocess.PIPE,
                             stderr=open(W + "/app.log", "ab"), text=True)
        apps.append(p)
        v = wait(lambda: wins().get("alto"), 20)
        time.sleep(1)
        v = wins().get("alto")
        check(f"{name}: un diálogo de 900 px cabe entero", bool(v) and v[1] <= MAXW and v[2] <= MAXH, str(v))
        if v:
            i, w, h = v
            ctl(f"focus {i}")
            for b in (0, 1, 0):  # el centro del botón, tal como se ve
                ctl(f"ptr {i} {w // 2} {h - 10} {b}")
                time.sleep(0.2)
        try:
            out = p.communicate(timeout=5)[0]
        except subprocess.TimeoutExpired:
            out = ""
            p.kill()
        check(f"{name}: el botón de abajo funciona", "PULSADO" in out)
        wait(lambda: not wins(), 5)
    for back in ("wayland", "x11"):
        p = subprocess.Popen([PY, HERE + "fit-app.py", "archivos"],
                             env=dict(ENV, GDK_BACKEND=back), stderr=open(W + "/app.log", "ab"))
        apps.append(p)
        wait(lambda: wins().get("archivos"), 20)
        time.sleep(1.5)
        v = wins().get("archivos")
        check(f"{back}: el selector de GTK se encoge a la pantalla", bool(v) and 500 < v[2] <= MAXH, str(v))
        if "--capturas" in sys.argv:
            os.kill(srv.pid, 10)
            time.sleep(0.5)
        p.kill()
        wait(lambda: not wins(), 5)
finally:
    for p in apps + [srv]:
        if p.poll() is None:
            p.kill()
print("registros en", W)
sys.exit(1 if bad else 0)
