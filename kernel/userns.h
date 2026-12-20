// kernel/userns.h — espacios de nombres de usuario (Plan_Seguridad S7).
//
// Modelo: las credenciales del proceso (uid, euid, gid...) guardan SIEMPRE el
// id del kernel ("kuid"). Un proceso dentro de un espacio de usuario ve y
// pasa ids "del espacio" que se traducen con uid_map/gid_map. Las capacidades
// de un proceso en un espacio de usuario valen solo dentro de el: el kernel
// las ignora para operaciones globales (capable() es falso) y las usa para
// las operaciones acotadas al espacio (unshare/clone de otros espacios,
// chroot, setuid dentro del mapa, hostname del espacio UTS...).
#ifndef KERNEL_USERNS_H
#define KERNEL_USERNS_H

#include <stddef.h>
#include <stdint.h>

struct process;

#define USERNS_MAX_EXTENTS 5
#define USERNS_OVERFLOW_ID 65534u
#define USERNS_NONE 0xFFFFFFFFu

typedef struct user_ns {
  int refs;
  struct user_ns *parent;
  int level;
  uint32_t id;
  uint32_t owner_kuid, owner_kgid; // quien lo creo
  struct {
    uint32_t first, lower, count; // lower ya es id del kernel
  } uid[USERNS_MAX_EXTENTS], gid[USERNS_MAX_EXTENTS];
  int nuid, ngid;
  uint8_t setgroups_deny;
} user_ns_t;

extern int g_max_userns; // user.max_user_namespaces

user_ns_t *userns_create(const struct process *creator);
user_ns_t *userns_get(user_ns_t *ns);
void userns_put(user_ns_t *ns);

// Traduccion. NULL = espacio inicial (identidad).
uint32_t userns_make_kuid(const user_ns_t *ns, uint32_t uid);   // USERNS_NONE si no esta mapeado
uint32_t userns_make_kgid(const user_ns_t *ns, uint32_t gid);
uint32_t userns_from_kuid(const user_ns_t *ns, uint32_t kuid);  // overflow (65534) si no esta
uint32_t userns_from_kgid(const user_ns_t *ns, uint32_t kgid);

// Vistas para el proceso actual (cabeceras de syscalls/procfs).
uint32_t cur_uid_view(const struct process *p, uint32_t kuid);
uint32_t cur_gid_view(const struct process *p, uint32_t kgid);
uint32_t cur_make_kuid(const struct process *p, uint32_t uid);
uint32_t cur_make_kgid(const struct process *p, uint32_t gid);

// /proc/PID/{uid_map,gid_map,setgroups}
int userns_map_read(const user_ns_t *ns, int gid, char *buf, size_t cap);
int userns_map_write(struct process *writer, user_ns_t *ns, int gid,
                     const char *buf, size_t len);
int userns_setgroups_write(struct process *writer, user_ns_t *ns, const char *buf,
                           size_t len);

// El proceso `p` tiene la capacidad dentro de su propio espacio de usuario.
int cap_in_ns(const struct process *p, int cap);
// `a` es el espacio inicial o ascendiente de `b` (o el mismo).
int userns_is_ancestor_or_same(const user_ns_t *a, const user_ns_t *b);

#endif
