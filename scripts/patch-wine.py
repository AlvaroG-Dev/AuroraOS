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


# ---------------------------------------------------------------------------
# comdlg32.dll y shell32.dll: las funciones que abren el dialogo de archivos o de
# carpetas de Wine se reenvian a aurorafd.dll (user/aurora-wine), que pone el
# selector de Aurora. Solo cambia la tabla de exportacion: cada entrada pasa a ser
# un reenvio normal de Windows ("aurorafd.Funcion"). Detras quedan las direcciones
# originales ("AURORAFD", cuantas, RVA...) para lo que aurorafd.dll no atienda.
# El orden es el de los enum C_* y S_* de aurorafd.cpp.
# ---------------------------------------------------------------------------
FORWARD = {
    'comdlg32.dll': ('GetOpenFileNameA', 'GetOpenFileNameW', 'GetSaveFileNameA', 'GetSaveFileNameW',
                     'DllGetClassObject', 'CommDlgExtendedError'),
    'shell32.dll': ('SHBrowseForFolder', 'SHBrowseForFolderA', 'SHBrowseForFolderW'),
}


def forward_exports(path, names):
    data = bytearray(open(path, 'rb').read())
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    nsec, opt = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
    o = pe + 24
    dd = o + (112 if struct.unpack_from('<H', data, o)[0] == 0x20B else 96)
    erva, esz = struct.unpack_from('<II', data, dd)
    hdr = next((h for h in (o + opt + 40 * i for i in range(nsec))
                if struct.unpack_from('<I', data, h + 12)[0] <= erva < struct.unpack_from('<I', data, h + 12)[0] +
                struct.unpack_from('<I', data, h + 16)[0]), None)
    if hdr is None:
        return 'sin tabla de exportacion'
    va, rs, rp = struct.unpack_from('<III', data, hdr + 12)
    off = rp - va  # RVA -> fichero, todo dentro de la misma seccion
    if b'AURORAFD' in data[erva + off:erva + esz + off]:
        return None
    _, nn, af, an, ao = struct.unpack_from('<IIIII', data, erva + off + 20)
    slot = {}
    for i in range(nn):
        p = struct.unpack_from('<I', data, an + off + 4 * i)[0] + off
        slot[data[p:data.index(b'\0', p)].decode()] = af + off + 4 * struct.unpack_from('<H', data, ao + off + 2 * i)[0]
    if any(n not in slot for n in names):
        return 'faltan funciones'
    tail, at, orig, new = bytearray(), erva + esz, [], {}
    for n in names:
        orig.append(struct.unpack_from('<I', data, slot[n])[0])
        new[n] = at + len(tail)
        tail += b'aurorafd.' + n.encode() + b'\0'
    tail += b'AURORAFD' + struct.pack(f'<{len(orig) + 1}I', len(orig), *orig)
    end = esz + erva - va + len(tail)
    if end > rs or any(data[at + off:at + off + len(tail)]):
        return 'no queda sitio tras la tabla de exportacion'
    for n in names:
        struct.pack_into('<I', data, slot[n], new[n])
    data[at + off:at + off + len(tail)] = tail
    struct.pack_into('<I', data, dd + 4, esz + len(tail))
    if struct.unpack_from('<I', data, hdr + 8)[0] < end:
        struct.pack_into('<I', data, hdr + 8, end)
    with open(path + '.tmp', 'wb') as f:
        f.write(data)
    os.chmod(path + '.tmp', os.stat(path).st_mode)
    os.replace(path + '.tmp', path)
    return None


fd_src = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'installer/wine/lib')
for arch in ('x86_64', 'i386'):
    libdir = os.path.join(root, f'usr/lib/wine/{arch}-windows')
    src = os.path.join(fd_src, f'{arch}-windows/aurorafd.dll')
    if not os.path.isdir(libdir) or not os.path.exists(src):
        continue
    with open(src, 'rb') as f, open(os.path.join(libdir, 'aurorafd.dll'), 'wb') as g:
        g.write(f.read())
    for dll, names in FORWARD.items():
        err = forward_exports(os.path.join(libdir, dll), names)
        print(f'[patch-wine] {arch} {dll}: ' + (f'AVISO: {err}; sigue el selector de Wine' if err else 'selector de archivos de Aurora'))
