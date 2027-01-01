#!/usr/bin/env python3
"""Apps reales de GTK3, GTK4, Qt5 y Qt6 pidiendo archivos en el host: bus de sesión propio,
xdg-desktop-portal, aurora-portal y aurora-wayland simulado. Sin QEMU.

  python3 tests/portal/portal_host.py java & python3 tests/portal/portal_host.py resto

El selector es un guion que apunta la petición y contesta lo que se le diga.
Paquetes: los de tests/wayland/fit-host.py y xdg-desktop-portal dbus zenity python3-pyqt5
python3-pyqt6 python3-tk libgtk2.0-dev openjdk-21-jdk openjdk-8-jre qt6-wayland qtwayland5 qt{5,6}-xdgdesktopportal-platformtheme."""
import glob, os, pathlib, shutil, signal, subprocess, sys, tempfile, time
ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = ROOT / "tests/portal"
W = pathlib.Path(tempfile.mkdtemp(prefix="portal-host-"))
RT = W / "rt"; RT.mkdir(0o700)
os.mkfifo(W / "ctl")
DISP = str(100 + os.getpid() % 900)
(W / "svc").mkdir(); (W / "cfg").mkdir(); (W / "portales").mkdir(); (W / "qt5/platformthemes").mkdir(parents=True)
P5 = "/usr/lib/x86_64-linux-gnu/qt5/plugins/platformthemes/libqxdgdesktopportal.so"
for f in (ROOT / "installer/portal").glob("*.service"):
    (W / "svc" / f.name).write_text(f.read_text().replace("/usr/libexec/aurora-portal", str(ROOT / "precompiled/usr/libexec/aurora-portal")))
for f in pathlib.Path("/usr/share/dbus-1/services").glob("org.freedesktop.*ortal*.service"):
    t = "\n".join(l for l in f.read_text().splitlines() if not l.startswith("SystemdService"))
    (W / "svc" / f.name).write_text(t + "\n")
shutil.copy(ROOT / "installer/portal/aurora.portal", W / "portales")
shutil.copy(ROOT / "installer/portal/portals.conf", W / "portales")
(W / "qt6/platformthemes").mkdir(parents=True)
for f in (P5.replace("qt5", "qt6"), ROOT / "precompiled/usr/lib/x86_64-linux-gnu/qt6/plugins/platformthemes/libaurora.so"):
    shutil.copy(f, W / "qt6/platformthemes")
for f in (P5, ROOT / "precompiled/usr/lib/x86_64-linux-gnu/qt5/plugins/platformthemes/libaurora.so"):
    shutil.copy(f, W / "qt5/platformthemes")
(W / "bus.conf").write_text(f"""<busconfig><type>session</type><listen>unix:path={RT}/bus</listen><auth>EXTERNAL</auth>
<servicedir>{W}/svc</servicedir><policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy></busconfig>""")
sel = W / "selector"
sel.write_text(f"#!/bin/sh\ncat > {W}/pide.part; mv {W}/pide.part {W}/pide\n[ -e {W}/espera ] && {{ echo $$ > {W}/pid; exec sleep 20; }}\nsleep .2\ncat {W}/contesta\nexit $(cat {W}/codigo)\n")
sel.chmod(0o755)
arch = W / "archivos"; arch.write_text(f"#!/bin/sh\necho \"$1\" >> {W}/abiertas\n"); arch.chmod(0o755)
ENV = {k: v for k, v in os.environ.items() if k not in ("JAVA_TOOL_OPTIONS", "_JAVA_OPTIONS", "DBUS_SESSION_BUS_ADDRESS", "GTK_MODULES")}
ENV.update(XDG_RUNTIME_DIR=str(RT), WAYLAND_DISPLAY="wayland-0", DISPLAY=":" + DISP, HOME=str(W), LC_ALL="C.UTF-8",
           NO_AT_BRIDGE="1", GTK_A11Y="none", DBUS_SESSION_BUS_ADDRESS=f"unix:path={RT}/bus", XDG_CONFIG_HOME=str(W / "cfg"),
           XDG_DESKTOP_PORTAL_DIR=str(W / "portales"), AURORA_SELECTOR=str(sel), AURORA_ARCHIVOS=str(arch),
           GTK_MODULES="aurora-theme", GTK_PATH=str(ROOT / "precompiled/usr/lib/aurora-gtk"), QT_PLUGIN_PATH=f"{W}/qt5:{W}/qt6",
           QT_QPA_PLATFORMTHEME="xdgdesktopportal", GSETTINGS_BACKEND="memory", QT_QPA_PLATFORM="wayland", GDK_BACKEND="wayland",
           GDK_DEBUG="portals", TK_LIBRARY=str(ROOT / "installer/tk"), AURORA_PORTAL=str(ROOT / "precompiled/usr/libexec/aurora-portal"))
PY = next(p for p in ("/usr/bin/python3.12", "/usr/bin/python3") if os.path.exists(p) and
          subprocess.run([p, "-c", "import gi"], capture_output=True).returncode == 0)
bad = 0


def check(name, ok, extra=""):
    global bad
    bad += not ok
    print("OK   " if ok else "FALLO", name, "" if ok else f"\n      {extra}", flush=True)


def wins():
    a = W / "ans"; a.unlink(missing_ok=True)
    with open(W / "ctl", "w") as f:
        f.write(f"wins {a}\n")
    for _ in range(100):
        if a.exists():
            break
        time.sleep(.02)
    time.sleep(.02)
    return {l.split(" ", 3)[3]: int(l.split()[0]) for l in a.read_text().splitlines()}


def start(*cmd, **env):
    (W / "pide").unlink(missing_ok=True)
    return subprocess.Popen([str(c) for c in cmd], env=dict(ENV, **env), stdout=subprocess.PIPE, stderr=open(W / "app.log", "ab"), text=True)


def ask(name, cmd, answer, code=0, secs=20, **env):
    """Lanza la app, contesta y devuelve (petición, salida)."""
    (W / "contesta").write_bytes(b"".join(a.encode() + b"\0" for a in answer))
    (W / "codigo").write_text(str(code))
    p = start(*cmd, **env)
    try:
        out = p.communicate(timeout=secs)[0].strip()
    except subprocess.TimeoutExpired:
        p.kill(); out = "NO TERMINA"
    f = W / "pide"
    req = f.read_text().split("\0")[:-1] if f.exists() else ["NO SE PIDIÓ"]
    return req, out


def gdbus(*a):
    r = subprocess.run(["gdbus", "call", "--session", *a], env=ENV, capture_output=True, text=True)
    return r.stdout.strip() or r.stderr.strip()


log = open(W / "srv.log", "wb")
procs = [subprocess.Popen(["dbus-daemon", f"--config-file={W}/bus.conf", "--nofork", "--nopidfile"], env=ENV, stdout=log, stderr=log),
         subprocess.Popen([ROOT / "precompiled/usr/bin/aurora-wayland", "wayland-0"], stdout=log, stderr=log,
                          env=dict(ENV, AW_MOCK="1", AW_MOCK_DIR=str(W), AW_MOCK_CTL=str(W / "ctl"), AW_XDISPLAY=DISP, AW_MOCK_SCREEN="1366x768"))]
time.sleep(1.5)
app = [PY, HERE / "apps.py"]
only = sys.argv[1] if len(sys.argv) > 1 else ""  # java | resto: la mitad de las pruebas
try:
    subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", "-d", W, HERE / "JavaApp.java"], check=True, capture_output=True)
    for jv in sorted(p for p in glob.glob("/usr/lib/jvm/java-[0-9]*-openjdk-amd64/bin/java") if "java-1." not in p) if only not in ("resto", "flatpak") else []:
        j, v = [jv, f"-javaagent:{ROOT}/precompiled/usr/share/aurora/java/aurora.jar", "-cp", W, "JavaApp"], "Java " + jv.split("-")[1]
        req, out = ask("", [*j, "save"], ["file=/tmp/otro ñ.zzk", "filter=2"])
        check(f"{v}: guardar", all(r in req for r in ("title=Guardar java", "save=1", "dir=/tmp", "name=a.txt", "filter=Texto\x1f*.txt;*.md", "filter=Propio (*.zzk)\x1f*.png;*.zzk"))
              and any(r.startswith("parent=") and int(r[7:]) >= 0 for r in req) and out == "0 /tmp/otro ñ.zzk true true", (req, out))
        req, out = ask("", [*j, "niega"], ["file=/tmp/a", "file=/tmp/b"])
        check(f"{v}: varios archivos y un programa que no acepta a la primera", "multi=1" in req and out == "0 [/tmp/a, /tmp/b] 2", (req, out))
        req, out = ask("", [*j, "dir"], [], 1)
        check(f"{v}: cancelar una carpeta", "folder=1" in req and out == "1 null", (req, out))
        req, out = ask("", [*j, "awt"], ["file=/tmp/x/a.csv", "file=/tmp/x/b.csv"])
        check(f"{v}: FileDialog de AWT", "title=Abrir awt" in req and "filter=\x1f*.csv" in req and out == "/tmp/x/ a.csv [/tmp/x/a.csv, /tmp/x/b.csv]", (req, out))
    if only == "java":
        sys.exit(1 if bad else 0)
    if only == "flatpak":  # antes: tests/portal/flatpak-app.sh
        doc = W / "docs"; doc.mkdir(); (doc / "r.txt").write_text("hola")
        run = ["flatpak", "run", "--system", "org.aurora.Prueba"]
        for who, more in (("sin permisos", []), ("con acceso a la carpeta", [f"--filesystem={doc}"])):
            req, out = ask("", [*run[:3], *more, run[3]], [f"file={doc}/r.txt", "choice=aurora-accion\x1f0"], secs=40)
            l = out.splitlines()
            check(f"Flatpak {who}: la petición llega al selector", "title=Abrir raro" in req and any(r.startswith("filter=Textos\x1f*.txt;*.pdf") for r in req), (req, out))
            check(f"Flatpak {who}: la app recibe el archivo", len(l) == 2 and l[0] == "opciones: Abrir raro" and "/r.txt 7 1" in l[1], out)
        sys.exit(1 if bad else 0)
    S = ["org.freedesktop.portal.Desktop", "-o", "/org/freedesktop/portal/desktop", "-m"]
    out = gdbus("-d", *S, "org.freedesktop.portal.Settings.Read", "org.freedesktop.appearance", "color-scheme")
    check("modo oscuro para GTK4, Qt6, Chrome...", "uint32 1" in out, out)
    for back in ("wayland", "x11"):
        req, out = ask("", [*app, "gtk3-save"], ["file=/tmp/otro ñ.pdf", "filter=1", "choice=aurora-0\x1ftrue", "choice=aurora-1\x1f1"], GDK_BACKEND=back)
        check(f"GTK3 {back}: la petición lleva nombre, carpeta, tipos y controles", all(r in req for r in (
            "title=Guardar dibujo", "accept=Exportar", "save=1", "dir=/tmp", "name=dibujo.png", "filter=PDF\x1f*.pdf",
            "choice=aurora-0\x1fCon fondo\x1ffalse", "choice=aurora-1\x1fCalidad\x1f0", "opt=1\x1f300 ppp")) and any(r.startswith("filter=PNG\x1f*.png;") for r in req), req)
        check(f"GTK3 {back}: cuelga de la ventana de la app", any(r.startswith("parent=") and int(r[7:]) >= 0 for r in req), req)
        check(f"GTK3 {back}: la app recibe lo elegido", out.splitlines() == ["dibujo.png /tmp", "-5 /tmp/otro ñ.pdf /tmp otro ñ.pdf True True 300 ppp"], out)
    req, out = ask("", [*app, "gtk3-native"], ["file=/tmp/a", "file=/tmp/b"])
    check("GTK3 nativo: varios archivos", "multi=1" in req and out == "-3 ['/tmp/a', '/tmp/b']", (req, out))
    req, out = ask("", [*app, "gtk3-cancel"], [], 1)
    check("GTK3: cancelar una carpeta", "folder=1" in req and out == "-6 True", (req, out))
    (W / "espera").touch()
    p = start(*app, "gtk3-destroy"); code = p.wait(15)
    pid = (W / "pid").read_text().strip() if (W / "pid").exists() else "0"
    left = os.path.exists(f"/proc/{pid}/exe") and "sleep" in os.readlink(f"/proc/{pid}/exe")
    check("GTK3: si la app destruye el diálogo, el selector se cierra", code == 0 and (W / "pide").exists() and not left, (code, left))
    (W / "espera").unlink()
    for v, flags in ((3, "gtk+-3.0"), (2, "gtk+-2.0")):
        subprocess.run(f"gcc -w {HERE}/gtk-raro.c -o {W}/raro{v} $(pkg-config --cflags --libs {flags})", shell=True, check=True)
        env, ro = ({"GDK_BACKEND": "x11"}, 1) if v == 2 else ({}, 0)  # GTK2 da los botones al revés
        req, out = ask("", [W / f"raro{v}"], ["file=/tmp/r.txt", f"choice=aurora-accion\x1f{ro}"], **env)
        check(f"GTK{v}: dos botones de aceptar y tipos", f"choice=aurora-accion\x1fAcción\x1f{1 - ro}" in req and f"opt={ro}\x1fSolo lectura" in req and "accept=" not in "".join(req)
              and any(r.startswith("filter=Textos\x1f*.txt;*.pdf") for r in req), req)
        check(f"GTK{v}: un control intraducible sale después y la app recibe todo", out.splitlines() == ["opciones: Abrir raro", "42 /tmp/r.txt 7 1"], out)
        req, out = ask("", [W / f"raro{v}"], ["file=/tmp/r.txt"], CANCELA="1", **env)
        check(f"GTK{v}: cancelar las opciones cancela todo", out.splitlines()[-1:] and out.splitlines()[-1].startswith("-6 - "), out)
    for name, k, env in (("sin bus", "gtk3-save", {"DBUS_SESSION_BUS_ADDRESS": "unix:path=/nada"}),):
        p = start(*app, k, **env)
        t = "Guardar dibujo"
        for _ in range(60):
            if t in wins():
                break
            time.sleep(.1)
        check(f"GTK3 {name}: sale el de GTK", t in wins() and not (W / "pide").exists(), wins())
        p.kill()
    req, out = ask("", ["zenity", "--file-selection", "--save", "--title=Guardar z", "--file-filter=Texto | *.txt"], ["file=/tmp/z.txt", "filter=0"])
    check("GTK4 (zenity)", "title=Guardar z" in req and "save=1" in req and out == "/tmp/z.txt", (req, out))
    tk = [PY, HERE / "tk-app.py"]
    req, out = ask("", [*tk, "save"], ["file=/tmp/otro ñ", "filter=0"])
    check("Tk: guardar", all(r in req for r in ("title=Guardar tk", "save=1", "dir=/tmp", "name=a.txt", "filter=Texto\x1f*.txt;*.md", "filter=Todos\x1f*"))
          and any(r.startswith("parent=") and int(r[7:]) >= 0 for r in req) and out.startswith("'/tmp/otro ñ.txt'") and "tk8" in out, (req, out))
    req, out = ask("", [*tk, "multi"], ["file=/tmp/a b", "file=/tmp/{c"])
    check("Tk: varios archivos", "multi=1" in req and out.startswith("('/tmp/a b', '/tmp/{c')"), (req, out))
    req, out = ask("", [*tk, "dir"], [], 1)
    check("Tk: cancelar una carpeta", "folder=1" in req and out.startswith("''"), (req, out))
    for q in ("qt5", "qt6"):
        req, out = ask("", [*app, q], ["file=/tmp/q.pdf", "filter=1"])
        check(f"{q}: guardar", "save=1" in req and "name=x.txt" in req and "filter=PDF\x1f*.pdf" in req, req)
        check(f"{q}: la app recibe lo elegido", out == "('/tmp/q.pdf', 'PDF (*.pdf)')", out)
        open("/tmp/aurora-qt-a", "w").close(); open("/tmp/aurora-qt-b", "w").close()
        req, out = ask("", [*app, q + "-propio"], ["file=/tmp/no existe.pdf", "filter=1"])
        check(f"{q}: diálogo propio con controles, guardar", all(r in req for r in ("title=Propio", "save=1", "dir=/tmp", "name=x.txt", "filter=Texto\x1f*.txt;*.md", "current=0"))
              and out.splitlines() == ["opciones Propio", "1 ['/tmp/no existe.pdf'] PDF (*.pdf) (True, True)"], (req, out))
        req, out = ask("", [*app, q + "-multi"], ["file=/tmp/aurora-qt-a", "file=/tmp/aurora-qt-b"])
        check(f"{q}: diálogo propio, varios archivos", "multi=1" in req and out == "1 ['/tmp/aurora-qt-a', '/tmp/aurora-qt-b'] Texto (*.txt *.md) True", (req, out))
        req, out = ask("", [*app, q + "-multi"], [], 1)
        check(f"{q}: diálogo propio, cancelar", out.startswith("0 "), (req, out))
    out = gdbus("-d", "org.freedesktop.FileManager1", "-o", "/org/freedesktop/FileManager1", "-m", "org.freedesktop.FileManager1.ShowItems", "['file:///tmp/a%20b/c.txt']", "")
    time.sleep(.3)
    f = W / "abiertas"
    check("Mostrar en la carpeta abre Archivos", f.exists() and f.read_text() == "/tmp/a b\n", out)
    gdbus("-d", "org.freedesktop.Notifications", "-o", "/org/freedesktop/Notifications", "-m", "org.freedesktop.Notifications.Notify",
          "Correo", "0", "", "Hola", "Un <b>mensaje</b> &amp; más", "[]", "{}", "5000")
    time.sleep(.3)
    t = (W / "srv.log").read_text(errors="replace")
    check("avisos de libnotify y Chrome", "Correo | Hola | Un mensaje & más" in t, t[-400:])
finally:
    for p in procs:
        p.terminate()
print("registros en", W)
sys.exit(1 if bad else 0)
