// kernel/gfx/sysstatus.h — estado del sistema para la barra de menús:
// red (Wi-Fi / Ethernet), batería y sonido.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SYS_WIFI_MAX_NETS 32

enum {
  SYS_WIFI_NONE = 0, /* no hay tarjeta Wi-Fi */
  SYS_WIFI_IDLE,
  SYS_WIFI_SCANNING,
  SYS_WIFI_CONNECTING,
  SYS_WIFI_CONNECTED,
  SYS_WIFI_FAILED,
};

typedef struct {
  char ssid[33];
  int signal; /* dBm */
  int secure;
} sys_wifi_net_t;

typedef struct {
  int wifi_state;
  int wifi_off; /* apagado desde el centro de control */
  char wifi_ssid[33];
  int wifi_signal; /* dBm de la red conectada (0 = desconocido) */
  int nnets;
  sys_wifi_net_t nets[SYS_WIFI_MAX_NETS];
  int eth_up; /* alguna interfaz cableada con IP */
  int bat_present, bat_percent, bat_charging;
  int audio_present;
} sys_status_t;

void sysstatus_get(sys_status_t *out);
/* Sube cada vez que cambia algo visible en la barra. */
uint32_t sysstatus_generation(void);
/* Arranca el hilo que vigila red y batería (desde process context). */
void sysstatus_start(void);

/* Barras de señal 0..3 para un nivel en dBm. */
int sysstatus_bars(int dbm);

/* El módulo Wi-Fi (cfg80211.kur) publica su estado con el mismo texto que
 * /dev/aurora-wifi y registra cómo recibir órdenes ("scan", "disconnect",
 * "connect\t<ssid>\t<clave>"). */
void sysstatus_wifi_publish(const char *snap, size_t len);
extern void (*sysstatus_wifi_cmd_hook)(const char *cmd);
int sysstatus_wifi_cmd(const char *cmd);
void sysstatus_set_wifi_off(int off);
