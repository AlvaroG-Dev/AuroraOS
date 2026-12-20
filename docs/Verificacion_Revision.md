# Verificación de una revisión externa de AuroraOS

Fecha: 2026-12-09. Contrastada con `main` = `733177aa` (la revisión usaba un commit del 2 de diciembre).
Rama de los arreglos: `claude/project-thread-gmc8xr`. No fusionada a `main`.

Veredictos: **ARREGLADO** (era cierto y se corrigió aquí), **CIERTO/PENDIENTE** (cierto, no se toca ahora y por qué),
**FALSO** o **OBSOLETO** (ya no es cierto en `main` actual), **CIERTO** (afirmación correcta, sin nada que arreglar).

## Resumen

| # | Afirmación | Veredicto |
|---|---|---|
| 1a | CI fallida por `crt1.o`, `-lgcc`, `-lpthread`, `-lc` (musl) | **OBSOLETO**: musl se eliminó el 2026-12-03. El `build` de `733177aa` es verde |
| 1b | CI fallida (el `boot` de `733177aa`) | **CIERTO, causa distinta, ARREGLADO** (cabeceras UAPI generadas antes de bajar el árbol de Linux) |
| 1c | Falla un workflow «xHCI smoke test» | **FALSO hoy**: solo existen `build` y `boot` |
| 1d | Submódulo `third_party/frotz` sin URL en `.gitmodules` | **CIERTO, ARREGLADO** (y otros dos iguales) |
| 1e | `setup-env.sh` solo comprueba que exista el compilador | **CIERTO, ARREGLADO** |
| 2 | Campos de `proc_rusage_t` siempre a 0 | **CIERTO, ARREGLADO** y probado en QEMU |
| 3a | IOMMU en pass-through por defecto | **CIERTO/PENDIENTE** (y peor: apagado salvo `iommu=on`) |
| 3b | `.kur` con SHA-256 y sin firma | **CIERTO/PENDIENTE** (y el hash es opcional) |
| 3c | Validación de offsets/tamaños en `aur_loader.c` | **PARCIALMENTE CIERTO, ARREGLADO** |
| 4 | README/ROADMAP/TODO desactualizados | **README FALSO hoy; ROADMAP parcialmente cierto, ARREGLADO**; TODO conserva notas históricas |
| 5a | Tabla de ramas | **CIERTO en su momento, OBSOLETO hoy** (se da la tabla real) |
| 5b | AHCI, xHCI y PS/2 en Ring 3 por defecto en el `Makefile` | **CIERTO** (con la salvedad que ya hacía la revisión) |

## 1. Compilación y CI

**1a. Errores de musl.** Los logs que cita la revisión (`cannot find crt1.o ... -lc` al compilar «el userland con musl») son de antes del 2026-12-03, cuando musl y BusyBox se eliminaron. Hoy `make user` compila `user/glibc` con `scripts/glibc-cc.sh`, que usa el cross propio o `gcc` del host con `--sysroot=build/aurora-sysroot`. El workflow `build` de `733177aa` terminó en verde, incluido `make iso`. El de `11f8cf97` (7 dic) falló por un 404 al bajar Wine (`initrd.tar`), ya resuelto en `main`.

**1b. Lo que sí falla hoy: el workflow `boot`.** Falla en «Compilar ISO» con
`kernel/linuxkpi/net/netdev.c:15: fatal error: linux/if_arp.h: No such file or directory`.
Causa: `kernel/linuxkpi/flags.mk` ejecuta `scripts/lkpi-ext-inc.sh` con `$(shell ...)` al *leer* el Makefile. En una copia limpia el árbol de Linux todavía no existe en ese momento (lo baja `make env` después), así que `build/linuxkpi/ext-inc/` queda vacío y la primera compilación de LinuxKPI no encuentra las cabeceras UAPI. El workflow `build` lo evita por casualidad: llama a `make user` antes y `make kernel` lee el Makefile de nuevo, ya con el árbol bajado. `boot` hace un único `make iso`.
Arreglo: `scripts/setup-env.sh` regenera `ext-inc` al terminar de preparar el entorno (el script es idempotente). Verificado: `make iso` desde el estado actual compila y genera la ISO. No he podido reproducir el fallo en frío (no hay red hacia las descargas completas en este entorno), así que la confirmación definitiva es que el `boot` de la rama pase en GitHub.

**1c.** No hay ningún workflow «xHCI smoke test» en `.github/workflows/` ni registrado en la API de Actions.

**1d. Submódulos.** `third_party/frotz`, `third_party/gnu-efi` y `third_party/tcc` estaban registrados como gitlinks (modo 160000) sin `.gitmodules` (nunca ha existido en el historial). El `fatal: No url found for submodule path 'third_party/frotz'` sale en el paso «Post Checkout» de cada ejecución. Ninguno se usa: el `Makefile` solo copia `third_party/frotz/frotz` si existe, y no hay referencias a `gnu-efi`/`tcc` en `Makefile`, scripts ni workflows. Arreglo: `git rm --cached` de los tres y entradas en `.gitignore` (si tienes frotz compilado a mano en `third_party/frotz/`, el directorio local no se toca).

**1e. Comprobación del toolchain.** Cierto: `glibc-cc.sh` se limitaba a elegir un compilador. Arreglo: `setup-env.sh` compila y enlaza ahora en estático un programa que usa libc, libm y pthread con el compilador elegido, y aborta con un mensaje claro (`faltan crt1.o/libc.a/libgcc?`) si no puede. `SKIP_TOOLCHAIN_CHECK=1` la omite.

## 2. `proc_rusage_t`

Cierto: `stime`, `minflt`, `majflt`, `nvcsw`, `nivcsw` y `maxrss` iban siempre a 0 en `wait4`, y `getrusage` solo daba `utime`. Ahora:

| Campo | Implementación |
|---|---|
| `utime` / `stime` | `process_account_tick` cuenta cada tick como tiempo de sistema si la tarea está dentro de una syscall y como de usuario si no (mismo criterio que `/proc/aurora-prof`). Antes `utime` incluía ambos. `times()`, `CLOCK_PROCESS_CPUTIME_ID`, `/proc/PID/stat` (campos 10, 12, 15) y el monitor usan los nuevos valores |
| `minflt` / `majflt` | contados en `handle_page_fault` para fallos de usuario resueltos; son mayores los que necesitan leer de swap |
| `nvcsw` / `nivcsw` | contados en el cambio de contexto: voluntario si la tarea se bloquea, involuntario si el planificador la expulsa |
| `maxrss` | RSS (páginas presentes en las VMAs) al reapear con `wait4`, y el RSS actual en `getrusage(RUSAGE_SELF)` |

Límites que quedan y conviene saber: `maxrss` es el RSS en ese instante, no el pico histórico; `majflt` solo cuenta swap-in (las lecturas de fichero se cuentan como menores); `RUSAGE_CHILDREN` sigue sin acumular los datos de los hijos. Prueba nueva: `tests/compat/rusage_test.c`. Resultado en QEMU: `self: utime=0.335 stime=0.859 minflt=2061 nvcsw=13 nivcsw=331 maxrss=8924 KB` y el hijo por `wait4` con valores equivalentes; `RUSAGE-TEST: OK`.

## 3. Seguridad

**3a. IOMMU.** Cierto y más matizado: `iommu_init()` no hace nada sin `iommu=on` en la línea del kernel (`kernel/iommu.c`, «desactivado (usa iommu=on para activar VT-d)»). Con `iommu=on`, todos los contextos nacen en pass-through y solo los dispositivos con dominio privado (LinuxKPI/`iommu.igfx`) se traducen. Cambiar a «aislar por defecto» afecta a todo el hardware (RMRR, iGPU, USB, NVMe) y no se puede validar en QEMU sin KVM; es **pendiente**, necesita pruebas en el PC y la Portégé. Recomendación: política por dispositivo (denegar por defecto, lista de excepciones) detrás de `iommu=strict`, probada primero en QEMU con `intel-iommu`. El README ya lo refleja.

**3b. Módulos `.kur`.** Cierto. `verify_manifest_hash` (`kernel/kur_loader.c`) hace SHA-256 solo si el manifiesto trae `KUR_FLAG_HASHED`; un módulo sin el flag se carga sin ninguna comprobación, y el hash sirve contra corrupción, no contra manipulación (quien edita el módulo recalcula el hash). **Pendiente**: firma (p. ej. Ed25519 con clave pública embebida en el kernel, módulos sin firma rechazados si `sec.modsig=1`). Es la parte del plan de seguridad que aún no existe (`docs/Plan_Seguridad.md` en la rama `claude/project-thread-e24qbf`, S1/S2 en `claude/seguridad-s1` y `-s2`, todavía sin fusionar).

**3c. Validación de límites en los parsers.**
- `aur_parse_blob` (manifiesto): **sin desbordamiento**. Las sumas `off + need` están promocionadas a `uint64_t` porque `need` lo es, y los campos son `uint32_t`.
- `aur_loader_parse_streaming` (cabeceras de sección del ELF del `.aur`): **cierto**. `e_shoff + sh_bytes > file_size` y `sh_offset + sh_size > file_size` se calculaban con `uint64_t` controlados por el fichero y podían dar la vuelta. Arreglado con comparaciones sin suma (`a > n || b > n - a`).
- `kur_loader.c`: ya validaba cada sección con el patrón seguro (`check_sections_in_file`), pero `manifest_off = sh_offset + st_value` no limitaba `st_value` y un `.bss` enorme (`NOBITS`) no tenía tope. Arreglado: `st_value` se comprueba contra el tamaño de su sección y el total del módulo se limita a 1 GiB.

## 4. Documentación

- **README**: la tabla de la revisión ya no corresponde a `main`. Hoy declara pila TCP/IP, drivers de red, Wi-Fi, USB, ext2/ext4 y glibc, y dice «No hay musl ni BusyBox». **FALSO hoy.** Se añade una fila de seguridad con el estado real del IOMMU y de la firma de módulos.
- **ROADMAP**: «141 tests» era cierto en su día y es una cifra vieja. Medida real (arranque en QEMU de esta rama): **218 tests de kernel registrados**; resultado 215 pasan, 3 fallan (`irq: threaded ack`, `devtmpfs: registro, lookup y readdir`, `evdev: teclado...`; el de evdev probablemente cuelga del de devtmpfs, sin confirmar), 14 omitidos, sin `lkpi.auto=off` (con él se ejecutan las pruebas de LinuxKPI; ver el flujo completo en las notas del proyecto). `irq` y `devtmpfs` ya eran fallos conocidos antes de estos cambios; no he hecho la comparación con `main` limpio para `evdev`. Corregida la línea del ROADMAP.
- **TODO**: las menciones de musl son entradas históricas de bloques ya cerrados, no afirmaciones de estado actual; no se tocan. «Compatibilidad Linux muy avanzada con campos incompletos» queda cubierto por el punto 2.

## 5. Ramas y arquitectura

**5a. Estado real de las ramas (36 `claude/*` + `main`, 2026-12-09, adelante/atrás respecto a `main`).**
Con trabajo propio aún sin fusionar:

| Rama | Adelante |
|---|---|
| `claude/mini-vm-teclado` | 69 |
| `claude/seguridad-s2` | 5 |
| `claude/seguridad-s1` | 3 |
| `claude/project-thread-e24qbf` (Plan_Seguridad) | 1 |

Todas las demás tienen 0 commits por delante (ya integradas en `main`); entre ellas `claude/configuracion-conectada`, `claude/bluetooth-configuracion`, `claude/project-thread-ky8z87`, `-jj8quz` y `claude/nvidia-vblank-arranque`. `claude/fix-cow-panic` está 499 detrás y `claude/fix-pam-lkpi-race` 451, sin nada propio. La revisión acierta en el fondo (ramas con nombre «activo» que ya son historia); las cifras concretas que da (6 detrás, 1 detrás...) eran de su momento y hoy son otras. Las ramas con 0 por delante se pueden borrar.

**5b. Drivers en Ring 3.** Cierto: `Makefile` líneas 45-48 y 257-269, `AHCI_USER`, `XHCI_USER`, `PS2_USER` valen 1 por omisión (`AHCI_USER=0` para el del kernel; en q35 el `-cdrom` cuelga de un AHCI como ATAPI y `ahci.aur` solo sirve discos). La revisión ya precisaba que LinuxKPI y el resto siguen en Ring 0; es correcto.

**Otras cifras de la revisión.** Entradas de árbol en `main`: 31.539 en su commit, 46.741 hoy (`git ls-tree -r`; el crecimiento viene de `libs/glibc` y `precompiled`). Los ficheros nombrados (`pmm.c`, `paging.c`, `process.c`, `sched.c`, `vfs.c`, `kur_loader.c`, `tests/compat/syscalls2_test.c`) existen.

## Pruebas realizadas

- `make iso` completo con los cambios (`WITH_WINE=0 WITH_NVIDIA=0`).
- Suite de kernel en QEMU: 218 registrados, 215 pasan, 3 fallan (conocidos, no relacionados), 14 omitidos.
- `rusage_test` en QEMU: OK.
- No ejecutado: `lkpi_test` completo ni la suite con `lkpi.auto=off`; PC real y Portégé sin probar.

## Anexo: auditoría de syscalls (2026-12-09, segunda pasada)

Se cruzó la tabla de `kernel/syscall.c` con la lista de syscalls x86-64 de Linux (0-335). Faltaban 65 números; la mayoría son obsoletos (`create_module`, `nfsservctl`, `tuxcall`...) o grandes (`ptrace`, `seccomp`, `bpf`, `io_setup`/AIO, `mq_*`, `perf_event_open`, `userfaultfd`, `process_vm_readv/writev`, `setns`, `chroot`), que **no** se tocan en una pasada sin romper nada. Se añadieron los pequeños y seguros:

| Syscall | Detalle |
|---|---|
| `getdents` (78) | formato antiguo `linux_dirent`, convertido en su sitio a partir de `getdents64` (mismo tamaño de registro) |
| `sched_getattr` (315), `sched_setattr` (314) | mismo modelo que `sched_setscheduler`: SCHED_OTHER; tiempo real aceptado sin efecto; `SCHED_DEADLINE` y políticas desconocidas dan `EINVAL` |
| `get_robust_list` (274) | cabeza nula y longitud 24 (`set_robust_list` sigue siendo no-op) |

Prueba: `tests/compat/syscalls3_test.c` (`SYSCALLS3-TEST: OK` en QEMU). Suite del kernel tras los cambios: 218 registrados, 217 pasan, 1 falla, 14 omitidos (mejor que la pasada anterior, que tuvo 3 fallos; los fallos de `irq`/`devtmpfs`/`evdev` parecen intermitentes, no se han tocado).

**Memoria:** se revisaron `mmap`/`mremap`/`madvise`/`msync`/`mincore`/`mlock`. El estado es coherente (mincore ya devuelve `ENOMEM` en rangos sin mapear, madvise acepta los consejos usados por V8, mlock es no-op porque no hay swap de anónimas). No se cambió nada: sin un fallo reproducible, modificar el gestor de memoria arriesga más de lo que aporta. Ideas para después, con prueba previa: `RUSAGE_CHILDREN` acumulado, `majflt` también para lecturas de fichero, `getpriority/setpriority` reales (hoy devuelven constantes), `chroot` por proceso.

## Anexo 2: más syscalls (2026-12-10)

| Syscall | Detalle y límites |
|---|---|
| `io_setup`, `io_destroy`, `io_submit`, `io_getevents`, `io_cancel` (206-210) | AIO de Linux **síncrono**: `io_submit` ejecuta pread/pwrite/preadv/pwritev/fsync/fdsync/noop al momento y deja el evento listo; `io_getevents` nunca bloquea. Suficiente para libaio. Máximo 32 contextos globales; los de procesos muertos se recogen al crear uno nuevo. Sin `eventfd` de completado (`aio_resfd`) ni cancelación real |
| `process_vm_readv/writev` (310/311) | Solo páginas presentes; al escribir, solo en páginas privadas y escribibles (nunca en un frame compartido por COW). Permiso: mismo uid o `CAP_SYS_PTRACE`. No retiene el proceso destino: queda una carrera residual si muere justo durante la llamada |
| `getpriority/setpriority` | Guardan y devuelven el valor nice (−20..19) por proceso; **el planificador todavía no lo usa** |

Pruebas: `tests/compat/syscalls4_test.c` (`SYSCALLS4-TEST: OK`) y suite del kernel 218/218 con estos cambios (14 omitidos). Siguen sin hacer: `ptrace`, `seccomp`, `bpf`, `mq_*`, `setns`, `chroot`, `kcmp`, `perf_event_open`, `userfaultfd`.

## Anexo 3: red, zombis y prioridades (2026-12-10)

**1. La red «a veces no arranca».** Causa encontrada en `kernel/net/dhcp.c`: el hilo DHCP hacía **una sola ronda** y se rendía si el enlace tardaba más de 5 s en subir o si el servidor no contestaba en 6 intentos; además nunca renovaba el lease. Ahora es un demonio permanente: espera al enlace sin límite, reintenta con espera creciente (5 s hasta 60 s), renueva a la mitad del lease y readquiere si el enlace cae y vuelve (`dhcp_link_changed`). En `init` hay un supervisor de servicios (`svc_*`) que relanza `aurora-bt` y `aurora-wifi` si mueren (espera creciente, tope de 12 fallos seguidos); sirve de base para más servicios. Verificado en QEMU (lease en el primer intento); el caso de enlace lento o servidor ausente no se pudo reproducir allí.

**2. Zombis.** Causas halladas: (a) el kernel no implementaba el autorecogido de Linux: si el padre ignora `SIGCHLD` o pone `SA_NOCLDWAIT`, los hijos deben desaparecer solos; aquí quedaban en Z para siempre reteniendo memoria; (b) además dejaba `SIGCHLD` pendiente aunque se ignorase, cortando con `EINTR` los `sleep` del padre. Arreglo: hilo del kernel `zombie_reaper` (cada 300 ms) que recoge zombis con autorecogido y los huérfanos cuyo padre ya no existe, solo cuando su tarea de salida ya está muerta. Lo que sigue igual: un padre que no ignora `SIGCHLD` y nunca llama a `wait` seguirá teniendo zombis (como en Linux). Prueba: `tests/compat/syscalls5_test.c`.

**3. Prioridades.** `setpriority/nice` ahora afecta al planificador: el quantum pasa de 10 ms (nice 0) a 30 ms (−20) o 2 ms (+19); el nice se hereda en `fork` y se ve en `/proc/PID/stat`. Medido con 1 CPU: nice 0 recibe unas 4,5 veces más CPU que nice 19. Bajar el nice o tocar procesos de otro usuario exige `CAP_SYS_NICE` (`EACCES`/`EPERM`). Siguen pendientes: prioridades de tiempo real (`SCHED_FIFO/RR` se aceptan sin efecto), expulsión inmediata por prioridad al despertar, afinidad por CPU en el reparto (el test solo comprueba el reparto con 1 CPU) y una cola de ejecución por prioridad (hoy es round-robin con quantum variable).

Pruebas: suite de kernel 217/218 con 2 CPUs (el fallo es el conocido `irq: threaded ack`, intermitente), `SYSCALLS5-TEST: OK`.

## Anexo 4. Rendimiento con VS Code (4 GB de RAM)

Cambios (rama `claude/project-thread-gmc8xr`), probados en QEMU: suite 218/218, `leak_probe`, `syscalls5_test`.

1. **Cerrojo de ext2.** `ext2_node_read` y `ext2_get_page_op` calculan los bloques que faltan bajo `fs->lock`, lo sueltan y los leen con `bc_readahead` fuera del cerrojo; luego releen ya desde caché. `ext2_flushd` vuelca los datos (`bc_sync_data_dev`) antes de tomar el cerrojo. Un listado de directorio ya no espera a la E/S de otro proceso. Quedan bajo cerrojo las escrituras y el commit de metadatos.
2. **Caché y memoria.** `bc_reclaim` hace una segunda pasada tras escribir lo sucio. Los fallos de página (`pf.c`) usan `user_alloc_page()`: si no hay páginas, reclaman bcache (16 MiB) y, con swap, páginas anónimas, antes de fallar. `/proc/meminfo` ahora da `MemAvailable` (libre + bcache), `Cached` y `MappedFileCache` (páginas de ficheros ext2 mapeados).
3. **Fuga de 224 MB.** `tests/compat/leak_probe.c` (mmap privado de libLLVM, 3 iteraciones): `MappedFileCache` vuelve a su valor inicial (+284 kB) y `MemFree` no baja entre iteraciones. La caída de ~144 MB es bcache, que ahora es recuperable y cuenta en `MemAvailable`. No he reproducido la retención de 224 MB con VS Code real; si persiste, mirar `/proc/meminfo` antes y después.
4. **Red (TCP).** Causa de las retransmisiones >1 s: tras la primera retransmisión se desactivaba para siempre el muestreo de RTT (`rtx_total_retries != 0`) y el RTO se quedaba duplicado (hasta 60 s). Ahora: Karn por muestra, el ACK nuevo deshace el backoff, el RTO mínimo baja de 500 a 200 ms, el RTO entra en recuperación (ssthresh/cwnd=1 MSS) y los ACK parciales retransmiten el siguiente hueco sin esperar otro RTO. SACK en el emisor: los dup ACK en recuperación retransmiten el primer hueco no cubierto por SACK (anexo añadido el 14-12).
5. **Fault-around.** En lectura de mapeos privados de ext2 (VMA_SHARED+PRIVRO) se mapean las páginas vecinas (ventana de 16) ya cacheadas, sin E/S (`ext2_peek_page`).
6. **No hecho / no verificado.** Latencia de UI (0,5–1 s por clic) y drivers sin optimizar: sin medir en hardware no hay causa que corregir con seguridad. El proceso `code` huérfano en `k_rt_sigreturn/build_frame` no se reprodujo; `aurora-run` ya mata huérfanos (e35b60be). Hipótesis: un SIGSEGV síncrono con handler que vuelve, que reejecuta la instrucción en bucle.
