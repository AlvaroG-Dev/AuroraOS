#!/usr/bin/env python3
"""Ajustes binarios de Wine para AuroraOS (idempotente).

win32u.so: al crear el escritorio, la primera app arranca explorer.exe y
espera solo 10 s a que este listo (NtUserWaitForInputIdle(proceso, 10000)).
Si explorer tarda mas (carga de Mesa/llvmpipe y Vulkan al enumerar GPUs, un
equipo lento, QEMU), la app falla con "The explorer process failed to start"
y no sale ninguna ventana. Se sube la espera a 120 s: si explorer esta listo
antes, la espera termina en cuanto lo esta.

Uso: patch-wine.py <raiz>   (p. ej. sysroot o build/wine/root)
"""
import os
import sys

root = sys.argv[1] if len(sys.argv) > 1 else 'sysroot'
def patch_win32u():
    path = os.path.join(root, 'usr/lib/wine/x86_64-unix/win32u.so')
    if not os.path.exists(path):
        print(f'[patch-wine] {path} no existe; nada que hacer')
        return

    # mov $10000,%esi ; addr32 call NtUserWaitForInputIdle
    old = bytes.fromhex('be10270000') + b'\x67\xe8'
    new = bytes.fromhex('bec0d40100') + b'\x67\xe8'   # 120000 ms
    data = bytearray(open(path, 'rb').read())
    n_old, n_new = data.count(old), data.count(new)
    if n_old == 0 and n_new == 1:
        print('[patch-wine] win32u.so ya parcheado (espera a explorer 120 s)')
        return
    if n_old != 1:
        print(f'[patch-wine] AVISO: win32u.so no tiene el patron esperado ({n_old} coincidencias); sin parchear')
        return
    i = data.find(old)
    data[i:i + len(new)] = new
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.chmod(tmp, os.stat(path).st_mode)
    os.replace(tmp, path)
    print(f'[patch-wine] win32u.so: espera a explorer 10 s -> 120 s (offset {i:#x})')


patch_win32u()


# ---------------------------------------------------------------------------
# user32.dll (64 y 32 bits): DrawFocusRect no dibuja nada. Es el rectangulo
# punteado de Windows alrededor del control con el foco (elemento de una
# lista, boton, casilla); en Aurora el foco ya se ve por el color de
# seleccion y el borde verde del tema. Se sustituye el principio de la
# funcion exportada por "devolver TRUE".
# ---------------------------------------------------------------------------
import struct


def export_offset(data, name):
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    nsec = struct.unpack_from('<H', data, pe + 6)[0]
    opt = struct.unpack_from('<H', data, pe + 20)[0]
    o = pe + 24
    dd = o + (112 if struct.unpack_from('<H', data, o)[0] == 0x20B else 96)
    erva, esz = struct.unpack_from('<II', data, dd)
    secs = [struct.unpack_from('<8sIIII', data, o + opt + 40 * i) for i in range(nsec)]

    def r2o(r):
        for _, vs, va, rs, rp in secs:
            if va <= r < va + max(vs, rs):
                return r - va + rp
        return None

    e = r2o(erva)
    if e is None:
        return None
    _, nn, af, an, ao = struct.unpack_from('<IIIII', data, e + 20)
    for i in range(nn):
        p = r2o(struct.unpack_from('<I', data, r2o(an) + 4 * i)[0])
        if data[p:p + len(name) + 1] == name + b'\0':
            ordi = struct.unpack_from('<H', data, r2o(ao) + 2 * i)[0]
            rva = struct.unpack_from('<I', data, r2o(af) + 4 * ordi)[0]
            if erva <= rva < erva + esz:
                return None  # export reenviado
            return r2o(rva)
    return None


for arch, stub in (('x86_64', bytes.fromhex('b801000000c3')),          # mov eax,1; ret
                   ('i386', bytes.fromhex('b801000000c20800'))):      # mov eax,1; ret 8
    dll = os.path.join(root, f'usr/lib/wine/{arch}-windows/user32.dll')
    if not os.path.exists(dll):
        continue
    data = bytearray(open(dll, 'rb').read())
    off = export_offset(data, b'DrawFocusRect')
    if off is None:
        print(f'[patch-wine] AVISO: {arch} user32.dll sin DrawFocusRect; sin parchear')
        continue
    if data[off:off + len(stub)] == stub:
        print(f'[patch-wine] {arch} user32.dll ya parcheado (sin rectangulo de foco)')
        continue
    data[off:off + len(stub)] = stub
    tmp = dll + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.chmod(tmp, os.stat(dll).st_mode)
    os.replace(tmp, dll)
    print(f'[patch-wine] {arch} user32.dll: DrawFocusRect sin dibujar (offset {off:#x})')
