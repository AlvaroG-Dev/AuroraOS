#!/usr/bin/env python3
"""Copia un grupo de ficheros de linux-firmware elegido por expresion regular.

Lo llama install-linux-firmware.sh para las lineas "@set <ERE> <sha256>" de
kernel/linuxkpi/firmware.list: familias con cientos de ficheros (uno por modelo
de portatil), donde una linea por fichero no aporta nada. El SHA-256 es el de la
lista "ruta sha256\\n" ordenada de todo el grupo, asi que un fichero cambiado, de
mas o de menos se nota igual. Los "Link:" de WHENCE se siguen; varios nombres con
el mismo contenido son un fichero y enlaces simbolicos a el.

Uso: install-firmware-set.py <linux-firmware> <destino>/lib/firmware <ERE> <sha256|->
"""
import hashlib
import os
import posixpath
import re
import shutil
import sys


def main():
    src, dest, ere, want = sys.argv[1:5]
    rx = re.compile(ere)
    links, names = {}, set()
    with open(os.path.join(src, "WHENCE"), encoding="utf-8") as f:
        for line in f:
            m = re.match(r'(File|Link|RawFile):\s*(.*)', line)
            if not m:
                continue
            val = m.group(2).strip()
            if m.group(1) == "Link":
                name, _, target = (p.strip().strip('"').replace("\\ ", " ") for p in val.partition(" -> "))
                links[name] = posixpath.normpath(posixpath.join(posixpath.dirname(name), target))
            else:
                name = val.strip('"').replace("\\ ", " ")
            if rx.fullmatch(name):
                names.add(name)

    def resolve(name):
        for _ in range(8):
            if os.path.isfile(os.path.join(src, name)):
                return name
            if name not in links:
                break
            name = links[name]
        sys.exit(f"[firmware] ERROR: {name} no esta en linux-firmware")

    sums, total, lines, todo = {}, hashlib.sha256(), 0, []
    for name in sorted(names):
        real = resolve(name)
        if real not in sums:
            with open(os.path.join(src, real), "rb") as f:
                sums[real] = hashlib.sha256(f.read()).hexdigest()
        total.update(f"{name} {sums[real]}\n".encode())
        todo.append((name, real))
    got = total.hexdigest()
    if want != "-" and got != want:
        sys.exit(f"[firmware] ERROR: el grupo {ere} no coincide: {got}")
    done, size = {}, 0
    for name, real in todo:
        out = os.path.join(dest, name)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        if os.path.lexists(out):
            os.unlink(out)
        if real in done:
            os.symlink(os.path.relpath(done[real], os.path.dirname(out)), out)
        else:
            shutil.copyfile(os.path.join(src, real), out)
            done[real] = out
            size += os.path.getsize(out)
    print(f"[firmware] {len(todo)} ficheros ({size >> 10} KiB) de {ere}" + (f" sha256 {got}" if want == "-" else ""))


main()
