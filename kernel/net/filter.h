// kernel/net/filter.h
//
// Cortafuegos con estado (Plan_Seguridad S6). Dos cadenas (IN = paquetes que
// llegan a ip_input, OUT = paquetes que salen por ip_output), reglas por
// protocolo / red / puertos / interfaz / estado, y una tabla de conexiones
// (conntrack) que clasifica cada paquete como NEW, ESTABLISHED, RELATED o
// INVALID. No hay reenvio, asi que no existe cadena FORWARD.
//
// Se gobierna con /proc/net/firewall (herramienta aurora-fw) y se apaga con
// sec.fw=0 en la linea de comandos.

#ifndef KERNEL_NET_FILTER_H
#define KERNEL_NET_FILTER_H

#include "netif.h"
#include "skb.h"
#include <stddef.h>
#include <stdint.h>

#define FW_IN 0
#define FW_OUT 1

#define FW_ACCEPT 0
#define FW_DROP 1

#define FW_ST_NEW 1u
#define FW_ST_ESTABLISHED 2u
#define FW_ST_RELATED 4u
#define FW_ST_INVALID 8u

void fw_init(void);

// Paquete que entra. `ip` apunta a la cabecera IP (hdr_len bytes) seguida del
// transporte. Devuelve 0 para aceptar, <0 para descartar (no libera el skb).
int fw_filter_in(const netif_t *nif, const uint8_t *ip, size_t hdr_len,
                 size_t total_len);

// Paquete que sale. `l4` apunta al transporte (sin cabecera IP todavia).
int fw_filter_out(const netif_t *nif, uint32_t src, uint32_t dst,
                  uint8_t proto, const uint8_t *l4, size_t l4_len);

// Interfaz de texto para procfs. fw_dump devuelve un buffer kmalloc'd.
char *fw_dump(size_t *len_out);
int fw_command(const char *buf, size_t len);

// Para las pruebas.
void fw_reset(void);
int fw_enabled(void);

#endif
