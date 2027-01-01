#!/usr/bin/env python3
"""Cortes de luz sobre un registro de escrituras de QEMU (blklogwrites).

crash_log_check.py base.img registro N [semilla]    (TODOS=a:b: y todas las de ese tramo)

Para N instantes al azar reconstruye el disco como podria haber quedado: todo lo
escrito antes del ultimo vaciado de cache y, de lo posterior, un subconjunto
cualquiera. Reproduce el journal (e2fsck) y exige e2fsck -fn limpio y que se
cumplan las promesas de crash_log_load.c."""
import concurrent.futures as cf, os, random, re, shutil, struct, subprocess, sys, tempfile

base, logf, N = sys.argv[1], sys.argv[2], int(sys.argv[3])
seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
fs = os.environ.get('FSTYPE', 'ext4')
ents, log = [], open(logf, 'rb')
magic, _, nent, ss = struct.unpack('<QQQI', log.read(28))
assert magic == 0x6a736677736872, 'registro no valido'
size, off = os.path.getsize(logf), ss
while off + 32 <= size:
    log.seek(off)
    sec, ns, fl, dl = struct.unpack('<QQQQ', log.read(32))
    if not (ns or fl) or fl > 15:
        break
    off += ss
    ents.append((sec * ss, ns * ss, fl, off))
    if not fl & 4:
        off += ns * ss
flushes = [i for i, e in enumerate(ents) if e[2] & 1]
print(f'{len(ents)} escrituras, {len(flushes)} vaciados, {off >> 20} MiB')

def data(e):
    return os.pread(log.fileno(), e[1], e[3])
def put(fd, e):
    if e[1]:
        os.pwrite(fd, bytes(e[1]) if e[2] & 4 else data(e), e[0])
def cat(img, p):
    return subprocess.run(['debugfs', '-R', f'cat {p}', img], capture_output=True).stdout

def prueba(img, k, desc):
    bad = []
    if fs != 'ext2':
        # (debugfs no abre la imagen si un bitmap esta a medias antes de reproducir.)
        j = subprocess.run(['e2fsck', '-E', 'journal_only', '-y', img], capture_output=True,
                           text=True, errors='replace')
        if j.returncode & ~1:
            bad.append('el journal no se reproduce: ' + j.stdout[-200:].replace('\n', ' | '))
    r = subprocess.run(['e2fsck', '-fn', img], capture_output=True, text=True, errors='replace')
    if r.returncode:
        # Sin desmontar, los totales de libres del superbloque van con retraso (como en Linux).
        ls = [l for l in r.stdout.split('\n') if re.search(r'\?|wrong|error', l, re.I)]
        ls = [l for l in ls if not re.match(r'Free (blocks|inodes) count wrong \(|Fix\?', l)]
        # Un arbol de extents mas hondo de lo preciso es valido (Linux tambien los deja).
        ls = [l for l in ls if not re.search(r'extent tree \(at level \d+\) could be ', l)]
        if ls:
            bad.append('e2fsck: ' + ' | '.join(ls[:4]))
    a, b = cat(img, '/ord/a'), cat(img, '/ord/b')
    # `a` no pasa de i hasta que vuelve el fsync de `b` (que se reescribe en su sitio).
    nb = int(b[:10]) if b[:10].strip(b'\0') else 0
    if len(a) // 300 > nb + 1:
        bad.append(f'a tiene {len(a) // 300} registros y b se quedo en {nb}')
    if b[:10].strip(b'\0'):
        n = int(b[:10])
        if len(a) < n * 300:
            bad.append(f'b dice {n} y a solo tiene {len(a) // 300}')
        for i in range(1, n + 1):
            q = a[(i - 1) * 300:i * 300]
            if q[:10] != b'%010d' % i or q[12:] != bytes([97 + i % 26]) * 288:
                bad.append(f'registro {i} de a estropeado'); break
    g = cat(img, '/guarda')
    if g:
        try:
            i, n = int(g[:10]), int(g[11:21])
            ok = len(g) == n and g[24:] == bytes([65 + i % 26]) * (n - 24)
        except ValueError:
            ok = False
        if not ok:
            bad.append(f'guarda a medias ({len(g)} bytes, {g[:24]!r})')
    v = cat(img, '/vuelta')
    if v[:10].strip(b'\0'): # carga BURST
        n = int(v[:10])
        o = subprocess.run(['debugfs', '-f', '-', img], capture_output=True, text=True, errors='replace',
                           input=''.join(f'ls -p /raf/{d:04d}\n' for d in range(2600))).stdout
        vs = [int(x) for x in re.findall(r'/v(\d+)/', o)]
        if len(vs) != 2600 or not set(vs) <= {n, n + 1}:
            bad.append(f'vuelta {n}: {len(vs)} ficheros, vueltas {sorted(set(vs))}')
    if bad:
        keep = f'{logf}.fallo{k}.img'
        shutil.copy(img, keep)
        return f'corte {k} ({desc}): ' + '; '.join(bad) + f' -> {keep}'

rnd = random.Random(seed)
cuts = [rnd.randrange(len(ents)) for _ in range(N)]
if os.environ.get('TODOS'): # TODOS=a:b  ademas, cada escritura de ese tramo
    a, b = map(int, os.environ['TODOS'].split(':'))
    cuts += range(a, min(b, len(ents)))
cuts.sort()
work = tempfile.mkdtemp(prefix='corte.', dir=os.path.dirname(os.path.abspath(logf)))
cur = os.path.join(work, 'cur.img')
subprocess.run(['cp', '--sparse=always', base, cur], check=True)
fd, done, res = os.open(cur, os.O_RDWR), 0, []
with cf.ThreadPoolExecutor(int(os.environ.get('JOBS', '3'))) as ex:
    pend = []
    for n, k in enumerate(cuts):
        last = max((f for f in flushes if f <= k), default=-1)
        while done <= last: # hasta el vaciado: todo esta en el disco
            put(fd, ents[done]); done += 1
        img = os.path.join(work, f'{n}.img')
        subprocess.run(['cp', '--sparse=auto', cur, img], check=True)
        p = rnd.choice([0, .3, .5, .9, 1])
        extra = [e for e in ents[last + 1:k + 1] if rnd.random() < p]
        f2 = os.open(img, os.O_RDWR)
        for e in extra:
            put(f2, e)
        os.close(f2)
        def run(img=img, k=k, d=f'+{len(extra)}/{k - last}'):
            r = prueba(img, k, d); os.unlink(img); return r
        pend.append(ex.submit(run))
        if len(pend) >= 8:
            res.append(pend.pop(0).result())
    res += [p.result() for p in pend]
os.close(fd); shutil.rmtree(work)
bad = [r for r in res if r]
print('\n'.join(bad[:10]))
print(f'CORTES: {len(res) - len(bad)} bien, {len(bad)} mal')
sys.exit(bool(bad))
