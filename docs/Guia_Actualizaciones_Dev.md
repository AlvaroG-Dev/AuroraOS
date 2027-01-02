# Actualizaciones de AuroraOS (solo desarrollo): guía sencilla

## Cómo funciona (en 5 líneas)
1. Tú programas y haces `push` a `main`. GitHub (Actions) construye AuroraOS y publica una
   versión llamada **dev-latest**, firmada con tu clave.
2. Tu portátil (con AuroraOS instalado) mira de vez en cuando si hay una versión nueva y te avisa.
3. Tú pulsas **Actualizar** en *Configuración → Actualizaciones*. Solo baja lo que ha cambiado.
4. Reinicias. El kernel nuevo se **prueba**: si arranca y llega al escritorio, se queda.
5. Si el kernel nuevo no arranca, tras 3 intentos el portátil vuelve **solo** al anterior y deja
   el sistema como estaba. El USB de instalación sigue sirviendo siempre como salvavidas.

## Lo que tienes que hacer UNA SOLA VEZ
En tu PC (la de Kali), dentro del repositorio:
1. `scripts/mk-update-bundle.sh --genkey`
   (crea tu clave secreta en `~/.aurora-update/dev.key` y la pública en `installer/update-dev.pub`).
2. `git add installer/update-dev.pub && git commit -m "clave publica de actualizaciones"` y súbelo.
3. En GitHub: repositorio → *Settings → Secrets and variables → Actions → New repository secret*.
   Nombre: `AURORA_UPDATE_KEY`. Valor: el contenido de `cat ~/.aurora-update/dev.key`. **No la subas al repo.**
4. Fusiona la rama `claude/project-thread-tfa38t` a `main` (si ya estás de acuerdo). Eso lanza el
   workflow *update-dev* (pestaña Actions); tarda un buen rato la primera vez.
5. Construye la ISO instaladora **después** del paso 2 (para que lleve tu clave pública):
   `make installer-iso` e instala AuroraOS en el portátil con ella.

## Cada vez que quieras actualizar el portátil
1. Haz `push` a `main` y espera a que el workflow *update-dev* acabe (verde).
2. En el portátil: *Configuración → Actualizaciones → Comprobar → Actualizar*, y reinicia.
   (O por terminal: `sudo aurora-update apply`.)
3. Al reiniciar se prueba el kernel nuevo; se confirma solo cuando el escritorio lleva 45 s estable.

Si no te gusta el resultado: *Configuración → Actualizaciones → Revertir* (o `sudo aurora-update rollback`).

## Alternativa sin GitHub (por la red de casa)
En el PC: `make update-bundle` y luego `cd build/update && python3 -m http.server 8000`.
En el portátil: `echo url=http://IP-DEL-PC:8000 > /data/etc/aurora-update.conf` y actualizar como siempre.

## Avisos automáticos
En `/data/etc/aurora-update.conf` (todo opcional): `auto=download` (por defecto: descarga la versión nueva
en segundo plano, con la prioridad mínima, y avisa; al pulsar *Actualizar* solo queda instalarla),
`auto=check` (solo avisar), `auto=apply` (también instalarla sola) o `auto=off` (no mirar); `interval=6` (horas).
Si la descarga pasa de 300 MB no se hace sola: espera a que pulses *Actualizar*.

## Por qué es rápida, y cuándo hay que reiniciar
- Solo se bajan los trozos que faltan, aunque te hayas saltado varias versiones.
- Los ficheros nuevos se preparan aparte y se ponen de golpe; los anteriores se guardan sin copiarlos.
- Si el kernel no ha cambiado **no hay que reiniciar**. Los programas que estén abiertos usan lo nuevo
  al volver a abrirse; el aviso dice cuáles son. Si el kernel cambia, se prueba al reiniciar, como siempre.

## Qué pasa con /etc
La actualización también lleva a `/etc` los cambios del sistema, siempre comparando tres versiones:
la que traía tu instalación, la nueva y la tuya. No borra ninguna configuración:
- Fichero que no has tocado: se actualiza. Fichero nuevo del sistema: se crea.
- Fichero que has editado: tus líneas ganan siempre; solo entran las que no choquen con ellas.
- Fichero que borraste: no vuelve. Fichero tuyo: no se toca. Contraseñas, `fstab`, `hostname` y
  `resolv.conf`: nunca.
- Si no se puede saber quién lo cambió, se deja el tuyo y la versión nueva queda en `/data/update/etc-new/`.

`aurora-update etc` enseña qué cambiaría sin escribir nada; `sudo aurora-update etc --yes` lo aplica.
Antes de cada cambio se guarda copia en `/data/update/etc-backup/`, y *Revertir* también deshace `/etc`.

## Qué no hace todavía
Funciona con BIOS y con UEFI (el cargador de cada uno lleva los slots A/B; la primera vez que haces
`Actualizar`, si el cargador es antiguo, `aurora-update` lo cambia solo y guarda copia: en BIOS
`aurora/stage2.old` y `aurora/mbr-before-update.bin` dentro de la ESP). Sin pruebas en el portátil real. El panel no se ha visto en pantalla. Si la
raíz se actualiza pero no reinicias, el userland nuevo corre sobre el kernel viejo hasta que reinicies.
Kernel y raíz se actualizan y se revierten siempre juntos: los módulos están en la raíz y solo valen
para su kernel. *Revertir* vuelve también al kernel anterior (desde el siguiente reinicio).
Detalle técnico: `docs/Plan_Actualizaciones_Dev.md`.
