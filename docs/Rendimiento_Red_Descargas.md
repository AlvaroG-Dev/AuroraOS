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


## Segunda tanda (2026-12-02): sospechosos implementados

Medido en QEMU TCG con `curl` a un servidor de la máquina anfitriona (la
variación entre pasadas es grande, 5,5 a 8,8 MB/s con el mismo binario, así que
solo cuentan las mejoras claras). Suite del kernel: 215 pasan, 2 fallan (los
mismos que en main: devtmpfs readdir y un test de kthread/IRQ 15 que a veces
recibe una IRQ real).

| Sospechoso | Qué se hizo |
|---|---|
| Heap first-fit para buffers RX | Se probó una clase `slab-4000` y se RETIRÓ: arrancando desde USB con /data en ext2 rw aparecía `[SLAB] slab-256: freelist vacía (corrupción)` (alguien depende de que los bloques de 2-4 KB vengan del heap). Un intento previo con cachés en `heap.c` rompió los tests de pty. Queda sin resolver; el cuello real era el buddy. |
| Un ACK por segmento | ACK retrasado (RFC 1122): se acusa uno de cada dos segmentos en orden, o a los 40 ms (`tcp_timer_tick`). Fuera de orden, duplicado, descartado o con FIN se acusa al instante. Un segmento con ACK propio (datos salientes) anula el pendiente. |
| Sin SACK | SACK-permitted en el SYN y bloques SACK (hasta 3, fusionando contiguos) en los ACK cuando hay huecos. Solo lado receptor: ayuda a que el servidor recupere pérdidas en descargas. El uso de SACK al enviar (subidas) NO está hecho. |
| Ventana RX de 560 KB | `TCP_RX_MAX_SKBS` 384 a 768 (1,1 MB) y pool de skbs 2048 a 4096 (8 MB en heap). `TCP_SKB_RESERVE` se mantiene. |
| Doble copia en RX | Las tramas con páginas (igb/igc/e1000e) ya no se aplanan en un `kmalloc` antes de copiarlas: `lkpi_netif_rx_sg` copia los trozos una sola vez al skb del pool. |
| Kernel a -O0 | Objetos de red (`checksum`, `tcp`, `ip`, `skb`, `netif`, `netif_lkpi`, `udp`) y `string.o` a -O2. Checksum con palabras de 64 bits (test nuevo contra la versión ingenua con todas las longitudes y alineaciones). |
| `lkpi_softirqd` único | NO se cambió: con un solo hilo el orden de las tramas se conserva y no apareció como cuello de botella tras lo anterior; se mide en el PC real con `/proc/aurora-prof`. |
| slirp sin window scale | Es una limitación de QEMU, no del kernel: en QEMU el techo es ~64 KB por RTT. Lo que de verdad dirá algo es el PC real. |

No probado en este entorno: pérdida de paquetes real (QEMU no la simula), y
ningún hardware real.
