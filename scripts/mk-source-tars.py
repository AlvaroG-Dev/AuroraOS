#!/usr/bin/env python3
"""Codigo fuente para la imagen (lo extrae aurora-src), partido para que las actualizaciones no lo reenvien
entero: un unico tar.gz eran 479 MiB y cualquier cambio de una linea obligaba a bajarlo de nuevo.
  auroraos.tar.gz       el codigo (kernel, user, scripts...): unos MiB, cambia en casi todas las versiones
  auroraos.d/NN.tar.gz  lo voluminoso que casi nunca cambia (build/, libs/, precompiled/, assets/,
                        third_party/), repartido en 64 trozos: un cambio solo reenvia el suyo
Mismo contenido = mismos ficheros (fechas, orden, permisos y propietario fijos).
Uso: scripts/mk-source-tars.py <salida>   (desde la raiz del repo)"""
import gzip
import os
import re
import stat
import subprocess
import sys
import tarfile
import zlib
from concurrent.futures import ProcessPoolExecutor

TROZOS = 64
GRANDES = {"build", "libs", "precompiled", "assets", "third_party"}
FUERA = re.compile(r"^(build/capturas/|build/[a-z_]*shot\.png|sysroot/|toolchain/|kernel/initrd\.tar|.*\.iso$)")
FECHA = 1767225600


def escribe(dst, ficheros):
    with open(dst + ".new", "wb") as raw, \
         gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=6, mtime=0) as gz, \
         tarfile.open(fileobj=gz, mode="w", format=tarfile.GNU_FORMAT) as tar:
        for f in ficheros:
            st = os.lstat(f)
            ti = tarfile.TarInfo("AuroraOS/" + f)
            ti.mtime = FECHA
            if stat.S_ISLNK(st.st_mode):
                ti.type, ti.linkname, ti.mode = tarfile.SYMTYPE, os.readlink(f), 0o777
                tar.addfile(ti)
            elif stat.S_ISREG(st.st_mode):
                ti.size, ti.mode = st.st_size, 0o755 if st.st_mode & 0o100 else 0o644
                with open(f, "rb") as fh:
                    tar.addfile(ti, fh)
    os.replace(dst + ".new", dst)


def main():
    out = sys.argv[1]
    os.makedirs(out + "/auroraos.d", exist_ok=True)
    # Siempre los 64, aunque alguno quede vacio: asi no sobran trozos de una compilacion anterior.
    grupos = {"%s/auroraos.d/%02d.tar.gz" % (out, i): [] for i in range(TROZOS)}
    codigo = grupos.setdefault(out + "/auroraos.tar.gz", [])
    lista = subprocess.run(["git", "ls-files", "-z"], stdout=subprocess.PIPE, check=True).stdout
    for f in sorted(set(os.fsdecode(lista).split("\0"))):
        if not f or FUERA.match(f) or not os.path.lexists(f):
            continue
        if "/" in f and f.split("/")[0] in GRANDES:
            n = zlib.crc32(os.fsencode(f)) % TROZOS
            grupos["%s/auroraos.d/%02d.tar.gz" % (out, n)].append(f)
        else:
            codigo.append(f)
    with ProcessPoolExecutor() as ex:
        for r in [ex.submit(escribe, d, l) for d, l in grupos.items()]:
            r.result()


main()
