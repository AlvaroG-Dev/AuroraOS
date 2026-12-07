#!/usr/bin/env python3
"""Arranca aurora.iso en QEMU (sin pantalla) y la maneja por pasos.

Uso: qemu-drive.py [-t seg] [-m MB] --boot-test "orden" ... --step MARCADOR=cmd;cmd ...

Cada --step espera a que MARCADOR aparezca en el log serie y entonces envia las
ordenes (separadas por ';') al monitor de QEMU. Ordenes especiales: `sleep N`
y `shot FICHERO.ppm` (screendump). Termina al ver el marcador DONE o por
timeout. Sin KVM (TCG) todo es lento: usar plazos largos.
"""
import argparse, os, socket, subprocess, sys, time

ap = argparse.ArgumentParser()
ap.add_argument('-t', type=int, default=600)
ap.add_argument('-m', default='512M')
ap.add_argument('--log', default='/tmp/boot-test.log')
ap.add_argument('--boot-test', action='append', default=[])
ap.add_argument('--step', action='append', default=[])
ap.add_argument('--done', default='DRIVE-DONE')
ap.add_argument('--cmdline', default='', help='linea del kernel (cmdline= de aurora.conf), p. ej. "aur.skip=1234:1111 lkpi.load=linuxkpi,lkpi_drm"')
ap.add_argument('--qemu', action='append', default=[], help='argumento extra para QEMU (repetible)')
ap.add_argument('--extra', action='append', default=[], help='argumento extra para QEMU (repetible), p. ej. --extra=-vga --extra=none')
ap.add_argument('--no-cdrom', action='store_true', help='no conectar aurora.iso como CD (arranque solo desde el USB, como en un PC sin lector)')
ap.add_argument('--smp', default='2')
ap.add_argument('--no-build', action='store_true', help='no ejecutar make iso (usa aurora.iso tal cual)')
a = ap.parse_args()
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(root)

bt = os.path.join('sysroot', 'system', 'boot-tests')
if a.boot_test:
    open(bt, 'w').write('\n'.join(a.boot_test) + '\n')
# aurora.conf con la linea del kernel pedida (solo se reescribe si cambia, para
# que make rehaga la imagen del ESP cuando toca y no en vano).
conf = open('bootloader/aurora.conf').read().splitlines()
conf = [l for l in conf if not l.strip().startswith('cmdline=')]
if a.cmdline:
    conf.append('cmdline=' + a.cmdline)
conf = '\n'.join(conf) + '\n'
os.makedirs('build', exist_ok=True)
cf = 'build/drive-aurora.conf'
if not os.path.exists(cf) or open(cf).read() != conf:
    open(cf, 'w').write(conf)
r = subprocess.run(['true'] if a.no_build else ['make', 'iso', 'KUR_CC=gcc', 'AURORA_CONF=' + cf],
                   stdout=open('/tmp/drive-build.log', 'w'), stderr=subprocess.STDOUT)
if os.path.exists(bt):
    os.remove(bt)
if r.returncode:
    sys.exit('build fallo, ver /tmp/drive-build.log')

subprocess.run(['cp', '/usr/share/OVMF/OVMF_VARS_4M.fd', 'OVMF_VARS.fd'])
for f in (a.log, '/tmp/qmon.sock'):
    if os.path.exists(f):
        os.remove(f)
q = subprocess.Popen([
    'qemu-system-x86_64',
    '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
    '-drive', 'if=pflash,format=raw,file=OVMF_VARS.fd',
    '-m', a.m, '-no-reboot', '-smp', a.smp] + ([] if a.no_cdrom else ['-cdrom', 'aurora.iso']) + [
    '-display', 'none', '-monitor', 'unix:/tmp/qmon.sock,server,nowait',
    '-serial', 'file:' + a.log,
    # Dispositivos PCI para las pruebas de LinuxKPI (L3): `edu` (MMIO, INTx,
    # MSI, DMA con mascara de 28 bits) y `virtio-rng-pci` (MSI-X, virtqueue).
    # Ningun driver de Aurora los reclama.
    '-device', 'edu'] + a.extra
    # En q35 el virtio-rng cuelga de un puerto raiz PCIe (asi tiene capability
    # PM y PCIe: pruebas de D3hot y ASPM de L9). Con una IOMMU virtual, virtio
    # solo traduce si se pide iommu_platform.
    + (['-device', 'pcie-root-port,id=lkpirp', '-device',
        'virtio-rng-pci,bus=lkpirp,disable-legacy=on'
        + (',iommu_platform=on,ats=off' if any('intel-iommu' in x for x in a.extra) else '')]
       if 'q35' in a.extra else ['-device', 'virtio-rng-pci']))

for _ in range(60):
    if os.path.exists('/tmp/qmon.sock'):
        break
    time.sleep(0.5)
s = socket.socket(socket.AF_UNIX)
s.connect('/tmp/qmon.sock')
s.settimeout(0.2)

def mon(cmd):
    s.send((cmd + '\n').encode())
    time.sleep(0.4)
    try:
        s.recv(65536)
    except Exception:
        pass

def mon_save(cmd, path):
    s.send((cmd + '\n').encode())
    time.sleep(1.5)
    out = b''
    try:
        while True:
            d = s.recv(65536)
            if not d:
                break
            out += d
    except Exception:
        pass
    open(path, 'wb').write(out)

def mon_text(cmd, wait=1.5):
    s.send((cmd + '\n').encode())
    time.sleep(wait)
    out = b''
    try:
        while True:
            d = s.recv(65536)
            if not d:
                break
            out += d
    except Exception:
        pass
    return out.decode('latin1')

def stackdump(path):
    import re
    out = ''
    for rnd in range(2):
        regs = mon_text('info registers -a')
        out += '=== ronda %d\n' % rnd + regs
        cpus = re.split(r'CPU#(\d+)', regs)
        for k in range(1, len(cpus), 2):
            m = re.search(r'RSP=([0-9a-f]+)', cpus[k + 1])
            if m:
                mon_text('cpu ' + cpus[k], 0.3)
                out += '--- pila cpu%s\n' % cpus[k] + mon_text('x/96gx 0x' + m.group(1), 1.0)
        time.sleep(3)
    open(path, 'wb').write(out.encode('latin1'))

def log():
    try:
        return open(a.log, 'rb').read().decode('latin1')
    except Exception:
        return ''

steps = [x.split('=', 1) for x in a.step]
t0 = time.time()
i = 0
try:
    while time.time() - t0 < a.t and q.poll() is None:
        text = log()
        if i < len(steps) and steps[i][0] in text:
            for c in steps[i][1].split(';'):
                c = c.strip()
                if c.startswith('sleep '):
                    time.sleep(float(c.split()[1]))
                elif c.startswith('stackdump '):
                    stackdump(c.split(None, 1)[1])
                elif c.startswith('regs '):
                    mon_save('info registers -a', c.split(None, 1)[1])
                elif c.startswith('shot '):
                    mon('screendump ' + c.split(None, 1)[1])
                elif c:
                    mon(c)
            print('paso %d (%s) ejecutado a los %ds' % (i + 1, steps[i][0], time.time() - t0), flush=True)
            i += 1
            continue
        if a.done in text:
            break
        time.sleep(1)
finally:
    q.terminate()
    try:
        q.wait(10)
    except Exception:
        q.kill()
print('pasos hechos: %d/%d' % (i, len(steps)))
