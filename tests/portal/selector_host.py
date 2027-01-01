#!/usr/bin/env python3
"""El selector de Aurora en el host, sin QEMU: ventanas en memoria (mock-win.h).

  python3 tests/portal/selector_host.py [DIR]   compila, prueba y deja capturas en DIR

build(dir) lo usa también portal_host.py para tener un `selector` manejable.
"""
import os, pathlib, re, shutil, subprocess, sys, tempfile, time
ROOT = pathlib.Path(__file__).resolve().parents[2]


def build(out):
    out = pathlib.Path(out)
    src = out / "user"
    shutil.rmtree(src, ignore_errors=True)
    (src / "glibc/apps").mkdir(parents=True)
    shutil.copytree(ROOT / "user/lib", src / "lib")
    shutil.copytree(ROOT / "user/glibc/apps/selector", src / "glibc/apps/selector")
    s = (ROOT / "user/syscall.h").read_text()
    s = s.replace("static inline long syscall(", "static long wm_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);\nstatic inline long syscall(", 1)
    s = s.replace("  long ret;\n", "  if (num >= 0x1000) return wm_syscall(num, a1, a2, a3, a4, a5);\n  long ret;\n", 1)
    (src / "syscall.h").write_text(s)
    icons = src / "lib/aurora_icons.h"
    icons.write_text(icons.read_text().replace('"/system/', f'"{ROOT}/assets/system/'))
    m = src / "glibc/apps/selector/main.c"
    m.write_text(m.read_text().replace('#include "../../../lib/aurora_ui.h"', f'#include "{ROOT}/tests/portal/mock-win.h"\n#include "../../../lib/aurora_ui.h"'))
    exe = out / "selector"
    subprocess.run(["gcc", "-g", "-O1", "-w", "-U_FORTIFY_SOURCE", "-fsanitize=address,undefined", "-o", exe, m, "-lm"], check=True)
    return exe


class Sel:
    """Un selector en marcha. Los clics van en píxeles de la ventana."""
    def __init__(self, exe, req, home, screen="1366x768", light=False):
        self.d = pathlib.Path(tempfile.mkdtemp(prefix="sel-"))
        self.ctl = self.d / "ctl"
        os.mkfifo(self.ctl)
        env = dict(os.environ, HOME=str(home), SEL_CTL=str(self.ctl), SEL_LOG=str(self.d / "log"), SEL_SCREEN=screen, ASAN_OPTIONS="detect_leaks=0")
        if light:
            env["SEL_LIGHT"] = "1"
        self.p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        self.p.stdin.write(b"".join(r.encode() + b"\0" for r in req))
        self.p.stdin.close()
        self.p.stdin = None
        self.f = os.open(self.ctl, os.O_RDWR)
        for _ in range(100):
            if (self.d / "log").exists():
                break
            time.sleep(.03)
        w, h = re.findall(r"win 0 (\d+)x(\d+)", self.log())[0]
        self.W, self.H, self.ch = int(w), int(h), int(h) - 38

    def log(self):
        return (self.d / "log").read_text()

    def do(self, *cmds):
        for c in cmds:
            os.write(self.f, c.encode() + b"\n")
            time.sleep(.12)

    def row(self, i, mod="", box=False):
        self.do(f"click {200 if box else 300} {86 + 4 + 32 * i + 16} {mod}")

    def ok(self): self.do(f"click {self.W - 60} {self.ch - 30}")
    def cancel(self): self.do(f"click {self.W - 190} {self.ch - 30}")

    def shot(self, path):
        ppm = self.d / "s.ppm"
        ppm.unlink(missing_ok=True)
        self.do(f"shot {ppm}")
        for _ in range(50):
            if ppm.exists():
                break
            time.sleep(.03)
        subprocess.run([sys.executable, "-c", "import sys;from PIL import Image;Image.open(sys.argv[1]).save(sys.argv[2])", ppm, path], check=True)

    def end(self):
        try:
            out = self.p.communicate(timeout=4)[0]
        except subprocess.TimeoutExpired: # sigue abierto: no llegó lo que se esperaba
            self.p.kill()
            out = self.p.communicate()[0] + b"SIGUE ABIERTO\0"
        os.close(self.f)
        return self.p.returncode, [r.decode() for r in out.split(b"\0") if r]


def main():
    out = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="selector-"))
    out.mkdir(parents=True, exist_ok=True)
    exe = build(out)
    home = out / "home"
    shutil.rmtree(home, ignore_errors=True)
    for d in ("Documentos", "Descargas", "Imágenes/Viaje", "Imágenes/Vacía"):
        (home / d).mkdir(parents=True)
    img = home / "Imágenes"
    for i, n in enumerate(["atardecer.png", "Bosque.JPG", "costa.png", "informe.pdf", "notas.txt", ".oculto.png",
                           "un nombre larguísimo que no cabe de ninguna manera en la columna de nombres del selector de Aurora.png"]):
        (img / n).write_bytes(b"x" * (700 * 9 ** i % 9000000))
    bad = 0

    def check(name, got, want):
        nonlocal bad
        ok = got == want
        bad += not ok
        print("OK   " if ok else "FALLO", name, "" if ok else f"\n   sale {got}\n   va   {want}")

    F = ["filter=Imágenes\x1f*.[Pp][Nn][Gg];*.[Jj][Pp][Gg]", "filter=Documentos PDF\x1f*.pdf", "filter=Todos\x1f*"]
    D = f"dir={img}"
    p = lambda *n: [f"file={img}/{x}" for x in n]
    # Filas con el filtro de imágenes: Vacía, Viaje, atardecer, Bosque, costa, un nombre...
    s = Sel(exe, ["title=Abrir imagen", "multi=1", "parent=7", D, *F], home)
    check("cabe en la zona útil de 1366x768", s.H <= 768 - 28 - 96 and s.W <= 1366, True)
    check("cuelga de la ventana que lo pide", "parent 0 7 modal 1" in s.log(), True)
    s.row(2); s.row(4, "shift"); s.shot(out / "abrir-varios.png"); s.row(3, "ctrl"); s.ok()
    check("Mayús y Ctrl eligen varios", s.end(), (0, p("atardecer.png", "costa.png") + ["filter=0"]))

    s = Sel(exe, [D, *F], home)
    s.do("click 300 %d" % (s.ch - 30)); s.shot(out / "filtros.png")
    s.do("click 300 %d" % (s.ch - 34 - 16 - 30 - 20)); s.row(2); s.ok()
    check("cambiar de filtro", s.end(), (0, p("informe.pdf") + ["filter=1"]))

    s = Sel(exe, ["save=1", "name=foto.png", D, "filter=PNG\x1f*.png", "filter=JPEG\x1f*.jpg;*.jpeg",
                  "choice=q\x1fCalidad\x1fb", "opt=a\x1fAlta", "opt=b\x1fBaja", "choice=m\x1fGuardar los metadatos\x1ffalse"], home, light=True)
    s.do("click 300 %d" % (s.ch - 30), "click 300 %d" % (s.ch - 52 - 4 - 6 - 15))
    s.do("click 220 %d" % (s.ch - 52 - 8 - 20)); s.shot(out / "guardar-opciones.png"); s.ok()
    check("guardar: extensión del tipo y opciones", s.end(), (0, p("foto.jpg") + ["filter=1", "choice=q\x1fb", "choice=m\x1ftrue"]))

    s = Sel(exe, ["save=1", D, "filter=PNG\x1f*.png"], home)
    s.do("text nuevo~")
    check("guardar: añade la extensión", s.end(), (0, p("nuevo.png") + ["filter=0"]))

    s = Sel(exe, ["save=1", "name=costa.png", D], home)
    s.do("text ~"); time.sleep(.3)
    check("avisa antes de reemplazar", s.log().count("win "), 2)
    s.shot(out / "reemplazar.png"); s.do("text \x1b"); time.sleep(.3); s.cancel()
    check("y se puede volver atrás", s.end(), (1, []))

    s = Sel(exe, ["folder=1", D], home)
    s.shot(out / "carpeta.png"); s.row(1); s.ok()
    check("elegir una carpeta", s.end(), (0, p("Viaje")))
    s = Sel(exe, ["folder=1", D], home)
    s.ok()
    check("elegir la carpeta en la que se está", s.end(), (0, [f"file={img}"]))

    s = Sel(exe, [f"dir={home}", *F[2:]], home)
    s.do("text Im~", "text cos~")
    check("teclear salta a la coincidencia (entrar y abrir)", s.end(), (0, p("costa.png") + ["filter=0"]))

    s = Sel(exe, [D], home, screen="1024x600")
    check("cabe en 1024x600", s.H <= 600 - 28 - 96, True)
    s.shot(out / "1024x600.png"); s.do("text \x1b")
    check("Esc cancela", s.end(), (1, []))

    s = Sel(exe, ["kind=list", "text=¿Con qué programa se abre informe.pdf?", "item=Firefox", "item=Imágenes", "item=Notas"], home)
    s.do("click 200 %d" % (64 + 36 + 10)); s.shot(out / "abrir-con.png"); s.ok()
    check("lista de programas", s.end(), (0, ["item=1"]))
    print("capturas en", out)
    return bad


if __name__ == "__main__":
    sys.exit(main())
