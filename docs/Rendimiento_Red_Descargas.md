# Descargas lentas (1-2 MB/s con 500 Mbit/s): causa y arreglo

## Reproducción
QEMU (e1000 vía LinuxKPI, red de usuario), `curl` de un fichero de 300 MB servido por el anfitrión (`python3 -m http.server`): **≈1,2 MB/s** con la CPU del invitado saturada (en 20 s: ticks kthread 22 600, syscall 7 700, idle 17 400; 18 400 paquetes RX = ~1,2 ms de CPU por paquete). No es la red: es coste por paquete en el kernel.

## Causa (medida con muestreo de RIP vía gdbstub de QEMU)
Las funciones calientes eran `range_free`, `buddy_alloc_order`, `kmalloc_locked` y `memset`. `buddy_alloc_order` (kernel/buddy.c) buscaba un bloque libre **desde la página 0 en cada asignación**, comprobando bit a bit. Con la memoria baja casi toda ocupada eran cientos de miles de comprobaciones por página. La capa LinuxKPI/NIC pide páginas y buffers continuamente (RX por paquete), así que cada paquete pagaba ese recorrido. En un PC con 32 GB el bitmap es mucho mayor y el efecto es peor.

## Arreglo (kernel/buddy.c, buddy.h, pmm.c)
- Cota inferior por orden (`buddy_hint[]`): la búsqueda empieza donde puede haber un bloque libre. Toda liberación la baja (`buddy_note_free`, llamado desde `buddy_free_order`, `pmm_free_page` y `pmm_free_pages`).
- `range_free` comprueba bytes enteros (8 páginas) en vez de bit a bit.

Resultado en QEMU (TCG): **1,2 MB/s → 5,5-8,8 MB/s** (varía entre ejecuciones; el límite ahora es la emulación). Suite del kernel: 214 pasan, 2 fallan (devtmpfs y kthread; ya fallaban antes).

## Probado y descartado
- Cache de bloques de 2-8 KB en `kmalloc`: +8 % y rompía 5 tests de pty. Revertida.
- Compilar red y buddy a -O2: sin mejora medible sobre el ruido; no se incluye.

## Pendiente / sospechosos (no tocados)
1. El kernel entero se compila a -O0 (excepto gráficos): checksum, TCP y heap son lentos.
2. Heap `kmalloc_locked` es first-fit sobre lista enlazada (sigue saliendo en el perfil); el buffer RX de 2 KB + cabecera supera la clase mayor del slab (2048).
3. Un ACK por cada segmento (sin ACK retardado), sin SACK: con pérdidas la recuperación es lenta.
4. Una sola hebra `lkpi_softirqd` atiende NAPI, timers y TCP; cada paquete se copia 2 veces (aplanado en LinuxKPI + `skb_t`).
5. Ventana de recepción tope 560 KB (384 skbs): limita a ~28 MB/s con 20 ms de RTT.
6. QEMU slirp no negocia escalado de ventana (ws=0): en pruebas con QEMU no representa un CDN real.

## Cómo medir en el PC real (un solo comando)
`curl -o /dev/null -w '%{speed_download}\n' https://speed.cloudflare.com/__down?bytes=200000000` y justo después `cat /proc/net/dev` (columnas drop/errs) y `cat /proc/aurora-prof | grep ticks` (si `ticks_kthread` crece mucho, sigue siendo coste de CPU por paquete).
