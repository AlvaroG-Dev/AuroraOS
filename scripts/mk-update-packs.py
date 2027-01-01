#!/usr/bin/env python3
"""Ficheros grandes de una version de aurora-update (lo llama mk-update-bundle.sh --archive).

  full-NN.tar.xz   todo el sistema. Cada uno es una ristra de flujos xz independientes: un fichero grande o
                   un punado de pequenos por flujo. Entero es un .tar.xz normal (asi lo usan los
                   aurora-update antiguos), pero tambien se puede bajar solo un tramo (HTTP Range): unos
                   flujos seguidos, descomprimidos, son un tar valido con esos ficheros y nada mas.
  INDEX.xz         que tramo hay que pedir para cada fichero:
                   fichero-full<TAB>inicio<TAB>longitud<TAB>bytes del fichero<TAB>ruta
  delta.tar.xz     cambios respecto a la version previa, para los aurora-update que no conocen INDEX

Uso: mk-update-packs.py <sysroot> <MANIFEST> <salida> [MANIFEST previo]"""
import lzma
import os
import sys
import tarfile
from collections import deque
from concurrent.futures import ThreadPoolExecutor

NIVEL = int(os.environ.get("XZ_LEVEL", "6"))
GRUPO = 1 << 20          # los ficheros pequenos se juntan hasta 1 MiB: comprime bien y casi no se baja de mas
BLOQUE = 8 << 20         # los grandes se parten en flujos de 8 MiB (se comprimen en paralelo)
TOPE = 1536 << 20        # por full-NN, sin comprimir (GitHub admite < 2 GiB por fichero)
RELLENO = b"\0" * 512


def comprime(b):
    return lzma.compress(b, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, preset=NIVEL)


def cabecera(ruta, linea, size, mtime):
    ti = tarfile.TarInfo(os.fsdecode(ruta))
    ti.size, ti.mtime, ti.mode = size, mtime, int(linea[2], 8)
    ti.uid, ti.gid = (int(x) for x in linea[3].split(b":"))
    return ti.tobuf(tarfile.GNU_FORMAT, "utf-8", "surrogateescape")


def flujos(raiz, lineas):
    """(datos sin comprimir, [(ruta, bytes)]) por flujo; las rutas van en el primero de cada tramo."""
    grupo, dentro = bytearray(), []
    for l in lineas:
        ruta = l[4]
        with open(os.path.join(raiz, ruta), "rb") as fh:
            st = os.fstat(fh.fileno())
            cab = cabecera(ruta, l, st.st_size, int(st.st_mtime))
            total = len(cab) + st.st_size
            if grupo and len(grupo) + total > GRUPO:
                yield bytes(grupo), dentro
                grupo, dentro = bytearray(), []
            if total <= BLOQUE:
                grupo += cab + fh.read(st.st_size) + RELLENO[: -st.st_size % 512]
                dentro.append((ruta, st.st_size))
                continue
            yield cab + fh.read(BLOQUE - len(cab)), [(ruta, st.st_size)]
            while True:
                b = fh.read(BLOQUE)
                if len(b) < BLOQUE:
                    yield b + RELLENO[: -st.st_size % 512], None
                    break
                yield b, None
    if grupo:
        yield bytes(grupo), dentro


def escribe(raiz, lineas, nombre, ex, indice=None):
    """Comprime en paralelo y en orden, sin tener mas de unos pocos flujos en memoria."""
    pos, abierto = 0, None     # abierto: tramo en curso [inicio, fin, rutas]
    with open(nombre, "wb") as out:
        def cierra():
            if abierto and indice is not None:
                for ruta, size in abierto[2]:
                    indice.append(b"%s\t%d\t%d\t%d\t%s\n" % (os.fsencode(os.path.basename(nombre)), abierto[0],
                                                             abierto[1] - abierto[0], size, ruta))
        cola, it = deque(), flujos(raiz, lineas)
        while True:
            while len(cola) < 2 * (os.cpu_count() or 1):
                x = next(it, None)
                if x is None:
                    break
                cola.append((ex.submit(comprime, x[0]) if x[0] else None, x[1]))
            if not cola:
                break
            fut, rutas = cola.popleft()
            z = fut.result() if fut else b""
            out.write(z)
            if rutas is not None:
                cierra()
                abierto = [pos, pos + len(z), rutas]
            else:
                abierto[1] = pos + len(z)
            pos += len(z)
        cierra()
        out.write(comprime(RELLENO * 2))    # fin de tar: fuera de todo tramo


def manifiesto(f):
    with open(f, "rb") as fh:
        return [l.rstrip(b"\n").split(b"\t") for l in fh]


def main():
    raiz, man, out = os.fsencode(sys.argv[1]), sys.argv[2], sys.argv[3]
    lineas = [l for l in manifiesto(man) if l[0] == b"f"]
    partes, acc = [[]], 0
    for l in lineas:
        sz = os.path.getsize(os.path.join(raiz, l[4]))
        if partes[-1] and acc + sz > TOPE:
            partes.append([])
            acc = 0
        partes[-1].append(l)
        acc += sz
    indice = []
    with ThreadPoolExecutor(os.cpu_count()) as ex:
        for i, p in enumerate(partes):
            escribe(raiz, p, "%s/full-%02d.tar.xz" % (out, i), ex, indice)
        if len(sys.argv) > 4:
            antes = {l[4]: l for l in manifiesto(sys.argv[4])}
            delta = [l for l in lineas if antes.get(l[4]) != l]
            escribe(raiz, delta, out + "/delta.tar.xz", ex)
            print("[bundle] delta: %d ficheros" % len(delta))
    with open(out + "/INDEX.xz", "wb") as f:
        f.write(comprime(b"".join(indice)))


main()
