// kernel/bcache.h
//
// Caché de bloques genérica (para ext2 y futuros FS con bloques de 1-4 KiB).
// Independiente del FS: cachea (bdev, nº de bloque lógico) con un tamaño de
// bloque `bs` que elige el llamante (potencia de 2, >= sector_size del
// dispositivo, <= 4096). Un mismo bdev debe usar siempre el mismo `bs`.
//
// Modelo: write-back. bc_get() devuelve el búfer con una referencia; el
// llamante modifica bc_data() y llama a bc_mark_dirty() DESPUÉS de cambiarlo y
// antes de bc_put(). Los sucios se escriben en bc_sync_*(), cada 5 s (ext2) o
// cuando son demasiados (bc_balance). Solo se expulsan búfers limpios y sin uso.
//
// Concurrencia: los aciertos no comparten cerrojo entre CPUs y ninguna E/S se
// hace con cerrojos de la caché tomados (ver el orden en bcache.c).
#ifndef KERNEL_BCACHE_H
#define KERNEL_BCACHE_H

#include "block.h"
#include "mutex.h"
#include <stddef.h>
#include <stdint.h>

typedef struct bc_buf bc_buf_t;

void bc_init(void);

// Lee (si no está en caché) el bloque `blk` y devuelve el búfer con una
// referencia. NULL si falla la E/S o los argumentos no son válidos.
bc_buf_t *bc_get(block_device_t *bdev, uint64_t blk, uint32_t bs);
// Como bc_get pero sin leer del disco: el contenido sale a cero. Para
// bloques recién asignados que se van a sobrescribir entero.
bc_buf_t *bc_get_new(block_device_t *bdev, uint64_t blk, uint32_t bs);

// Como bc_get_new pero sin poner a cero: SOLO si se va a escribir entero.
bc_buf_t *bc_get_over(block_device_t *bdev, uint64_t blk, uint32_t bs);

// El búfer si ya está en caché (con referencia), NULL si no (no lee del disco).
bc_buf_t *bc_get_cached(block_device_t *bdev, uint64_t blk, uint32_t bs);
// 1 si el bloque ya está en caché (sin leerlo).
int bc_present(block_device_t *bdev, uint64_t blk);
// Lee de una sola petición hasta `count` bloques consecutivos que falten (se
// para en el primero presente). Devuelve cuántos cargó. Sin referencias.
int bc_readahead(block_device_t *bdev, uint64_t blk, uint32_t count,
                 uint32_t bs);

void *bc_data(bc_buf_t *b);
uint32_t bc_size(const bc_buf_t *b);
uint64_t bc_block_no(const bc_buf_t *b);
void bc_mark_dirty(bc_buf_t *b);
// Datos de ficheros: se vuelcan antes que los metadatos (data=ordered).
void bc_mark_dirty_data(bc_buf_t *b);
// Datos que reescriben un bloque que el fichero ya tenia, dentro de su tamaño: ningun
// metadato depende de ellos y solo los espera bc_sync_ino(ino), sync y el volcado.
void bc_mark_dirty_over(bc_buf_t *b, uint32_t ino);
void bc_put(bc_buf_t *b);

// Escribe todos los búfers sucios de `bdev` y hace bdev_flush. 0 o -EIO.
int bc_sync_dev(block_device_t *bdev);
int bc_sync_data_dev(block_device_t *bdev);
// fsync de un fichero: sus datos y los metadatos, no los datos de los demas.
int bc_sync_ino(block_device_t *bdev, uint32_t ino);
// Solo los metadatos, con los datos que tienen que salir antes que ellos.
int bc_commit_dev(block_device_t *bdev);
int bc_sync_ordered_dev(block_device_t *bdev);
size_t bc_cache_bytes(void);
int bc_sync_all(void);
// Descarta todos los búfers de `bdev` (tras sync). -EBUSY si alguno tiene
// referencias. Se usa en umount para que el siguiente montaje relea el disco.
int bc_invalidate_dev(block_device_t *bdev);

// Sistema de ficheros montado en `bdev`: los metadatos se retratan con `lock`
// tomado, entre dos operaciones; antes se llama a pre(arg) para que deje en la
// caché lo que tenga pendiente. lock == NULL: quitarlo.
void bc_set_fs(block_device_t *bdev, mutex_t *lock, void (*pre)(void *),
               void *arg);
uint32_t bc_dirty_meta(block_device_t *bdev); // bloques de metadatos sucios
uint32_t bc_dirty_ordered(block_device_t *bdev); // datos que esperaria un fsync
void bc_balance(block_device_t *bdev, uint32_t bs); // tras escribir, sin cerrojos

// Journal (jbd2) de un dispositivo: los metadatos sucios (los que no son datos de
// ficheros) se escriben como UNA transacción por commit(), que al volver la ha
// dejado firme en el disco (y con ella los datos escritos antes). A su sitio van
// más tarde (bc_home_writeback, bc_checkpoint) y sin barrera. commit() devuelve 1
// si va quedando poco log (el hilo de volcado lo vacia), 2 si ya no caben otras dos
// (van a su sitio en el momento) y -ENOSPC si está lleno; ckpt()
// lo vacía cuando lo confirmado ya está firme en su sitio.
// `bufs` es un retrato privado. Ninguna de las dos puede llamar a bc_sync_*.
// Cada commit() lleva TODOS los metadatos sucios: el FS cuida de que quepan en el log.
typedef int (*bc_commit_fn)(void *priv, bc_buf_t **bufs, uint32_t n);
typedef int (*bc_ckpt_fn)(void *priv);
// Lee del log la ultima copia confirmada del bloque `blk`.
typedef int (*bc_old_fn)(void *priv, uint32_t blk, void *buf);
void bc_set_journal(block_device_t *bdev, bc_commit_fn commit, bc_ckpt_fn ckpt,
                    bc_old_fn old, void *priv); // commit == NULL: quitarlo
// Con el cerrojo del FS tomado solo se puede volcar entre dos operaciones: se avisa con
// bc_fs_idle(b, 1) y despues se repone lo que devolvio.
int bc_fs_idle(block_device_t *bdev, int on);
// Escribe en su sitio lo confirmado hace mas de `age_ns` (o ya, si es mucho).
void bc_home_writeback(block_device_t *bdev, uint64_t age_ns);
// Escribe en su sitio todo lo confirmado y vacía el log. Hace falta tras bc_sync_dev() y ANTES de dar otro uso a un bloque
// de metadatos liberado: si no, reproducir el log pisaría su contenido nuevo.
int bc_checkpoint(block_device_t *bdev);

// Cota de memoria en bytes (por defecto 16 MiB). Expulsa lo que sobre.
void bc_set_limit(size_t bytes);
// Cota según la RAM (1/4, 16..512 MiB) y reclamo bajo presión de memoria.
size_t bc_get_limit(void);
void bc_autosize(void);
size_t bc_reclaim(size_t bytes);

struct bc_stats {
  uint64_t hits, misses, evictions, writes, bufs, dirty;
};
void bc_get_stats(struct bc_stats *out);

#endif
