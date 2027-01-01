# Apps de prueba de portal_host.py: piden un archivo como lo haría cualquier programa.
import sys
kind = sys.argv[1]
if kind.startswith("gtk3"):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gio, GLib, Gtk
    w = Gtk.Window(title="app"); w.set_default_size(400, 300); w.show_all()
    R = Gtk.ResponseType
    def ff(name, *pats):
        f = Gtk.FileFilter(); f.set_name(name)
        for p in pats:
            f.add_mime_type(p) if "/" in p else f.add_pattern(p)
        return f
    def go():
        A = Gtk.FileChooserAction
        if kind == "gtk3-save":
            d = Gtk.FileChooserDialog(title="Guardar dibujo", parent=w, action=A.SAVE)
            d.add_buttons("_Cancelar", R.CANCEL, "_Exportar", R.OK)
            d.set_do_overwrite_confirmation(True)
            d.set_current_folder("/tmp"); d.set_current_name("dibujo.png")
            pdf = ff("PDF", "*.pdf")
            d.add_filter(ff("PNG", "image/png")); d.add_filter(pdf)
            box = Gtk.Box(); chk = Gtk.CheckButton(label="Con fondo")
            cb = Gtk.ComboBoxText(); [cb.append_text(t) for t in ("72 ppp", "300 ppp")]; cb.set_active(0)
            box.add(chk); box.add(Gtk.Label(label="Calidad")); box.add(cb); box.show_all()
            d.set_extra_widget(box)
            print(d.get_current_name(), d.get_current_folder())
            r = d.run()
            print(int(r), d.get_filename(), d.get_current_folder(), d.get_current_name(), d.get_filter() == pdf, chk.get_active(), cb.get_active_text())
            d.destroy()
        elif kind == "gtk3-native":
            d = Gtk.FileChooserNative(title="Abrir", transient_for=w, action=A.OPEN, select_multiple=True)
            r = d.run()
            print(int(r), d.get_filenames())
        elif kind == "gtk3-cancel":
            d = Gtk.FileChooserDialog(title="Abrir", action=A.SELECT_FOLDER)
            d.add_buttons("gtk-cancel", R.CANCEL, "gtk-open", R.ACCEPT)
            print(int(d.run()), d.get_filename() is None)
            d.destroy()
        elif kind == "gtk3-destroy":
            d = Gtk.FileChooserDialog(title="Abrir", parent=w, action=A.OPEN)
            d.add_buttons("gtk-open", R.ACCEPT); d.show()
            GLib.timeout_add(1500, lambda: (d.destroy(), GLib.timeout_add(700, Gtk.main_quit), False)[-1])
            return False
        sys.stdout.flush(); Gtk.main_quit()
        return False
    GLib.timeout_add(900, go)
    Gtk.main()
else:
    if kind.startswith("qt5"):
        from PyQt5.QtWidgets import QApplication, QCheckBox, QDialog, QFileDialog, QWidget
        from PyQt5.QtCore import QTimer
    else:
        from PyQt6.QtWidgets import QApplication, QCheckBox, QDialog, QFileDialog, QWidget
        from PyQt6.QtCore import QTimer
    a = QApplication(sys.argv); w = QWidget(); w.resize(400, 300); w.show()
    def go():
        print(QFileDialog.getSaveFileName(w, "Guardar", "/tmp/x.txt", "Texto (*.txt);;PDF (*.pdf)"), flush=True)
        a.quit()
    def own():  # una app que pide el diálogo propio de Qt y le añade controles
        class Mine(QFileDialog):
            pass
        F = QFileDialog; multi = kind.endswith("multi")
        d = Mine(w, "Propio", "/tmp", "Texto (*.txt *.md);;PDF (*.pdf)")
        d.setOption(F.Option.DontUseNativeDialog if kind[2] == "6" else F.DontUseNativeDialog, True)
        if multi:
            d.setFileMode(F.FileMode.ExistingFiles if kind[2] == "6" else F.ExistingFiles)
        else:
            d.setAcceptMode(F.AcceptMode.AcceptSave if kind[2] == "6" else F.AcceptSave); d.selectFile("x.txt")
            c = QCheckBox("Capas"); d.layout().addWidget(c, 5, 1)
            def press():
                for t in QApplication.topLevelWidgets():
                    if isinstance(t, QDialog) and t is not d and t.isVisible():
                        print("opciones", t.windowTitle()); c.setChecked(True); t.accept(); return
                QTimer.singleShot(50, press)
            press()
        r = getattr(d, "exec", getattr(d, "exec_", None))()
        print(int(r), d.selectedFiles(), d.selectedNameFilter(), multi or (c.isChecked(), c.window() is d), flush=True)
        a.quit()
    if "-" in kind:
        go = own
    QTimer.singleShot(600, go)
    getattr(a, "exec", getattr(a, "exec_", None))()
