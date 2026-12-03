// kernel/buddy.c
//
// Buddy allocator sobre bitmap plano, compartido con pmm.c.
//
// IMPORTANTE: este archivo NO tiene lock propio. Todas las funciones
// que tocan el bitmap asumen que el llamante tiene pmm_lock cogido.
// Ver buddy.h para el contrato completo.
//
// La razón: el bitmap es el mismo que usa pmm.c para pmm_alloc_page,
// pmm_free_page, etc. Si buddy_* cogiera su propio lock, habría race
// con esas funciones (ambos escriben sobre el mismo byte del bitmap).

#include "buddy.h"
#include "pmm.h"
#include "serial.h"
#include "klog.h"
#include <stddef.h>

static uint64_t buddy_total_pages = 0;
static uint8_t *buddy_bitmap = NULL; // apuntamos al mismo bitmap de pmm
static uint32_t buddy_max_order = 0;

// Cota inferior, por orden, del primer bloque alineado que puede estar libre:
// no hay ningun bloque libre de ese orden por debajo. Sin ella cada
// asignacion recorria el bitmap desde 0 (con la memoria baja casi toda ocupada
// eran cientos de miles de comprobaciones por cada pagina, y la pila de red
// pedia una por paquete). Toda liberacion debe bajarla: buddy_note_free().
static uint64_t buddy_hint[64];

void buddy_note_free(uint64_t start, uint64_t count) {
    (void)count;
    for (uint32_t o = 0; o <= buddy_max_order && o < 64; o++) {
        uint64_t a = start & ~((1ULL << o) - 1);
        if (a < buddy_hint[o]) buddy_hint[o] = a;
    }
}

// floor_log2: mayor k tal que 2^k <= v. v debe ser > 0.
static uint32_t floor_log2(uint64_t v) {
    uint32_t r = 0;
    while (v >>= 1) r++;
    return r;
}

void buddy_init(uint64_t total_pages, uint8_t *bitmap_ptr) {
    if (total_pages == 0 || !bitmap_ptr) {
        LOG_ERR("[BUDDY] init inválido: total_pages=%lu bitmap=%p",
                (unsigned long)total_pages, (void *)bitmap_ptr);
        buddy_total_pages = 0;
        buddy_bitmap = NULL;
        buddy_max_order = 0;
        return;
    }
    buddy_total_pages = total_pages;
    buddy_bitmap = bitmap_ptr;
    for (int i = 0; i < 64; i++) buddy_hint[i] = 0;
    // Mayor orden posible. Si total_pages no es potencia de 2, el mayor
    // bloque asignable es 2^floor_log2(total_pages) páginas.
    buddy_max_order = floor_log2(total_pages);
    LOG_INFO("[BUDDY] Inicializado. total_pages=%lu max_order=%u",
             (unsigned long)total_pages, buddy_max_order);
}

// ---------------------------------------------------------------------------
// Helpers sobre el bitmap. NO tienen lock; el llamante debe tener pmm_lock.
// ---------------------------------------------------------------------------

// Comprueba si un rango de bits [start, start+count) está libre (0).
// Devuelve 1 si todo el rango está libre y dentro de los límites.
static int range_free(uint64_t start, uint64_t count) {
    if (!buddy_bitmap) return 0;
    if (start + count > buddy_total_pages) return 0;
    uint64_t i = 0;
    while (i < count) {
        uint64_t b = start + i;
        if ((b & 7) == 0 && count - i >= 8) { // byte entero
            if (buddy_bitmap[b / 8]) return 0;
            i += 8;
        } else {
            if (buddy_bitmap[b / 8] & (1 << (b % 8))) return 0;
            i++;
        }
    }
    return 1;
}

// Marca un rango como usado (1).
static void range_mark_used(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        uint64_t b = start + i;
        buddy_bitmap[b / 8] |= (1 << (b % 8));
    }
}

// Marca un rango como libre (0).
static void range_mark_free(uint64_t start, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        uint64_t b = start + i;
        buddy_bitmap[b / 8] &= ~(1 << (b % 8));
    }
}

// ---------------------------------------------------------------------------
// API pública. REQUIERE: pmm_lock cogido por el llamante.
// ---------------------------------------------------------------------------

uint64_t buddy_alloc_order(uint32_t order) {
    if (!buddy_bitmap || order > buddy_max_order) return 0;

    // Buscar el bloque más pequeño (menor orden) que pueda satisfacer la
    // petición. Empezamos en `order` y subimos.
    //
    // Los bloques de orden `o` están alineados a 2^o páginas, así que
    // iteramos `start` en pasos de 2^o.
    for (uint32_t o = order; o <= buddy_max_order; o++) {
        uint64_t size = (1ULL << o);
        uint64_t start = (buddy_hint[o] + size - 1) & ~(size - 1);
        for (; start + size <= buddy_total_pages; start += size) {
            if (range_free(start, size)) {
                // Se asigna la primera mitad (2^order paginas) desde `start`;
                // el resto del bloque queda libre (bloques menores).
                uint64_t final_size = (1ULL << order);
                range_mark_used(start, final_size);
                buddy_hint[o] = start + size;
                if (o > order)
                    buddy_note_free(start + final_size, size - final_size);
                return start * PAGE_SIZE;
            }
        }
        buddy_hint[o] = start; // ninguno libre de este orden
    }
    return 0;
}

void buddy_free_order(uint64_t phys_addr, uint32_t order) {
    if (!buddy_bitmap || order > buddy_max_order) return;

    if (phys_addr % PAGE_SIZE != 0) {
        LOG_ERR("[BUDDY] free_order: dirección no alineada a página: 0x%lx",
                (unsigned long)phys_addr);
        return;
    }

    uint64_t start = phys_addr / PAGE_SIZE;
    if (start + (1ULL << order) > buddy_total_pages) {
        LOG_ERR("[BUDDY] free_order: rango fuera de límites: start=%lu "
                "order=%u total=%lu",
                (unsigned long)start, order, (unsigned long)buddy_total_pages);
        return;
    }

    uint64_t cur_start = start;
    uint32_t cur_order = order;

    // Coalescing: subir mientras el buddy esté libre.
    //
    // En cada nivel, el buddy de un bloque que empieza en `cur_start` y
    // tiene orden `cur_order` es el bloque del mismo tamaño que empieza
    // en `cur_start ^ (1 << cur_order)`.
    while (cur_order < buddy_max_order) {
        uint64_t buddy = cur_start ^ (1ULL << cur_order);
        // El buddy debe estar dentro de los límites.
        if (buddy + (1ULL << cur_order) > buddy_total_pages) break;
        // Y debe estar completamente libre.
        if (!range_free(buddy, (1ULL << cur_order))) break;

        // Fusionar: el bloque fusionado empieza en el menor de los dos.
        if (buddy < cur_start) cur_start = buddy;
        cur_order++;
    }

    // Marcar el bloque fusionado como libre.
    range_mark_free(cur_start, (1ULL << cur_order));
    buddy_note_free(cur_start, 1ULL << cur_order);
}

int32_t pages_to_order(uint64_t pages) {
    if (pages == 0) return -1;
    if ((pages & (pages - 1)) != 0) return -1;
    // pages es potencia de 2. El orden es log2(pages).
    // __builtin_ctzll(pages) cuenta los ceros a la derecha, que es
    // exactamente log2(pages) para potencias de 2.
    return (int32_t)__builtin_ctzll(pages);
}
