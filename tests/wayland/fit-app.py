#!/usr/bin/env python3
"""App GTK3 de fit-host.py: fit-app.py alto|archivos. "alto" es un diálogo que no
puede medir menos de 900 px, con el botón al final: pulsarlo lo cierra."""
import sys
import gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk

if sys.argv[1] == "archivos":
    d = Gtk.FileChooserDialog(title="archivos", action=Gtk.FileChooserAction.SAVE)
    d.add_buttons("Cancelar", 0, "Guardar", 1)
    d.set_default_size(1100, 1000)
    d.connect("response", Gtk.main_quit)
else:
    d = Gtk.Window(title="alto")
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
    lab = Gtk.Label(label="contenido")
    lab.set_size_request(600, 860)
    but = Gtk.Button(label="Guardar")
    but.set_size_request(600, 40)
    but.connect("clicked", lambda *_: (print("PULSADO", flush=True), Gtk.main_quit()))
    box.pack_start(lab, True, True, 0)
    box.pack_start(but, False, False, 0)
    d.add(box)
d.show_all()
Gtk.main()
