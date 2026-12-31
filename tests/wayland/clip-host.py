#!/usr/bin/env python3
"""Copiar y pegar de extremo a extremo entre apps reales, sin QEMU.

Arranca aurora-wayland con AW_MOCK=1 (ventanas en memoria) y un "portapapeles
del kernel" simulado, abre apps reales (Firefox, xterm, foot, GTK por Wayland y
por X11, Qt por Wayland y por X11) y copia y pega con TECLAS y raton de verdad
entre todas las parejas. "nativa" = Terminal/Notas/Calculadora de Aurora
(ASYS_CLIP_SET/GET).

  apt-get install xwayland wl-clipboard foot python3-gi gir1.2-gtk-3.0 \
                  python3-pyqt5 qtwayland5 xsel xclip
  bash scripts/fetch-firefox.sh && bash scripts/build-aurora-wayland.sh
  python3 tests/wayland/clip-host.py [apps separadas por comas]
"""
import json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
W = tempfile.mkdtemp(prefix="clip-host-")
RT = W + "/rt"; os.mkdir(RT, 0o700)
CTL = W + "/ctl"; os.mkfifo(CTL)
DISP = str(100 + os.getpid() % 900)
ENV = dict(os.environ, XDG_RUNTIME_DIR=RT, WAYLAND_DISPLAY="wayland-0", DISPLAY=":" + DISP,
           HOME=W, LC_ALL="C.UTF-8", NO_AT_BRIDGE="1", GTK_A11Y="none",
           XENVIRONMENT=ROOT + "/precompiled/usr/share/aurora/xdg/Xresources")
ENV.pop("DBUS_SESSION_BUS_ADDRESS", None)
PY = next((p for p in ("/usr/bin/python3", "/usr/bin/python3.12") if os.path.exists(p) and
           subprocess.run([p, "-c", "import gi, PyQt5"], capture_output=True).returncode == 0), "python3")
procs = []
CTRL, SHIFT, C, V, A, INS, END = 29, 42, 46, 47, 30, 110, 107
LEFT, MIDDLE = 1, 4


def spawn(cmd, log, **env):
    p = subprocess.Popen(cmd, env=dict(ENV, **env), stdin=subprocess.DEVNULL,
                         stdout=open(f"{W}/{log}.log", "wb"), stderr=subprocess.STDOUT,
                         start_new_session=True)
    procs.append(p)
    return p


def ctl(*lines):
    with open(CTL, "w") as f:
        f.write("".join(l + "\n" for l in lines))
    time.sleep(0.03)


def ask(cmd):
    out = f"{W}/ans"
    if os.path.exists(out):
        os.unlink(out)
    ctl(f"{cmd} {out}")
    for _ in range(100):
        if os.path.exists(out):
            return open(out, "rb").read()
        time.sleep(0.02)
    return b""


def wins():
    r = {}
    for l in ask("wins").decode(errors="replace").splitlines():
        i, w, h, t = l.split(" ", 3)
        r[int(i)] = (int(w), int(h), t)
    return r


def wait_win(before, secs=60):
    end = time.time() + secs
    while time.time() < end:
        for i in wins():
            if i not in before:
                time.sleep(1.0)
                return i
        time.sleep(0.2)
    raise RuntimeError("no salio la ventana")


focused = None


def focus(win):
    global focused
    if focused != win:
        if focused is not None:
            ctl(f"blur {focused}")
        if win is not None:
            ctl(f"focus {win}")
        focused = win
        time.sleep(0.25)


def chord(*keys):
    ctl(*[f"key {k} 1" for k in keys])
    ctl(*[f"key {k} 0" for k in reversed(keys)])


def until(fn, want, secs=4):
    end = time.time() + secs
    while True:
        v = fn()
        if v == want or (isinstance(v, str) and v and v.rstrip("\n") == want) or time.time() > end:
            return v
        time.sleep(0.05)


class Native:
    name = "nativa"
    def copy(self, t):
        focus(None)
        open(W + "/clip", "w").write(t)
        ctl(f"clipfile {W}/clip")
        time.sleep(0.25)
    def paste(self, want):
        focus(None)
        return until(lambda: ask("getclip").decode(errors="replace"), want)


class Term:
    """xterm/foot: el texto se escribe en su pty; se selecciona con el raton."""
    def __init__(self, name, cmd):
        self.name, self.d = name, f"{W}/{name}"
        os.mkdir(self.d)
        os.mkfifo(self.d + "/in")
        sh = f"stty -echo -icanon -isig -icrnl min 1; exec 3<>{self.d}/in; (cat <&3) & exec cat > {self.d}/out"
        b = wins()
        spawn(cmd + ["sh", "-c", sh], name)
        self.win = wait_win(b)
    def feed(self, t):
        with open(self.d + "/in", "w") as f:
            f.write("\033[H\033[2J" + t)
        time.sleep(0.3)
    def select(self, t):
        self.feed(t)
        focus(self.win)
        time.sleep(0.5)
        w, h, _ = wins()[self.win]
        x, y = 12, 10  # primera fila en las dos (foot no deja margen)
        ctl(f"ptr {self.win} {x} {y} 0")
        for _ in range(3):  # triple clic = linea entera
            ctl(f"ptr {self.win} {x} {y} 1"); ctl(f"ptr {self.win} {x} {y} 0")
        time.sleep(0.2)
    def copy(self, t):
        self.select(t)
        chord(CTRL, SHIFT, C)
        time.sleep(0.2)
    def _paste(self, want, act):
        focus(self.win)
        open(self.d + "/out", "w").close()  # O_TRUNC: cat sigue escribiendo a su offset
        act()
        g = lambda: open(self.d + "/out", "rb").read().lstrip(b"\0").decode(errors="replace").replace("\r", "\n")
        return until(g, want)
    def paste(self, want):
        return self._paste(want, lambda: chord(CTRL, SHIFT, V))
    def primary_paste(self, want):
        def mid():
            ctl(f"ptr {self.win} 40 40 0", f"ptr {self.win} 40 40 {MIDDLE}", f"ptr {self.win} 40 40 0")
        return self._paste(want, mid)
    primary_copy = select


class Toolkit:
    """App GTK3 o Qt5 minima: un editor de texto con ordenes por fichero."""
    GTK = r'''
import gi, os, sys
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, GLib
d = sys.argv[1]
w = Gtk.Window(title=os.path.basename(d)); w.set_default_size(400, 200)
t = Gtk.TextView(); w.add(t); w.show_all(); t.grab_focus(); b = t.get_buffer()
def tick():
    if os.path.exists(d + "/set"):
        b.set_text(open(d + "/set").read()); os.unlink(d + "/set")
    s = b.get_text(b.get_start_iter(), b.get_end_iter(), True)
    open(d + "/out.t", "w").write(s); os.rename(d + "/out.t", d + "/out")
    return True
GLib.timeout_add(50, tick); Gtk.main()
'''
    QT = r'''
import os, sys
from PyQt5 import QtWidgets, QtCore
d = sys.argv[1]
a = QtWidgets.QApplication([d]); t = QtWidgets.QPlainTextEdit(); t.setWindowTitle(os.path.basename(d))
t.resize(400, 200); t.show()
def tick():
    if os.path.exists(d + "/set"):
        t.setPlainText(open(d + "/set").read()); os.unlink(d + "/set")
    open(d + "/out.t", "w").write(t.toPlainText()); os.rename(d + "/out.t", d + "/out")
q = QtCore.QTimer(); q.timeout.connect(tick); q.start(50); a.exec_()
'''
    def __init__(self, name, kit, **env):
        self.name, self.d = name, f"{W}/{name}"
        os.mkdir(self.d)
        open(self.d + "/app.py", "w").write(getattr(self, kit))
        b = wins()
        spawn([PY, self.d + "/app.py", self.d], name, **env)
        self.win = wait_win(b)
    def set(self, t):
        open(self.d + "/s", "w").write(t); os.rename(self.d + "/s", self.d + "/set")
        until(lambda: os.path.exists(self.d + "/set"), False); time.sleep(0.1)
    def copy(self, t):
        self.set(t); focus(self.win)
        chord(CTRL, A); chord(CTRL, C); time.sleep(0.2)
    def primary_copy(self, t):
        self.set(t); focus(self.win); chord(CTRL, A); time.sleep(0.2)
    def paste(self, want):
        self.set(""); focus(self.win); chord(CTRL, V)
        return until(lambda: open(self.d + "/out").read(), want)
    def primary_paste(self, want):
        self.set(""); focus(self.win)
        ctl(f"ptr {self.win} 60 60 0", f"ptr {self.win} 60 60 {MIDDLE}", f"ptr {self.win} 60 60 0")
        return until(lambda: open(self.d + "/out").read(), want)


class Firefox:
    name = "firefox"
    def __init__(self):
        prof = W + "/ffprof"; os.mkdir(prof)
        open(prof + "/user.js", "w").write(
            'user_pref("marionette.port", 28288);user_pref("gfx.webrender.software", true);'
            'user_pref("browser.shell.checkDefaultBrowser", false);user_pref("browser.aboutwelcome.enabled", false);'
            'user_pref("datareporting.policy.dataSubmissionEnabled", false);user_pref("termsofuse.bypassNotification", true);')
        html = W + "/p.html"
        open(html, "w").write("<title>clip</title><textarea id=t rows=20 cols=80 autofocus></textarea>")
        b = wins()
        spawn([ROOT + "/build/firefox/root/usr/lib/firefox/firefox", "--marionette", "--profile", prof,
               "file://" + html], "firefox", MOZ_ENABLE_WAYLAND="1", GDK_BACKEND="wayland",
              MOZ_DISABLE_CONTENT_SANDBOX="1", MOZ_DBUS_REMOTE="0", MOZ_CRASHREPORTER_DISABLE="1")
        self.win = wait_win(b, 90)
        for _ in range(100):
            try:
                self.s = socket.create_connection(("127.0.0.1", 28288)); break
            except OSError:
                time.sleep(0.3)
        self.f = self.s.makefile("rb"); self.n = 0
        self._recv(); self.cmd("WebDriver:NewSession", {}); time.sleep(2)
        focus(self.win)
    def _recv(self):
        n = b""
        while (c := self.f.read(1)) != b":":
            n += c
        return json.loads(self.f.read(int(n)))
    def cmd(self, name, args):
        self.n += 1
        m = json.dumps([0, self.n, name, args]).encode()
        self.s.sendall(str(len(m)).encode() + b":" + m)
        r = self._recv()
        if r[2]:
            raise RuntimeError(r[2])
        return r[3]
    def js(self, src, *a):
        return self.cmd("WebDriver:ExecuteScript", {"script": src, "args": list(a)})["value"]
    def set(self, t):
        self.js("let t=document.getElementById('t');t.value=arguments[0];t.focus();t.setSelectionRange(0,0)", t)
    def copy(self, t):
        self.set(t); focus(self.win); chord(CTRL, A); chord(CTRL, C); time.sleep(0.3)
    primary_copy = lambda self, t: (self.set(t), focus(self.win), chord(CTRL, A), time.sleep(0.3))
    def paste(self, want):
        self.set(""); focus(self.win); chord(CTRL, V)
        return until(lambda: self.js("return document.getElementById('t').value"), want)


XT = ROOT + "/precompiled/usr/bin/xterm"
MAKE = {
    "nativa": Native,
    "xterm": lambda: Term("xterm", [XT if os.path.exists(XT) else "xterm", "-e"]),
    "foot": lambda: Term("foot", ["foot"]),
    "gtk": lambda: Toolkit("gtk", "GTK", GDK_BACKEND="wayland"),
    "gtkx11": lambda: Toolkit("gtkx11", "GTK", GDK_BACKEND="x11"),
    "qt": lambda: Toolkit("qt", "QT", QT_QPA_PLATFORM="wayland"),
    "qtx11": lambda: Toolkit("qtx11", "QT", QT_QPA_PLATFORM="xcb"),
    "firefox": Firefox,
}


def main():
    names = sys.argv[1].split(",") if len(sys.argv) > 1 else list(MAKE)
    spawn([os.environ.get("AW_BIN", ROOT + "/precompiled/usr/bin/aurora-wayland")], "aw",
          AW_MOCK="1", AW_MOCK_CTL=CTL, AW_DEBUG="1", AW_XDISPLAY=DISP,
          AW_APPS_DIR=ROOT + "/precompiled/usr/share/applications")
    for _ in range(100):
        if "WM listo" in open(W + "/aw.log", errors="replace").read():
            break
        time.sleep(0.1)
    apps, bad, n = [], 0, 0
    for a in names:
        try:
            apps.append(MAKE[a]())
        except Exception as e:
            print(f"NO ABRE {a}: {e}", flush=True); bad += 1
    def check(what, got, want):
        nonlocal bad, n
        n += 1
        ok = (got.rstrip("\n") if isinstance(got, str) else got) == want  # el triple clic de un terminal incluye el fin de linea
        bad += not ok
        print(("ok   " if ok else "FALLO"), what, "" if ok else f"-> {str(got)[:60]!r} (esperado {str(want)[:60]!r})", flush=True)
    only = os.environ.get("CLIP_ONLY", "").split(",")
    if "matriz" in only or only == [""]:
        matrix(apps, check)
    if "extra" in only or only == [""]:
        extra({a.name: a for a in apps}, check)
    print(f"CLIP-HOST: {n - bad}/{n} bien, {bad} fallos   (registros en {W})")
    return bad


def start(cmd, data=None, out=subprocess.DEVNULL):
    """wl-copy y wl-paste abren una ventana para tener el foco: se les da, como
    hace el escritorio con toda ventana nueva."""
    global focused
    b = wins()
    fin = tempfile.TemporaryFile()
    fin.write(data or b""); fin.seek(0)
    p = subprocess.Popen(cmd, env=ENV, stdin=fin, stdout=out, stderr=subprocess.DEVNULL)
    if cmd[0].startswith("wl-"):
        end = time.time() + 5
        while p.poll() is None and time.time() < end:
            new = [i for i in wins() if i not in b]
            if new:
                focus(new[0]); focused = None
                break
    return p


def run(cmd, data=None, secs=20):
    with tempfile.TemporaryFile() as out:
        p = start(cmd, data, out)
        try:
            p.wait(secs)
        except subprocess.TimeoutExpired:
            p.kill()
        time.sleep(0.3)  # que se vaya su ventana
        out.seek(0)
        return out.read()


def bg(cmd, data):
    """xclip/wl-copy se quedan de fondo sirviendo el dato."""
    start(cmd, data).wait(20)
    time.sleep(0.5)


def extra(ap, check):
    """Grandes, imagenes, HTML y copiar + cerrar la app."""
    x = lambda t, sel="clipboard": ["xclip", "-selection", sel, "-t", t]
    big = "".join(f"linea {i} áñ€\n" for i in range(60000)).encode()  # ~1 MB
    png = b"\x89PNG\r\n\x1a\n" + os.urandom(700000)
    for mime, d, nm in (("text/plain;charset=utf-8", big, "texto 1 MB"), ("image/png", png, "imagen"),
                        ("text/html", b"<b>hola</b>", "HTML")):
        xt = "UTF8_STRING" if "plain" in mime else mime
        bg(["wl-copy", "-t", mime], d)
        r = run(x(xt) + ["-o"]); check(f"{nm} Wayland -> X11", str(r == d), "True")
        bg(["wl-copy", "x"], None)
        bg(x(xt) + ["-i"], d)
        r = run(["wl-paste", "-n", "-t", mime]); check(f"{nm} X11 -> Wayland", str(r == d), "True")
    bg(x("STRING") + ["-i"], "ñandú".encode("latin-1"))
    check("Latin-1 X11 -> Wayland", run(["wl-paste", "-n"]).decode(errors="replace"), "ñandú")
    bg(["wl-copy", "ñandú €"], None)
    check("Latin-1 Wayland -> X11", run(x("STRING") + ["-o"]).decode("latin-1"), "ñandú ?")
    # la app que copio se cierra: el texto sigue ahi
    for nm, cmd in (("Wayland", ["wl-copy", "-f"]), ("X11", x("UTF8_STRING") + ["-i", "-quiet"])):
        t = f"cerrada {nm} áñ€"
        p = start(cmd, t.encode()); time.sleep(1)
        p.kill(); p.wait(); time.sleep(0.4)
        check(f"copiar y cerrar ({nm}) -> Wayland", run(["wl-paste", "-n"]).decode(), t)
        check(f"copiar y cerrar ({nm}) -> X11", run(x("UTF8_STRING") + ["-o"]).decode(), t)
        check(f"copiar y cerrar ({nm}) -> nativa", ask("getclip").decode(), t)
    # varias peticiones a la vez y copias seguidas
    bg(x("UTF8_STRING") + ["-i"], big)
    outs = [tempfile.TemporaryFile() for _ in range(4)]
    ps = [start(["wl-paste", "-n"], None, o) for o in outs[:2]] + [start(x("UTF8_STRING") + ["-o"], None, o) for o in outs[2:]]
    ok = 0
    for p, o in zip(ps, outs):
        p.wait(20); o.seek(0); ok += o.read() == big
    check("4 pegados de 1 MB a la vez (2 Wayland, 2 X11)", ok, 4)
    if "gtk" in ap and "nativa" in ap:
        g, na = ap["gtk"], ap["nativa"]
        for i in range(10):
            g.copy(f"g{i}"); open(W + "/clip", "w").write(f"n{i}"); ctl(f"clipfile {W}/clip")
            focused_same = g.paste(f"n{i}")
            if focused_same != f"n{i}":
                break
        check("10 copias alternas nativa/GTK", focused_same, f"n{i}")
    for t in ("xterm", "foot"):  # Edicion de la barra de menus: Ctrl+Mayus en terminales
        if t in ap and "nativa" in ap:
            ap["nativa"].copy("menú " + t)
            w = ap[t].win
            check(f"menú Pegar en {t}", ap[t]._paste("menú " + t, lambda: ctl(f"menu {w} 4")), "menú " + t)
            # (xterm no recupera con Ctrl+Mayús+C algo seleccionado antes de otra
            # copia: usa la hora del ratón y el servidor X la rechaza por vieja)
            ap["nativa"].copy("otra")
            ap[t].select("copia menú " + t)
            focus(w); ctl(f"menu {w} 3"); time.sleep(0.4)
            check(f"menú Copiar en {t}", ask("getclip").decode(), "copia menú " + t)


def matrix(apps, check):
    for s in apps:  # todas han copiado ya algo: al pegar no deben usar lo suyo
        s.copy("viejo de " + s.name)
    for s in apps:
        for d in apps:
            if d is s and d.name == "nativa":
                continue
            t = f"{s.name}-{d.name} áñ€ {time.time():.3f}"
            s.copy(t)
            check(f"{s.name} -> {d.name}", d.paste(t), t)
    for s in apps:  # seleccion primaria: seleccionar y boton central
        for d in apps:
            if hasattr(s, "primary_copy") and hasattr(d, "primary_paste") and s is not d:
                t = f"prim-{s.name}-{d.name} {time.time():.3f}"
                s.primary_copy(t)
                check(f"primaria {s.name} -> {d.name}", d.primary_paste(t), t)


signal.signal(signal.SIGTERM, lambda *_: sys.exit(2))
try:
    rc = main()
finally:
    for p in reversed(procs):
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except OSError:
            pass
sys.exit(1 if rc else 0)
