# Plan: toolchain glibc propio de AuroraOS

Fecha: 2026-12-03. Complementa a [Plan_GCC_Autocompilacion.md](Plan_GCC_Autocompilacion.md) (que trata de compilar *dentro* de AuroraOS) y se centra en **qué compilador, qué binutils y qué glibc construyen AuroraOS**, ahora que musl y BusyBox ya no existen en el repositorio.

## 1. Punto de partida (hecho el 2026-12-03)

- Se eliminaron musl (`third_party/musl-1.2.5`, `toolchain/x86_64-linux-musl-cross`, `ld-musl` y las cabeceras de musl de `build/tcc_stage`), BusyBox (`third_party/busybox-1.36.1`, `build_busybox.sh`), las fuentes de ncurses para musl (`third_party/ncurses-6.6`) y los binarios `user/musl/*` que estaban versionados (algunos ni siquiera tenían fuente).
- `user/musl/` pasó a **`user/glibc/`**: todas las apps nativas (init, aurora-boot, Terminal, Archivos, Calculadora, Notas, Imágenes, Configuración, Monitor, Aplicaciones, bloqueo, instalador, `aurora-run`, tests de kernel…) se enlazan **estáticas contra glibc 2.39**. Los binarios ya no se versionan: se compilan en cada `make` (y se pueden compilar dentro de AuroraOS con su gcc).
- **Puente**: `scripts/glibc-cc.sh` elige el compilador. Sin toolchain propio usa el `gcc` del host con `--sysroot=build/aurora-sysroot`, un sysroot con las cabeceras y `libc.a` de la glibc 2.39 de Ubuntu noble (los mismos `.deb` que `fetch-devtools.sh` ya bajaba para la ISO). Así el resultado no depende de la glibc del host (Kali incluida), solo del `gcc` del host.
- Ya existe el esqueleto del cross propio: `scripts/build-aurora-toolchain.sh` (binutils 2.42 + GCC 13.3.0, triplete `x86_64-pc-aurora-gnu`, parches en `scripts/aurora-toolchain-patch.sh`, `scripts/aurora-config-sub.sh`). `glibc-cc.sh` lo prefiere en cuanto existe `build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc`.

Qué sigue dependiendo de Ubuntu: la **libc de ejecución** (`libs/glibc`, 2.39 de Ubuntu), el sysroot de desarrollo (los `.deb` de libc6-dev, linux-libc-dev, libgcc, libstdc++) y los binarios de `precompiled/`. Eso es lo que este plan quiere sustituir.

## 2. Objetivo

Que `make iso` pueda construirse con **un compilador, unos binutils y una glibc compilados por el propio proyecto**, sin `.deb` de Ubuntu para la parte de desarrollo, con un triplete `x86_64-pc-aurora-gnu` (ABI en ejecución = glibc 2.39, defines `__aurora__` y `__linux__`), y que el mismo toolchain exista dentro de AuroraOS para autocompilarse.

No objetivos: otra libc, clang/LLVM como compilador de sistema, soporte de otras arquitecturas, multilib de 32 bits.

## 3. Fases

| Fase | Contenido | Criterio de cierre |
|---|---|---|
| **T0** (hecha) | Quitar musl/BusyBox, userland en `user/glibc`, puente `glibc-cc.sh` + sysroot Ubuntu | `make iso` y la batería QEMU pasan con el userland enlazado a glibc |
| **T1** (hecha 2026-12-03) | Cross propio desde el host: ejecutar `scripts/build-aurora-toolchain.sh` (binutils 2.42 + GCC 13.3) como destino `make toolchain`, fijar sumas SHA-256 de los tarballs, probar en un contenedor limpio (Ubuntu 24.04 y Kali) | `GLIBC_CC` = cross propio compila `user/glibc` y los `.kur` con el mismo resultado funcional que el puente |
| **T2** (hecha 2026-12-03, opcional) | Construir **glibc 2.39 desde fuentes** con el cross (stage 1 sin libc → cabeceras → `crt*.o` → `libgcc` → glibc completa → GCC final), con la misma disposición multiarch de Ubuntu (`/lib/x86_64-linux-gnu`, `/lib64/ld-linux-x86-64.so.2`, `/etc/ld.so.cache`) para que los binarios de `precompiled/` sigan valiendo. Parches mínimos y documentados (nombre del sistema `Aurora` en `uname`, `config.guess`). Mantener las mismas versiones de símbolos que Ubuntu | La ISO usa nuestra `libc.so.6`/`ld.so` en lugar de `libs/glibc`; bash, Python, Perl, Git, apt, GTK/Qt, Mesa, weston y Wine arrancan igual; suite `tests/compat` en verde |
| **T3** | Sysroot propio: cabeceras de Linux (`make headers_install` de la versión fijada en `kernel/linuxkpi/linux-version.mk`), glibc, libgcc, libstdc++ salen del build de T2. `mk-aurora-sysroot.sh` deja de leer `.deb` | `scripts/fetch-devtools.sh` solo baja herramientas (make, nasm, mtools…), no libc6-dev ni gcc |
| **T4** | **Autoalojado**: el mismo toolchain compilado *para* AuroraOS (Canadian cross: build=host, host=Aurora, target=Aurora) y bootstrap de 3 etapas dentro de AuroraOS (ver G5–G9 del plan GCC). Reemplaza al gcc de Ubuntu que lleva hoy la ISO con `WITH_DEVTOOLS=1` | Dentro de AuroraOS: `gcc` propio recompila binutils, GCC y `user/glibc`; comparación de etapas 2 y 3 idéntica |
| **T5** | Extras: tcc recompilado contra glibc (hoy es un binario estático antiguo en `build/tcc_stage`), `libstdc++` con las opciones de Aurora, depuración (`gdb` y `ptrace` mínimo), SDK para terceros (`aurora-sdk.tar`: sysroot + cross + documentación) | Una app de ejemplo fuera del repo se compila con el SDK y corre en Aurora |

## 4. Riesgos y bloqueos conocidos

- **ABI**: la libc de Ubuntu lleva parches propios; una glibc 2.39 «de vainilla» puede diferir en detalles (rutas del cache de `ld.so`, `libidn`/NSS, gconv). Se valida con los binarios de `precompiled/` y `tests/compat`, no solo con compilar.
- **Tiempo de build**: binutils + GCC ≈ 30-60 min en 4 núcleos; glibc ≈ 10-15 min; el bootstrap dentro de AuroraOS sin KVM (TCG) es de horas. Hace falta caché de resultados y `make toolchain` incremental.
- **Kernel**: los puntos que ya frenaron la autocompilación (ruta máxima de 128 caracteres en el VFS, `rename` sin sobrescribir, `uname` = `Aurora` que desconcierta a `config.guess`, `/tmp` limitado, FAT32 sin enlaces simbólicos) están en [Plan_GCC_Autocompilacion.md](Plan_GCC_Autocompilacion.md); varios ya se arreglaron, pero conviene repetir la auditoría con KVM.
- **gcc nuevo del host (Kali)**: gcc ≥ 14 convierte en error avisos que en gcc 13 no lo son. `user/glibc/Makefile` los deja como aviso (`-Wno-error=...`); el cross propio fija gcc 13.3 y evita el problema por completo.
- **Peso en git**: no versionar binarios compilados; solo fuentes, parches y sumas de verificación.

## 5. Decisiones (Alvaro, 2026-12-03)

Criterio general: **todo lo que se pueda se hace con el toolchain de Aurora**, y las apps de terceros que se descarguen más adelante deben poder compilarse con él. Pero **Aurora sigue siendo compatible con los binarios Linux sin recompilar** (Ubuntu/Debian x86-64, glibc 2.39).

1. **Libc de ejecución**: se sustituirá por la construida con el toolchain de Aurora (T2), con el mismo ABI que la glibc 2.39 de Ubuntu (mismas versiones de símbolos, `/lib64/ld-linux-x86-64.so.2`, `/lib/x86_64-linux-gnu`, `/etc/ld.so.cache`, NSS y gconv). Condición de cierre: los binarios de `precompiled/` y de apt de Ubuntu siguen arrancando sin recompilar. Hasta entonces conviven y `libs/glibc` es la de ejecución.
2. **Triplete**: `x86_64-pc-aurora-gnu` para el toolchain propio, pero `config.guess`/`config.sub` y `uname` deben dejar que las apps de terceros se configuren y compilen como `x86_64-pc-linux-gnu` (ya decidido el 2026-11-01: «dos niveles»). Los binarios que produce llevan ABI Linux estándar, así que corren también en Linux y los de Linux corren en Aurora.
3. **GCC**: 13.3 hasta cerrar T4; después se puede subir de versión mientras no cambie el ABI de libstdc++ que usan los binarios de Ubuntu 24.04.

Requisito transversal: el SDK (T5) debe permitir compilar apps de terceros con un `./configure && make` normal, y nada de lo que produzca el toolchain debe depender de símbolos o rutas propias de Aurora.

## 6. Cómo probar el puente hoy

```bash
scripts/glibc-cc.sh --info          # qué compilador se usará y por qué
make -C user/glibc                  # compila las apps nativas
GLIBC_CC=gcc make -C user/glibc     # forzar el gcc del host con su propia glibc
scripts/build-aurora-toolchain.sh   # (T1) cross propio, tarda: usa los núcleos del host
```

## 7. Estado de implementación (2026-12-03)

- `make toolchain` compila el cross (binutils 2.42 + GCC 13.3, `x86_64-pc-aurora-gnu`); `glibc-cc.sh` lo usa solo y `user/glibc` compila con él (verificado).
- `make toolchain-glibc` construye glibc 2.39 desde fuentes con ese cross (`scripts/build-aurora-glibc.sh`) con la disposición de Ubuntu y **comprueba el ABI**: 0 símbolos versionados menos que `libs/glibc`.
- Con `OWN_LIBC=1 make iso` la ISO lleva esa libc en lugar de la de Ubuntu (`scripts/overlay-aurora-glibc.sh`). Probado: bash, Python (ssl/sqlite3), Git y Perl de Ubuntu corren con nuestro `ld.so` en el host, y la batería `lkpi_test` en QEMU pasa 147/147 con la ISO `OWN_LIBC=1`.
- **Por decisión de Alvaro, `OWN_LIBC=1` es ahora la opción por omisión** (`OWN_LIBC=0` vuelve a la libc de Ubuntu de `libs/glibc`). Validado en QEMU: arranque, `aurora-wayland`, escritorio con Terminal (bash), Dock y barra; Python, Perl, Git y dpkg. El idioma `C.UTF-8` exigía `complocaledir=/usr/lib/locale` (corregido). Sin probar aún con la libc propia: GTK/Qt, apt con red y Wine.
- Pendiente: T3 (sysroot propio sin `.deb`), T4 (autoalojado), T5 (SDK).
