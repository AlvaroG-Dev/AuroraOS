# Plan de seguridad de AuroraOS

Estado: propuesta (2026-12-04), basada en una lectura del código de `main` (d91149b5).
Ningún cambio de kernel incluido: este documento solo prioriza y especifica.

## Principios

1. **Detectar por CPUID, nunca asumir.** Cada defensa de hardware se activa solo si la CPU la tiene. Sin ella, el sistema arranca igual (p. ej. la Portégé Haswell) y se aplica un sustituto por software o se avisa en el log.
2. **Nada de pruebas manuales sueltas en el PC real.** Cada mejora lleva un test de QEMU (`REGISTER_TEST` o `users-test`) y una línea de log `[SEC] ...` que el diagnóstico de arranque ya existente recoge. QEMU con `-cpu max` y con `-cpu Haswell` / `-cpu qemu64` cubre ambos caminos (con y sin la característica).
3. **Interruptor de vuelta atrás** por cmdline para cada defensa (`sec.smap=0`, `sec.aslr=0`...), igual que `aur.login=root`. Defecto: activado. Así un fallo en hardware real se arregla editando `aurora.conf`, sin recompilar.
4. Las defensas no pueden romper Wine, glibc, Mesa, GTK/Qt, la mini-VM ni LinuxKPI (la compatibilidad es un objetivo central). Por eso W^X estricto va tras un interruptor y empieza solo en el kernel.

## Lo que ya hay (verificado en el código)

- Credenciales POSIX, capabilities (`cap_raised`, `CAP_SETUID`, `CAP_SYS_MODULE`, `CAP_SYS_BOOT`, `CAP_SYS_PTRACE`...), setuid en execve, PAM, `aurora-switch`, login por usuario (Plan_Usuarios U0-U8).
- NX activado (EFER.NXE en `boot.asm` y `smp_trampoline.asm`); el kernel marca RAM y MMIO con `PTE_NX`; `mmap`/`mprotect` ponen NX si no hay `PROT_EXEC`; `elf.c` pone NX a segmentos sin X.
- `copy_from_user`/`copy_to_user` con `access_ok` (límite 0x0000800000000000) y tabla de fixups (`uaccess_asm.asm`): un puntero malo da `-EFAULT`, no oops.
- Comprobaciones de privilegio en mount/umount (`euid==0`), módulos (`CAP_SYS_MODULE`), reboot, mknod, setrlimit, puertos <1024, ptrace/lectura de otro pid.
- Los `.kur` llevan hash SHA-256 de manifiesto (`kur_loader.c`): protege contra corrupción, **no** contra un atacante (el hash va dentro del propio fichero).
- IOMMU VT-d implementado pero apagado por omisión (`iommu=on`).

## Estado de implementación (2026-12-19)

Ramas `claude/seguridad-s1` -> `-s2` -> `-s3` -> `-s4` -> `-s5` -> `-s6` -> `-s7` (acumulativas, sin fusionar a main).

| Mejora | Estado |
|---|---|
| S1 CSPRNG ChaCha20 (RDSEED/RDRAND por CPUID + jitter) en getrandom, urandom, AT_RANDOM, ISN TCP | hecho, probado en QEMU |
| S4 `vm.mmap_min_addr` = 64 KiB | hecho, probado |
| S5 `kernel.kptr_restrict` (y `dmesg_restrict`, apagado por omisión) | hecho; la comparación root/nobody en /proc/modules solo se ejercita con módulos cargados |
| S2 SMEP/SMAP | el BSP ya los activaba (paging.c) y uaccess.c parchea stac/clac sin SMAP; faltaba en los AP: corregido |
| S2 UMIP | hecho, opt-in con `sec.umip=1` (falta emular sgdt/sidt/smsw para activarlo por defecto) |
| M1 ASLR (pila, mmap, brk, PIE, intérprete) | hecho: `kernel.randomize_va_space`, `sec.aslr`, `personality(ADDR_NO_RANDOMIZE)` |
| S6 parcial: `/tmp`, `/var`, `/run`, `/dev/shm` con nosuid+nodev (los bind tras pivot_root heredan las banderas) | hecho, probado (sec_test) |
| M4 parcial (red): sin respuesta a ping de broadcast, límite de 200 respuestas/s, origen IP imposible descartado, tope de 64 conexiones a medio abrir por escuchador con caducidad de 30 s | hecho, probado (test de ICMP); falta firewall con reglas y SYN cookies |
| S3 W^X del kernel: `.text` RX, rodata RO+NX, datos NX, alias en el mapa directo, y módulos `.kur` con secciones por permisos (`sec.wx=0`, `sec.modwx=0`) | hecho, probado Haswell y max |
| M4 firewall con estado (`kernel/net/filter.c`): cadenas IN/OUT, reglas por protocolo, red, puertos, interfaz y estado (NEW/ESTABLISHED/RELATED/INVALID), tabla de conexiones de 2048 entradas, `/proc/net/firewall`, herramienta `aurora-fw` y panel Cortafuegos en Configuración (`sec.fw=0` lo apaga) | hecho, ver abajo |
| S7 aislamiento para navegadores/Electron: seccomp-bpf (`seccomp(2)`, `prctl`, TRAP/SIGSYS, TSYNC implícito), espacios de usuario con `uid_map`/`gid_map`/`setgroups`, `chroot`, `unshare`/`clone` con `CLONE_NEW*` (UTS e IPC reales, red aislada, PID/NS/CGROUP aceptados) y `sec.userns=0` / `user.max_user_namespaces` como interruptores | hecho en el kernel, probado en QEMU Haswell y max; ver abajo |
| Resto (M2, M3, M5, M6, L1-L4, SYN cookies) | pendiente |

### Cortafuegos (S6)

- Se aplica en `ip_input` (entrada) e `ip_output` (salida). El tráfico por loopback o de la máquina hacia sí misma nunca se filtra. No hay reenvío, así que no existe cadena FORWARD.
- Solo los paquetes **aceptados** crean o refrescan conexiones: lo que las reglas descartan no llena la tabla. Caducidades: TCP en handshake 30 s, establecido 2 h, tras FIN/RST 60 s, UDP 30 s (180 s con respuesta), ICMP 30 s.
- Arranque: el kernel empieza con política ACCEPT (no rompe nada si falta userspace). `init` ejecuta `aurora-fw apply`: carga `/data/aurora-fw/rules` o `/etc/aurora-fw.rules`; si no hay ficheros aplica el perfil recomendado: política ACCEPT en ambas cadenas, con las respuestas siempre aceptadas, INVALID descartado y las conexiones NUEVAS de entrada bloqueadas solo para servicios peligrosos (FTP, telnet, rpcbind, NetBIOS/SMB, r-services, MSSQL, NFS, MySQL, RDP, PostgreSQL, VNC, WinRM, Redis, Elasticsearch, memcached, MongoDB; UDP: TFTP, rpcbind, NetBIOS, SNMP, NFS, memcached). SSH y el resto de puertos quedan abiertos.
- Efecto práctico: solo los servicios de la lista anterior dejan de recibir conexiones nuevas desde fuera; `aurora-fw allow PUERTO` (o el panel) los reabre. Para desactivarlo del todo: `sec.fw=0`, `aurora-fw disable` o el interruptor del panel.
- Requiere CAP_NET_ADMIN para cambiar reglas; cualquiera puede leerlas.
- CPU: ninguna instrucción especial; funciona igual en Haswell y en CPU nuevas. Coste: una búsqueda hash de 4 entradas por paquete más recorrer las reglas.
- Falta: SYN cookies, NAT, reglas con límite de tasa y registro persistente.

Prueba: `user/glibc/apps/sec_test` (boot-test) y el test de kernel `security: CR4 ...`.

### Aislamiento para Chrome, VS Code y Firefox (S7)

Lo que usan sus sandbox y ya existe en el kernel:

- **seccomp-bpf** (`kernel/seccomp.c`): `prctl(PR_SET_SECCOMP)`, `prctl(PR_GET_SECCOMP)` y `seccomp(2)` (modo estricto y filtro, `SECCOMP_FILTER_FLAG_TSYNC` aceptado). Validador de cBPF como el de Linux (solo cargas alineadas dentro de `seccomp_data`, saltos dentro del programa, último insn RET), intérprete, filtros apilados que se heredan por fork y execve. Acciones: ALLOW, ERRNO, TRAP (SIGSYS con `si_code`, `si_syscall`, `si_arch` y `si_call_addr`), KILL_THREAD/KILL_PROCESS (matan el proceso). `USER_NOTIF` y `TRACE` se tratan como ERRNO(ENOSYS). Instalar un filtro exige `no_new_privs` o CAP_SYS_ADMIN. `/proc/PID/status` muestra `NoNewPrivs` y `Seccomp`.
- **Espacios de usuario** (`kernel/userns.c`): las credenciales guardan siempre el id del kernel; `getuid`, `stat`, `chown`, `getgroups`, `setuid`... y `/proc/PID/status` traducen con el mapa del espacio. `/proc/PID/uid_map`, `gid_map` y `setgroups` con las reglas de Linux (un mapeo por espacio, un proceso sin privilegios solo puede mapear su propio uid y exige `setgroups=deny` para el gid_map, el padre con CAP_SETUID/SETGID puede mapear rangos). Las capacidades dentro de un espacio de usuario solo valen para operaciones del propio espacio (`chroot`, `setuid` dentro del mapa, hostname de un UTS propio) y nunca para lo global (montar, cargar módulos, reiniciar...). Anidados hasta 32 niveles. `sec.userns=0` en la línea de órdenes o `user.max_user_namespaces=0` lo desactivan.
- **chroot** con raíz por proceso: las rutas absolutas cuelgan de la raíz y `..` no la sobrepasa; `getcwd` devuelve la ruta dentro de la jaula. Chromium (`chroot("/proc/self/fdinfo")`) y Firefox lo usan; por eso existe `/proc/PID/fdinfo` (vacío).
- **`unshare` y `clone` con `CLONE_NEW*`**: USER (real); UTS (hostname propio, `sethostname`/`uname` por espacio); IPC (colas, semáforos y memoria SysV con espacio de claves propio); NET (aislado: el proceso no puede crear sockets IP, sí AF_UNIX y netlink); PID, NS (montajes) y CGROUP/TIME se aceptan sin efecto.

**Limitaciones conocidas (honestas):**

- Los pid no se renumeran dentro de un espacio PID: el proceso no ve pid 1 y puede ver y señalar los demás procesos del sistema. Los navegadores lo toleran; el aislamiento de procesos es más débil que en Linux.
- El espacio de red aislado no ofrece ni siquiera loopback IP (se niega AF_INET). Un navegador no lo necesita en sus procesos de contenido.
- El espacio de montajes no existe de verdad: `mount` dentro de un espacio de usuario falla (EPERM) y no se puede hacer `pivot_root`. Basta para Chromium y Firefox (usan chroot), no para `bwrap`/Flatpak.
- chroot no reinterpreta enlaces simbólicos absolutos dentro de la jaula y no impide el escape clásico de un root dentro del propio chroot (como en Linux, solo `CAP_SYS_CHROOT` + userns lo acota).
- Los hilos comparten raíz y espacios (no hay `setns`).
- Chromium y Electron se niegan a arrancar su sandbox como uid 0, y Aurora corre el escritorio como root: `aurora-run` sigue añadiendo `--no-sandbox` a las apps Electron hasta que haya sesión de usuario sin privilegios. Firefox sí admite root.
- Firefox: el lanzador `/usr/bin/firefox` mantiene `MOZ_DISABLE_*_SANDBOX` por omisión (comportamiento que ya funcionaba). El sandbox se activa con `aurora-sandbox on` (crea `/etc/aurora/sandbox`); `aurora-sandbox-probe` comprueba que el kernel ofrece lo necesario. Sin probar con el navegador real todavía.

CPU: nada especial; todo es software, igual en Haswell y en CPU nuevas. Coste: una comprobación del filtro por syscall solo en procesos que lo instalaron (los demás no pagan nada).

Pruebas (`sec_test`): ERRNO/KILL/TRAP, apilado, herencia por fork+execve, modo estricto, programas inválidos, lista blanca estilo navegador; userns sin privilegios con auto-mapa, mapas ajenos rechazados, escritura del mapa por el padre, anidado, clone `NEWUSER|NEWPID|NEWNET` + `chroot("/proc/self/fdinfo")` como Chromium, UTS e IPC aislados, chroot de root.

## Lo que falta (hallazgos)

| Hallazgo | Dónde | Gravedad |
|---|---|---|
| Aleatoriedad débil: `getrandom`, AT_RANDOM y el ISN de TCP salen de `rdtsc` + xorshift. Predecible, sin RDRAND/RDSEED ni pool | `syscall.c` k_getrandom, `process.c` ~454, `net/tcp.c` tcp_pick_isn | **Alta**: claves TLS/SSH, ISN, canarios de glibc |
| Sin SMEP/SMAP/UMIP: CR4 solo activa OSFXSR/OSXMMEXCPT/OSXSAVE; no hay stac/clac | `main.c` ~230, `cpu.c` | Alta |
| Sin ASLR de usuario: pila `0x7FFFF0000000`, mmap `0x7e0000000000`, intérprete `0x7f0000000000`, PIE `0x555555554000`, brk tras el ejecutable, sin aleatorizar | `process.c` | Alta |
| Sin KASLR; sin `-fstack-protector` en kernel ni en `.kur`; sin permiso `W^X` verificado para el kernel (mapa directo y `.text`) | `kernel/Makefile`, `paging.c` | Media-alta |
| Sin protección de espacio cero: `mmap` de página 0 / `vm.mmap_min_addr` | `pf.c` | Media |
| `mprotect` y `mmap` permiten W+X simultáneo (necesario hoy para JIT y Wine) | `pf.c` | Media (política) |
| Los `.kur` no están firmados; `init_module` solo exige `CAP_SYS_MODULE` | `kur_loader.c`, `kmod_sys.c` | Media (cadena de arranque) |
| Sin firewall ni filtrado de paquetes; sin SYN cookies/limites de conexiones medio abiertas | `kernel/net` | Media (alta con red abierta) |
| `/etc/sudo-nopasswd` y `/etc/shadow` con `*` (live): correcto para live, peligroso si se instala | `etc/` | Media: asegurar que el instalador los cambia |
| `/proc/kallsyms`, dmesg, punteros del kernel en logs/procfs sin restricción (`kptr_restrict`) | `procfs.c`, `klog.c` | Media (anula KASLR) |
| Sin Secure Boot ni verificación del kernel/initrd; sin actualizaciones firmadas | bootloader | Media (larga) |
| Sin seccomp, sin namespaces (CLONE_* rechazados), sin ptrace real | `syscall.c` | Baja-media |
| DMA sin IOMMU por omisión (periférico malicioso/driver) | `iommu.c` | Baja-media |
| Canarios/PIE/RELRO/FORTIFY de userland no verificados (el toolchain usa `--enable-default-pie`) | scripts toolchain | Baja: se comprueba con `readelf` |

## Mejoras priorizadas

Leyenda: Coste = S (<1 día), M (1-3 días), L (más). CPU = requisito; Fallback = qué pasa sin él.

### Nivel A: fácil, seguro y aplicable ya

**S1. Generador aleatorio real (`kernel/random.c`)** — cubre predictibilidad de claves, ISN, canarios, ASLR (base de todo lo demás).
- Coste: S-M. Sin requisitos.
- CPU: RDSEED/RDRAND (CPUID.7.0:EBX[18] / CPUID.1:ECX[30]) si existen; con ellos se mezcla en cada recarga. Haswell tiene RDRAND (Ivy Bridge+) y RDSEED (Broadwell+); Haswell lleva RDRAND.
- Fallback: pool ChaCha20 sembrado con RDTSC de jitter de interrupciones y teclado/ratón/disco/red (como `add_interrupt_randomness`), y semilla guardada en disco (`/var/lib/random-seed`) al apagar. `getrandom` bloquea hasta tener 128 bits de entropía salvo `GRND_INSECURE`; con RDRAND/RDSEED se llega al instante. Se vuelve a usar en `/dev/random`, `/dev/urandom`, AT_RANDOM, ISN TCP (RFC 6528: hash(ip,puerto,secreto)+reloj) y puertos efímeros.
- Test: QEMU `-cpu qemu64` (sin RDRAND) y `-cpu max`; test estadístico simple y que `getrandom` no repite 1000 bloques.

**S2. UMIP, SMEP y SMAP si existen (cpu.c, un solo sitio, BSP y APs)**
- UMIP: CPUID.7.0:ECX[2] → CR4.UMIP (bit 11). Coste S. Desde Tiger Lake; Haswell no la tiene → se ignora.
- SMEP: CPUID.7.0:EBX[7] → CR4.SMEP (bit 20). Haswell la tiene (Ivy Bridge+). Coste S. Cuidado: el kernel nunca debe ejecutar páginas de usuario; hay que auditar los saltos desde el trampolín/`uaccess` y activarlo también en cada AP (`smp_boot.c`).
- SMAP: CPUID.7.0:EBX[20] → CR4.SMAP (bit 21). Haswell no la tiene; Broadwell+ sí. Coste M: exige envolver `uaccess_asm.asm` con `stac`/`clac` y revisar los accesos directos a memoria de usuario fuera de `copy_*` (p. ej. `ipc.c` ya menciona un bug de stac/clac anterior; grep de punteros de usuario deref directo). La tabla de fixups ya existe, así que el riesgo es bajo.
- Fallback sin SMAP: ya se valida con `access_ok` y los fixups; se registra `[SEC] SMAP no disponible`. Sin SMEP: igual.
- Interruptores: `sec.smep=0`, `sec.smap=0`, `sec.umip=0`. Los tests de QEMU con `-cpu Haswell` (SMEP sí, SMAP no) y `-cpu max` cubren ambas.
- Prueba negativa en kernel test: un hilo de prueba intenta ejecutar/leer una página de usuario y debe fallar con #PF, no con ejecución.

**S3. Mapa directo y kernel con W^X real**
- `.text` RX, `.rodata` R+NX, `.data`/`.bss`/heap RW+NX; ya hay NX en RAM y MMIO, falta partir `.text` y `.rodata` del mapa. Activar `CR0.WP` si no lo está. Coste S-M. Sin requisitos de CPU (NX ya es base x86-64).
- Fallback: en CPUs sin NX (no hay en x86-64 práctico) se salta. Test: escribir en `.text` desde el kernel provoca #PF.

**S4. `vm.mmap_min_addr` = 64 KiB** (rechazar mapear < 0x10000 salvo root con `CAP_SYS_RAWIO`). Coste S. Mata ataques de NULL-deref en el kernel.

**S5. Ocultar punteros y logs (`kptr_restrict`, `dmesg_restrict`)**
- `/proc/kallsyms`, `/proc/modules`, `%p` en el log para no-root y en procfs: mostrar 0 salvo `CAP_SYSLOG`. Coste S. Hace útil KASLR más tarde.

**S6. Endurecimiento de políticas triviales**
- `sudo-nopasswd` y contraseñas `*` solo en live: instalador crea cuentas con hash (yescrypt/SHA-512 con sal aleatoria del punto S1), `PermitRoot` desactivado en el sistema instalado.
- `/tmp`, `/dev/shm`, `/run` con `nosuid,nodev` (y `noexec` opcional); `/proc` con `hidepid=2` opcional.
- Coste S. Sin CPU.

### Nivel B: medio (valor alto, algo de riesgo de regresión)

**M1. ASLR de usuario (pila, mmap, brk, intérprete, PIE)**
- Aleatorizar con S1: pila ±16 GiB alineado a 16 B (28 bits de entropía), mmap base ±(2^28 páginas), brk (13 bits) y base PIE/intérprete. Interruptor `kernel.randomize_va_space` (0/1/2) en sysctl y `personality(ADDR_NO_RANDOMIZE)`; sin ASLR para procesos con esa bandera y para `aur.aslr=0`.
- Cuidado conocido: Wine reserva la zona baja y necesita direcciones concretas (`MAP_FIXED_NOREPLACE`); se aleatoriza solo cuando el hint no es explícito. Coste M. Sin CPU.
- Tests: mismo binario dos veces → direcciones distintas; suite de Wine/glibc sin regresión.

**M2. KASLR**
- Kernel linkado en 0xFFFFFFFF80000000 (`-mcmodel=kernel`). KASLR por deslizamiento de hasta 1 GiB en el bootloader UEFI (relocalizando tablas de página; ya existe el código que construye el mapeo). Requiere kernel PIE o relocaciones (`.rela.dyn`), alto coste.
- Opción intermedia barata: aleatorizar el heap del kernel y las pilas de kernel (guard pages ya?) y la base de módulos `.kur` (cada carga en una dirección aleatoria; ya los carga `kur_loader`). Coste M.
- Sin requisitos de CPU; en BIOS legacy sin entropía se deja desactivado.
- Es un seguro secundario: depende de S5.

**M3. Stack protector en kernel y `.kur`**
- Quitar `-fno-stack-protector` y usar `-fstack-protector-strong` con `__stack_chk_guard` per-CPU (leído de `%gs:0x28`, ya que usamos `-mcmodel=kernel`) y `__stack_chk_fail` → panic con log. Canario aleatorio por tarea desde S1. Coste M (hay que arreglar los archivos de ASM, el cambio de contexto y los hilos de arranque). Sin CPU.
- Fallback: ninguno hace falta; puede limitarse a los ficheros de red/FS/syscall primero (parsers de datos no confiables).

**M4. Firewall mínimo con estado (`kernel/net/filter.c`)**
- Cadenas INPUT/OUTPUT/FORWARD simples con reglas (proto, IP/máscara, puertos, interfaz, estado NEW/ESTABLISHED). Defecto del sistema instalado: permitir salida, entrada solo ESTABLISHED/RELATED, ICMP limitado y DHCP/ARP. Live: igual (no hay servicios).
- Más: SYN cookies / backlog limitado, límite de tasa ICMP, `rp_filter`, ignorar ICMP redirects y source-route, ISN seguro (S1), puertos efímeros aleatorios. Coste M-L. Sin CPU.
- Configuración desde `aurora-fw` (herramienta propia, no iptables); interfaz posterior compatible con `nft` si hace falta.

**M5. Sandbox de aplicaciones**
- Fase 1: `no_new_privs` (`prctl(PR_SET_NO_NEW_PRIVS)`), completar `prctl` de capacidades ya hecho, `rlimit` por usuario. Coste S.
- Fase 2: seccomp-bpf modo 2 (filtro cBPF simple; el intérprete cBPF es pequeño). Necesario para Chromium/Firefox/Flatpak. Coste M.
- Fase 3: namespaces mínimos (mount, pid, net, user) y `chroot`/`pivot_root` seguro; hoy `CLONE_*` se rechaza con `-EINVAL`. Coste L.
- Fase 4: perfiles por app en `.desktop` (aurora-run): solo red, sin red, solo /home/usuario/Descargas.
- Sin CPU. Aplicable a todos los equipos.

**M6. Revisión de syscalls y drivers de usuario (`.aur`)**
- Auditoría de todos los ioctl de `/dev` (`dma_user`, `msi_user`, `gpu_proxy`, `block_proxy`, `input_proxy`, `irq_user`): comprobar capacidad (`CAP_SYS_RAWIO` / pertenencia a grupo `video`/`input`), límites de tamaño y validación de punteros. Los drivers `.aur` corren en ring 3: confiar en el IOMMU (siguiente punto) para el DMA. Coste M.
- Fuzzing: arnés de syscalls aleatorias en QEMU (un proceso de usuario genera llamadas con argumentos raros y el kernel debe devolver errores, no colgarse). Coste M, detecta gran parte de los fallos de la lista anterior.

### Nivel C: largo plazo / dependen del hardware

**L1. IOMMU activado por omisión**
- VT-d ya implementado (`iommu.c`, L9, apagado). Pasarlo a `auto` cuando haya DMAR válido y haya una tabla de dispositivos conocidos que funcionan (L9 se probará en la Portégé con `iommu.igfx=off`). Sin DMAR (equipos antiguos): se avisa y se sigue sin él. Riesgo alto de regresión en gráficos: primero solo para USB/NIC/NVMe.

**L2. Arranque seguro y firmas**
- Fase 1 (sin Secure Boot de firmware): el bootloader UEFI verifica SHA-256 de `kernel.elf` e `initrd` contra un manifiesto firmado (Ed25519, clave pública incrustada en el bootloader) y arranca igualmente con aviso si falla (modo `sec.verify=warn`; `enforce` opcional). Coste M.
- Fase 2: firmar los `.kur` (el manifiesto ya tiene hash; añadir firma Ed25519 con la clave del sistema y carga de claves de usuario por MOK-like). `init_module` rechaza lo no firmado con `sec.modsig=enforce`. Coste M.
- Fase 3: compatibilidad con Secure Boot de UEFI (shim firmado por Microsoft o clave propia + MOK) y medición TPM 2.0 si existe (CRB/TIS); sin TPM no pasa nada. Coste L, depende de que Alvaro tenga una clave de firma.
- Fallback: en BIOS legacy o sin SB todo funciona como hoy.

**L3. Actualizaciones**
- Repositorio firmado (`aurora-update`): índice con Ed25519 y hashes SHA-256, actualización atómica de `/boot` (A/B kernel+initrd con vuelta atrás si no hay arranque correcto en N intentos), canal HTTPS con certificados raíz (`ca-certificates` ya existe en el userland). Depende de ext2 E8 y red estable. Coste L.

**L4. Control de flujo (CET / IBT / PKU) y mitigaciones de CPU**
- Opcionales y solo con detección: CET Shadow Stack (CPUID.7.0:ECX[7]) y IBT (CPUID.7.0:EDX[20]) en Tiger Lake/Alder Lake+ (el i7-12700KF las tiene, la Portégé no); PKU (CPUID.7.0:ECX[3]). Mitigaciones de ejecución especulativa: Retpoline/IBRS/IBPB/STIBP/SSBD vía `IA32_SPEC_CTRL` (CPUID.7.0:EDX[26..27]) y `MD_CLEAR`, KPTI solo en CPUs afectadas por Meltdown (se detecta con `IA32_ARCH_CAPABILITIES.RDCL_NO`; Haswell **sí** está afectada, así que KPTI se activaría ahí). KPTI cuesta rendimiento; con `sec.kpti=auto|0|1`. Coste L; hacerlo después de la estabilidad del SMP.
- Sin estas características, no hay nada que desactivar: se registra `[SEC] CET no disponible`.

## Orden recomendado

1. S1 (aleatoriedad) → S5 → S4 → S6 (un hilo, muy poco riesgo).
2. S2 (SMEP/UMIP, luego SMAP) y S3 (W^X del kernel), con interruptores y tests `-cpu Haswell`/`-cpu max`.
3. M1 (ASLR) y M3 (stack protector del kernel).
4. M4 (firewall) y M5 fase 1 (`no_new_privs`).
5. M6 (fuzzing y auditoría de ioctl) en paralelo, como red de seguridad de todo lo anterior.
6. L2 fase 1-2 (firmas), M2 (KASLR), L1 (IOMMU), M5 fases 2-4, L3, L4.

## Matriz de requisitos de CPU

| Defensa | Característica (CPUID) | Haswell (Portégé) | Alder Lake (PC) | Sin ella |
|---|---|---|---|---|
| NX | EFER.NXE (base x86-64) | sí | sí | n/a |
| SMEP | 7.0 EBX[7] | sí | sí | se registra y se sigue |
| SMAP | 7.0 EBX[20] | no | sí | `access_ok` + fixups |
| UMIP | 7.0 ECX[2] | no | sí | se ignora |
| RDRAND/RDSEED | 1 ECX[30] / 7.0 EBX[18] | RDRAND sí, RDSEED no | sí | pool por jitter + semilla en disco |
| PKU | 7.0 ECX[3] | no | sí | no se usa |
| CET SS/IBT | 7.0 ECX[7] / EDX[20] | no | sí (SS/IBT) | no se usa |
| KPTI | `RDCL_NO` en ARCH_CAPABILITIES | afectada → se activa | no afectada | n/a |
| VT-d | DMAR en ACPI | depende de la placa | sí | sin IOMMU, aviso |

(Los valores de Haswell son los publicados por Intel; el log `[SEC]` del primer arranque los confirmará en cada equipo, sin pedir pruebas a mano.)

## Cómo se verifica sin tocar el PC real

- Cada defensa añade tests `REGISTER_TEST` al kernel y se corre la batería actual (216/219 + lkpi 147/147) en QEMU con `-cpu Haswell` y `-cpu max`: SMEP/SMAP/UMIP/RDRAND cambian de presentes a ausentes.
- Una línea `[SEC] <defensa>: on|off(motivo)` por defensa, y `/proc/aurora/security` (o `/sys/kernel/security/aurora`) con el resumen. Un único comando `aurora-secinfo` lo imprime; si Alvaro arranca en el PC real o en la Portégé, `aurora.log` ya lo trae sin pasos extra.
- Interruptores `sec.*` en `aurora.conf` para la vuelta atrás.

## Qué se puede aplicar de inmediato

Sin riesgo y sin afectar a equipos antiguos: S1, S4, S5, S6 y el esqueleto de log `[SEC]`/`aurora-secinfo`. SMEP/UMIP (S2 sin SMAP) son de un par de líneas en `cpu.c` y el trampolín SMP, pero conviene probarlos en QEMU antes de fusionarlos. Si Alvaro lo aprueba, se puede empezar por S1 + S4 + S5 en una rama.
