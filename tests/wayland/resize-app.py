#!/usr/bin/env python3
"""App GTK3 de prueba de resize-host.py: pinta todo de verde (tardando un poco,
como una app pesada), cambia de tamaño sola y abre un diálogo modal. Ordenes por
stdin: size W H | dialog | close | quit."""
import sys, threading, time
import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import GLib, Gdk, Gtk

delay = float(sys.argv[1]) if len(sys.argv) > 1 else 0.03
win = Gtk.Window(title="prueba")
win.set_default_size(500, 300)
area = Gtk.DrawingArea()
area.set_size_request(320, 200)


def draw(w, cr):
    time.sleep(delay)
    cr.set_source_rgb(0, 1, 0)
    cr.paint()


area.connect("draw", draw)
win.add(area)
win.connect("destroy", Gtk.main_quit)
win.show_all()
dlg = None


def order(line):
    global dlg
    a = line.split()
    if a[0] == "size":
        win.resize(int(a[1]), int(a[2]))
    elif a[0] == "dialog":
        dlg = Gtk.MessageDialog(transient_for=win, modal=True, text="bloqueo",
                                buttons=Gtk.ButtonsType.OK)
        dlg.set_title("dialogo")
        dlg.show_all()
    elif a[0] == "close" and dlg:
        dlg.destroy()
    elif a[0] == "quit":
        Gtk.main_quit()


def reader():
    for line in sys.stdin:
        GLib.idle_add(order, line)


threading.Thread(target=reader, daemon=True).start()
Gtk.main()
