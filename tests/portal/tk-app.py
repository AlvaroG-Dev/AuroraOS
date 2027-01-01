# App tkinter de prueba de portal_host.py.
import sys, tkinter as tk
from tkinter import filedialog as fd
w = tk.Tk(); w.title("tk"); w.geometry("400x300"); ticks = [0]
def tick(): ticks[0] += 1; w.after(20, tick)
def go():
    tick()
    k = sys.argv[1]
    if k == "save":
        r = fd.asksaveasfilename(parent=w, title="Guardar tk", initialdir="/tmp", initialfile="a.txt", defaultextension=".txt",
                                 filetypes=[("Texto", ".txt .md"), ("Todos", "*")])
    elif k == "multi": r = fd.askopenfilenames(title="Abrir ñ")
    else: r = fd.askdirectory(parent=w)
    print(repr(r), ticks[0] > 3, w.tk.eval("set tk_library"), flush=True); w.destroy()
w.after(700, go); w.mainloop()
