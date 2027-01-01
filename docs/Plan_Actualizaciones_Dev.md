# Plan: línea de actualizaciones solo para desarrollo (`aurora-update`)

Estado: **propuesta** (2026-12-15), sin código. Objetivo de Alvaro: una vez
instalado AuroraOS en el portátil (Portégé R30-A), poder actualizarlo de forma
automática y sencilla (kernel, initrd, apps) sin reinstalar desde USB, y sin
arriesgarse a dejarlo sin arrancar.

## 1. Cómo está hoy (verificado en el repo)

| Pieza | Instalado por `scripts/aurora-install` |
|---|---|
| ESP FAT32 `AURORAESP` (512 MiB) | `EFI/BOOT/BOOTX64.EFI`, `aurora/kernel.elf`, `aurora/initrd.tar` (= `boot-initrd.tar`, ~47 MB), `aurora/aurora.conf` con `kernel=\aurora\kernel.elf` y `cmdline=… root=UUID=… rootwait=45` |
| Raíz ext2 `AURORAROOT` (rw) | **Copia completa y escribible** del sistema live (`tar` del sysroot). No es una imagen: aquí viven también los paquetes que instala `aurora-pkg`/apt |
| Datos ext2 `AURORADATA` (`/data`) | usuarios, homes, `aurora.log` |
| `/etc` | tmpfs con semillas del initrd (las cuentas están en `/data/etc`) |

Hechos que condicionan el diseño:
* El cargador UEFI (`bootloader/efi/efi_main.c`) lee **un solo** `kernel=`/`initrd=`/`cmdline=`
  de `aurora.conf`. No hay menú, ni `default=`, ni reintento: si el kernel o el
  initrd no cargan, no arranca (`timeout`/`default` están "reservados").
* Antes del `pivot_root` el kernel necesita lo que va en `boot-initrd.tar`
  (drivers `.aur/.kur`, firmware, `/etc` semilla, `/system`): **kernel + initrd
  deben actualizarse juntos** y por eso son una unidad.
* La raíz instalada se monta rw (`aurora-boot`), el kernel monta ext2 sucio como ro
  y existe `aurora-fsck`.
* `make iso` (ROOT_ON_MEDIA=1) produce `build/boot-initrd.tar`, `build/root.img`
  (sysroot completo, ~1,7 GB), kernel y `BOOTX64.EFI`; CI (`.github/workflows/build.yml`)
  ya ejecuta `make iso` con clang-18 en GitHub Actions y sube la ISO como artefacto
  (14 días, no es una release).
* Red en el portátil: e1000e (cable) funciona; Wi-Fi AC 3160 con iwlwifi.
  HTTPS ya se usa (`curl https://…`, bundle de CA copiado al sysroot por el Makefile).
  Existen `curl`, `openssl`, `sha256sum`, `tar`, `xz`, `git`, `wget`. **No hay `zstd`** en
  `precompiled` → usar xz.
* `aurora-pkg` (APT de Ubuntu 24.04) cubre paquetes de terceros, no el código propio.

## 2. Opciones comparadas

**A. Imágenes A/B completas (ESP + `root.img` en dos particiones).**
Rollback perfecto, pero: el instalador crea 3 particiones y habría que rehacerlo; hay
que duplicar ~2 GB de raíz; la raíz instalada es *rw con paquetes apt y datos*, un
`root.img` nuevo los borraría; descarga de 1,7 GB por cada update. Descartada para dev.

**B. Paquetes `.deb` propios + repo APT (GitHub Pages).**
Encaja con `aurora-pkg` y dpkg, y es el modelo "bueno" a largo plazo, pero exige
empaquetar cada app/driver, firmar un repo, resolver dependencias con el kernel y no
resuelve ESP/kernel/initrd. Demasiado trabajo para una línea dev. Posible fase 4.

**C. Compilar en el portátil (`git pull` + `make`).**
Depende del Plan_GCC (autocompilación) y tarda mucho. Descartada.

**D. Actualización de ficheros por deltas + A/B solo de kernel/initrd en la ESP
con contador de arranque y rollback. ← RECOMENDADA**
* Canal "dev" = un paquete de actualización firmado con un **manifiesto** (sha256 de
  cada fichero del sysroot + del kernel/initrd). CI o la PC de Alvaro generan un
  **delta** respecto a la versión anterior (solo ficheros cambiados + lista de
  borrados), normalmente pocos MB.
* El cliente `aurora-update` (script bash, como `aurora-install`/`aurora-pkg`)
  compara su manifiesto instalado con el remoto, descarga, verifica y aplica.
* Kernel+initrd en **dos slots** de la ESP con *boot counting*; la raíz se actualiza
  por fichero (`tmp + rename`) con copia de seguridad de lo que reemplaza.
* No toca particiones, apt, `/data` ni cuentas.

**Origen de los artefactos (dos fuentes, mismo formato):**
1. **GitHub Releases** (canal "dev", pre-release que se reescribe, p. ej. tag `dev-latest`,
   más tags `dev-YYYYMMDD-<sha>` para volver atrás): las construye un workflow
   `update.yml` al hacer push a una rama/main. Límite: 2 GiB por asset (por eso deltas, no
   `root.img`). Si el repo es privado hace falta un token de solo lectura en
   `/data/etc/aurora-update.conf` (modo 600); si es público, nada.
2. **LAN** (`channel=lan`, `url=http://<IP-PC>:8000/`): `make update-bundle` en la PC de
   Alvaro (Kali, donde ya compila) y `python3 -m http.server` en `build/update/`. Es lo más
   rápido para iterar y no depende de CI ni de internet. Útil desde el día 1.

## 3. Diseño detallado

### 3.1 Formato del paquete
```
update/
  channel.json        {"channel":"dev","version":"dev-20261215-abc1234","base":["…"],"min_updater":1}
  MANIFEST.sha256     sha256  modo  uid:gid  ruta   (todo lo que existe en el sysroot nuevo)
  MANIFEST.sig        firma ed25519 (openssl pkeyutl) de MANIFEST.sha256 + channel.json
  boot/kernel.elf  boot/initrd.tar  boot/BOOTX64.EFI(opcional)
  files-<base>-to-<ver>.tar.xz   solo ficheros nuevos/cambiados
  deleted.txt                    rutas a borrar
```
Si el cliente no tiene la `base` exacta (primera vez o saltó versiones) pide el
`files-full.tar.xz` por **bloques de directorios** (`/usr/bin`, `/usr/lib/aurora`,
`/usr/share/aurora`…), nunca los 1,7 GB de golpe: se limita a rutas "propiedad de Aurora"
(`installer/update-paths.txt`). Lo instalado con apt (`/var/lib/dpkg`, paquetes) y
`/data`, `/etc` (tmpfs), `/home` quedan **fuera**: así no se pisan.

Firma: clave pública en el sysroot (`/usr/share/aurora-update/dev.pub`); privada solo en
la PC de Alvaro o como *secret* de Actions. Sin firma válida no se aplica nada
(el updater corre como root: una descarga manipulada sería root en el portátil).
`openssl` ya está en el sistema.

### 3.2 Aplicar (orden pensado para que un corte de luz no deje sin arrancar)
1. Comprobar red, espacio (ESP ≥ 2× kernel+initrd; raíz ≥ tamaño del delta ×2) y que
   `e2fsck`/montaje no esté sucio (si `/` está ro por sucio: abortar).
2. Descargar a `/data/update/stage/` (el log y los datos viven ahí; no usar RAM) y
   verificar firma + sha256 de **todo** antes de tocar nada.
3. Montar la ESP (`/dev/disk` por etiqueta `AURORAESP`, o usando `/proc/bootdev`) y copiar
   `kernel-<ver>.elf` / `initrd-<ver>.tar` al slot **inactivo** (nombres nuevos, no se
   sobrescribe nada en uso). `sync`, releer y comparar sha256 desde la ESP.
4. Guardar en `/data/update/backup/<ver_anterior>.tar` los ficheros de la raíz que se van a
   reemplazar/borrar (solo los del delta → pequeño).
5. Aplicar el delta a la raíz: cada fichero `nuevo.tmp` → `rename` (atómico en ext2);
   borrados al final; `sync`.
6. Escribir en la ESP `aurora.next` (slot nuevo, `tries=0`) y renombrar a `aurora.conf`
   solo al final, guardando `aurora.conf.prev`. Reiniciar (opcional: `--reboot` o aviso).

### 3.3 Arranque con rollback (lo único que obliga a tocar el cargador)
Un cargador de una sola entrada no puede recuperarse solo, así que se añade **boot
assessment estilo systemd-boot** (cambio pequeño en `efi_main.c`, ya sabe leer la ESP):
* `aurora.conf` admite `slot_a=…`, `slot_b=…`, `default=a|b` y `trial=b`.
* Si hay `trial=`, el cargador incrementa el contador en `\aurora\boot.try` (escritura en
  la ESP vía `EFI_SIMPLE_FILE_SYSTEM`, que ya se usa para leer) **antes** de saltar al
  kernel; si el contador ya vale ≥ 3 arranca el slot anterior (`default`) y marca `failed`.
* El sistema marca éxito: `init` (o un servicio `aurora-update-ok`) tras llegar al
  escritorio/login y 60 s sin pánico ejecuta `aurora-update --confirm`, que fija
  `default=<slot nuevo>`, borra `trial` y `boot.try`.
* Si el cargador cayó al slot anterior, el init arranca en modo "revertir": restaura el
  backup de `/data/update/backup` para que **la raíz coincida con el kernel**, deja
  `FAILED` y lo muestra en la notificación + `aurora.log`.
* Seguro adicional: si falta/está corrupto `aurora.conf`, el cargador prueba una lista
  fija (`\aurora\kernel.elf`, `\kernel.elf`, slots) en vez de morir (hoy solo prueba
  candidatos de kernel genéricos).
* `BOOTX64.EFI` **no se actualiza automáticamente** salvo `--bootloader` explícito
  (se escribe a `BOOTX64.NEW` y se renombra, conservando `BOOTX64.OLD`; se añade además
  una entrada Boot#### de respaldo si es posible). Es la única pieza que, si falla, no
  tiene recuperación propia.
* **Red de seguridad permanente:** el USB/ISO live sigue arrancando siempre; el
  instalador podría ofrecer "Reparar ESP" (copiar kernel+initrd de la ISO) sin tocar
  datos. Recomendado antes de la primera actualización real.

## 4. Riesgos y mitigaciones
| Riesgo | Mitigación |
|---|---|
| Kernel nuevo no arranca | contador + slot anterior (3.3); ESP nunca pierde el slot bueno |
| Kernel arranca pero userland/driver rompe (p. ej. crocus/i915 en Portégé) | `--confirm` solo tras llegar al escritorio; si falla el login, tras 3 reinicios revierte |
| Corte de luz con la raíz a medias | `tmp+rename`, backup del delta, manifiesto instalado solo se actualiza al final; reintento idempotente (`aurora-update --resume`) |
| Descarga manipulada | firma ed25519 + sha256; HTTPS con CA del sistema |
| ext2 sucio tras corte | ya se monta ro; el updater se niega y manda a `aurora-fsck` |
| Kernel y userland desacoplados | kernel+initrd siempre como pareja; el manifiesto declara `kernel_abi`; si cambia, el delta se marca "requiere reinicio" y se aplica la raíz **después** de confirmar el slot (modo en dos pasos) |
| ESP sin sitio | 512 MiB sobra (2 slots ≈ 150 MB); se purgan slots antiguos |
| Repo privado / token | token mínimo de lectura en `/data/etc` (600), no en el repo ni en la ISO |
| Wi-Fi/red no disponible | canal LAN por cable (e1000e probado) |

## 5. Plan por fases
* **U0 — Base (sin tocar el arranque).** `make update-bundle` (manifiesto + delta + firma),
  `aurora-update check|download|apply` solo para la **raíz** (apps, libs, scripts), con
  backup y `--rollback`. Canal LAN. Prueba en QEMU con `qemu-boot-test` sobre un disco
  instalado (`tests/installer/run_install_test.sh` ya instala en QEMU).
* **U1 — Kernel/initrd con A/B y contador.** Cambios en `efi_main.c` (+ equivalente BIOS
  si se quiere), slots en la ESP, `--confirm`, reversión de la raíz. Pruebas en QEMU
  forzando un kernel que falla (cmdline `panic`) y un corte de energía simulado.
  **Aquí está el riesgo real**; no se activa en el portátil sin pasar la batería completa.
* **U2 — Canal GitHub.** `update.yml` publica el pre-release `dev-latest` (+ tags),
  firma con secret, `aurora-update` con `channel=github`, token opcional.
* **U3 — Automático y sencillo.** Servicio/timer en `init` (comprueba al arrancar y cada
  N h con red, **descarga y aplica solo si el usuario lo permite**: por omisión descarga
  y avisa con `aurora-notify`; `auto=apply` lo aplica y pide reinicio), panel en
  Configuración ("Actualizaciones": versión, canal, comprobar, revertir) y registro en
  `aurora.log`.
* **U4 (opcional).** Actualizar `BOOTX64.EFI`, "Reparar ESP" en el instalador y estudiar
  `.deb` propios (opción B) si el delta de ficheros se queda corto.

## 6. Qué haría falta de Alvaro (todo de una vez, sin pruebas sueltas)
1. Confirmar si prefieres arrancar por **U0 + canal LAN** (recomendado: útil ya y sin
   riesgo de arranque) y dejar GitHub para U2.
2. ¿El repo es público o privado? (decide si hace falta token).
3. Cuando se llegue a U1: un único script de diagnóstico en el portátil que muestre
   ESP/UUID/tamaño libre y haga una actualización de prueba con la batería de rollback.

No se necesita hardware para U0: se valida entero en QEMU.

## 7. Estado U0 (2026-12-15, hecho en esta rama, sin fusionar)
Alvaro confirmó: empezar por U0 + canal LAN; el repo es **público** (U2 sin token).
* `scripts/mk-update-bundle.sh` (`make update-bundle`): MANIFEST + espejo de ficheros +
  firma ed25519. Exclusiones en `installer/update-excludes.txt`.
* `scripts/aurora-update` (instalado en `/usr/sbin`): `status|check|apply|rollback`,
  baja solo los ficheros cambiados (espejo HTTP, sin necesidad de delta), verifica
  firma y sha256 antes de tocar nada, copia de seguridad + `rename` atómico.
  De momento solo la raíz; kernel/initrd se avisan pero no se instalan (U1).
* Probado en el host (raíz simulada + `python3 -m http.server`): primera instalación,
  update con borrado y fichero con espacios, rollback, firma manipulada rechazada.
  **QEMU validado (2026-12-15):** `tests/installer/run_update_test.sh` instala en un disco UEFI,
  lo arranca con red e1000e y ejecuta check/apply/rollback contra un servidor del host:
  PASS (2 ficheros cambiados + 1 borrado, rollback limpio, e2fsck -fn OK). Portátil sin probar.
  `make` embebe `installed.manifest` en la imagen (`mk-update-bundle.sh --embed`), así el
  primer update solo manda diferencias y no hay que hashear toda la raíz en el portátil.
* Uso (PC): una vez `scripts/mk-update-bundle.sh --genkey` y commit de
  `installer/update-dev.pub`; luego `make iso` (o solo `make sysroot`), `make update-bundle`,
  `cd build/update && python3 -m http.server 8000`.
  En el portátil: `echo url=http://IP-PC:8000 > /data/etc/aurora-update.conf; sudo aurora-update apply`.
  La ISO/instalación debe llevar `aurora-update` y la clave pública, así que la primera
  vez hay que instalar con una ISO construida con ellos.

## 8. Estado U1 (2026-12-15, misma rama, sin fusionar)
* **Cargador UEFI** (`bootloader/efi/efi_main.c`, marcador `AURORA-SLOTS-1`): lee
  `\aurora\boot.state` (256 bytes: `default=`, `trial=`, `tries=`, `failed=`). Con `trial=`
  incrementa `tries` y lo escribe en la ESP **antes** de saltar al kernel; con 3 intentos
  sin confirmar, o si faltan los ficheros, vuelve a `default=` (o al `kernel=` de aurora.conf)
  y deja `failed=`. Pasa al kernel `aur.slot=<slot|base>`, `aur.trial=1`, `aur.slotfailed=1`.
  Slots en `\aurora\slots\<ver>\{kernel.elf,initrd.tar}`. UEFI y BIOS. El cargador BIOS (`bootloader/bios/slots.c`) hace lo mismo: lee `\aurora\boot.state`,
  suma el intento ANTES de saltar al kernel reescribiendo en su sitio el primer sector del fichero de
  estado (INT 13h AH=43h, `int13_write_512`; no toca FAT ni directorio) y añade `aur.slot=` etc. a la
  cmdline. `fat16_find` admite varios niveles de directorio (`aurora/slots/<v>/kernel.elf`).
  Cargador BIOS = stage2 en el sector 16 de la ESP (+ stage1 en el MBR): `aurora-update bootloader`
  (o el primer `apply`) escribe `boot/stage2.bin`, reajusta `ns` del bloque AURB (0x1A8) y guarda copias.
* **`aurora-update apply`**: si el paquete trae kernel/initrd (lineas `b` firmadas en el
  MANIFEST; `make update-bundle` las añade), los baja, los copia al slot nuevo, relee y
  compara sha256, aplica la raiz y por ULTIMO activa `trial=`. `aurora-update bootloader`
  instala el cargador nuevo (guarda `BOOTX64.OLD`). Un cargador sin slots se detecta y
  no se arma ninguna prueba.
* **`aurora-update boot-check`** (lo lanza `init` en segundo plano, `user/glibc/apps/init`):
  si el arranque es de prueba y pasan 90 s vivo, confirma (`default=<slot>`) y borra slots
  viejos; si el cargador volvio atras (`aur.slotfailed=1`), restaura la raiz con el backup.
  OJO: confirmar por tiempo es una aproximacion; si se quiere "llego al escritorio",
  hay que enganchar el compositor (pendiente).
* **QEMU** (`tests/installer/run_slots_test.sh`, tras `run_update_test.sh`): PASS. A) apply
  deja `trial=t2`, el siguiente arranque prueba el slot y boot-check lo confirma;
  B) kernel roto: 3 intentos y vuelta al slot anterior con `aur.slotfailed=1`.
* **Pendiente / limites:** la ISO instaladora debe llevar el cargador nuevo (el instalador
  copia el de la ISO, asi que basta reconstruirla); en un sistema ya instalado hay que
  hacer `aurora-update bootloader` (o reinstalar). El `init` modificado no se ha probado
  arrancando (solo compila): `boot-check` se probo invocandolo por boot-tests. Portatil
  sin probar. BIOS: ver tests/installer/run_update_bios_test.sh.

## 9. Estado U2 + U3 (2026-12-15, misma rama, sin fusionar)
**U2 — GitHub Releases.** `.github/workflows/update.yml` (push a main o manual): `make iso`,
descarga `MANIFEST`/`channel.json` de la release anterior, genera el paquete con
`mk-update-bundle.sh --archive` y recrea la pre-release **`dev-latest`**. Assets: `channel.json`,
`MANIFEST(.sig)`, `delta.tar.xz` (cambios respecto a la version previa), `full-NN.tar.xz`
(trozos <1,5 GiB, por el limite de 2 GiB de GitHub), `boot-kernel.elf`, `boot-initrd.tar`,
`boot-BOOTX64.EFI`. El cliente usa por omision
`https://github.com/AlvaroG-Dev/AuroraOS/releases/download/dev-latest` (repo publico, sin
token): con la version instalada = `delta_from` baja solo el delta; si no, los `full-NN`.
Probado en el host con un servidor local en modo archive (full, delta, rollback); el workflow
**no se ha ejecutado** (no se puede desde aqui).
**Para activarlo (una vez):** `scripts/mk-update-bundle.sh --genkey`, commit de
`installer/update-dev.pub`, y crear el secreto del repo `AURORA_UPDATE_KEY` con el contenido de
`~/.aurora-update/dev.key` (Settings > Secrets > Actions). Sin eso el workflow falla con un aviso.
Limites: sin tags fechados (solo `dev-latest`), el espacio de la runner (~14 GB) es justo
con Wine; el primer `full` baja ~1-2 GB.

**U3 — automatico.** `init` lanza `aurora-update daemon`: hace `boot-check` y, tras 2 min,
comprueba cada `interval=` horas (6). `auto=` en `/data/etc/aurora-update.conf`: `off`,
`check` (por omision: notificacion con `aurora-notify` y estado en `/run/aurora-update.status`)
o `apply` (descarga, aplica y avisa de que hay que reiniciar). Pendiente: panel
"Actualizaciones" en la app Configuracion (version, canal, comprobar, revertir) y confirmar el
slot por "llego al escritorio" en vez de por tiempo.

## 10. Panel y confirmación por escritorio (2026-12-15)
* **Panel "Actualizaciones"** en Configuración (grupo Sistema, antes de "Acerca de"): estado,
  versión instalada, servidor, kernel en uso (`aur.slot`), si el arranque es de prueba, modo
  automático, último resultado y botones Comprobar / Actualizar / Revertir. La app no corre como
  root: escribe `check|apply|rollback` en `/run/aurora-update/cmd` y el servicio
  (`aurora-update daemon`, lanzado por init) lo ejecuta y publica `status` (`estado|texto`) y `log`.
  Compila (`gcc -fsyntax-only`) y se instala en la ISO; **no se ha visto en pantalla** (los tests
  QEMU usan `boot-tests`, que no arranca el compositor).
* **Confirmación por escritorio:** en un arranque de prueba `boot-check` espera a que
  `aurora-wayland` lleve 45 s vivo con el mismo pid (máx. 10 min); si no llega, no confirma y el
  cargador sigue contando intentos. `AURORA_UPDATE_CONFIRM_DELAY` la sustituye por una espera fija (tests).
* **QEMU repetido con el código final:** `run_update_test.sh` PASS y `run_slots_test.sh` PASS
  (slot bueno confirmado, kernel roto vuelve al anterior tras 3 intentos, el servicio atiende
  una orden `check` y deja `status`).

## Actualizaciones rápidas (2027-01-01)
Medido en la versión `9e4e30531`: 500 MB de delta para 30 ficheros, 479 de ellos `auroraos.tar.gz`, y
1,24 GB si se había saltado una versión.
- **Compilación reproducible**: lo que no cambia da el mismo fichero. Fuentes en trozos
  (`scripts/mk-source-tars.py`), `nvidia*.kur` sin fecha ni máquina, plantilla de Wine y `boot-initrd.tar` con
  fechas fijas. Sin esto el `id` de los módulos cambiaba siempre y toda actualización pedía reiniciar.
- **Tramos**: `full-NN.tar.xz` es una ristra de flujos xz independientes e `INDEX.xz` (su sha256 va en
  `channel.json`, firmado) dice qué tramo trae cada fichero; el cliente los pide con HTTP Range. Un `full-NN` entero
  sigue siendo un `.tar.xz` normal y se sigue publicando `delta.tar.xz`: los clientes anteriores no notan nada.
- **Instalar**: `/usr/share/aurora-update/stage` (nuevo) y `old` (anterior, enlaces duros) en el disco de la raíz;
  `aurora-upd` hace save/apply/restore en un proceso. `files.tar` solo queda para copias de clientes anteriores.
- **Varias seguidas sin reiniciar**: mientras el kernel de una actualización no se ha probado
  (`backup/trial`), la copia sigue siendo la del sistema anterior a ella y las siguientes solo le añaden.
- **Sin cambio de kernel** (`backup/sameboot`): ni slot, ni reinicio, ni rollback de kernel.
- **Leer la ESP**: `kernel/fat32.c` leía de 4 en 4 KiB; en lectura secuencial ahora dobla hasta 64 KiB. Comprobar
  kernel e initrd en un disco de 150 peticiones/s baja de 65 s a 6.
- Pruebas: `tests/installer/run_update_host_test.sh` (host, 30 s), `run_update_speed_test.sh` (tiempos en QEMU con
  disco lento) y las de QEMU de siempre. Los mismos ~30 ficheros y kernel nuevo, sin KVM: 603 s con el cliente
  anterior; con el nuevo, 59 s si ya estaba descargada (preparar en segundo plano: 64 s) y 20 si no cambia el kernel.
