// kernel/userns.c — espacios de nombres de usuario (Plan_Seguridad S7).
#include "userns.h"
#include "heap.h"
#include "klog.h"
#include "process.h"
#include "string.h"
#include "uaccess.h"

int g_max_userns = 1024;
static int g_userns_count;
static uint32_t g_userns_next_id = 1;

user_ns_t *userns_create(const process_t *creator) {
  if (g_max_userns <= 0 || g_userns_count >= g_max_userns)
    return NULL;
  user_ns_t *ns = (user_ns_t *)kzalloc(sizeof(*ns));
  if (!ns)
    return NULL;
  ns->refs = 1;
  ns->parent = creator->userns ? userns_get(creator->userns) : NULL;
  ns->level = creator->userns ? creator->userns->level + 1 : 1;
  if (ns->level > 32) {
    userns_put(ns->parent);
    kfree(ns);
    return NULL;
  }
  ns->id = __atomic_fetch_add(&g_userns_next_id, 1, __ATOMIC_RELAXED);
  ns->owner_kuid = creator->euid;
  ns->owner_kgid = creator->egid;
  // Como Linux: un hijo hereda "setgroups deny". bubblewrap crea un segundo
  // userns y escribe su gid_map sin volver a denegarlo.
  ns->setgroups_deny = ns->parent ? ns->parent->setgroups_deny : 0;
  __atomic_add_fetch(&g_userns_count, 1, __ATOMIC_RELAXED);
  return ns;
}

user_ns_t *userns_get(user_ns_t *ns) {
  if (ns)
    __atomic_add_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL);
  return ns;
}

void userns_put(user_ns_t *ns) {
  while (ns) {
    user_ns_t *parent = ns->parent;
    if (__atomic_sub_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL) > 0)
      return;
    __atomic_sub_fetch(&g_userns_count, 1, __ATOMIC_RELAXED);
    kfree(ns);
    ns = parent;
  }
}

static uint32_t map_down(const user_ns_t *ns, int gid, uint32_t id) {
  int n = gid ? ns->ngid : ns->nuid;
  for (int i = 0; i < n; i++) {
    uint32_t first = gid ? ns->gid[i].first : ns->uid[i].first;
    uint32_t lower = gid ? ns->gid[i].lower : ns->uid[i].lower;
    uint32_t count = gid ? ns->gid[i].count : ns->uid[i].count;
    if (id >= first && id - first < count)
      return lower + (id - first);
  }
  return USERNS_NONE;
}

static uint32_t map_up(const user_ns_t *ns, int gid, uint32_t kid) {
  int n = gid ? ns->ngid : ns->nuid;
  for (int i = 0; i < n; i++) {
    uint32_t first = gid ? ns->gid[i].first : ns->uid[i].first;
    uint32_t lower = gid ? ns->gid[i].lower : ns->uid[i].lower;
    uint32_t count = gid ? ns->gid[i].count : ns->uid[i].count;
    if (kid >= lower && kid - lower < count)
      return first + (kid - lower);
  }
  return USERNS_NONE;
}

uint32_t userns_make_kuid(const user_ns_t *ns, uint32_t uid) {
  return ns ? map_down(ns, 0, uid) : uid;
}
uint32_t userns_make_kgid(const user_ns_t *ns, uint32_t gid) {
  return ns ? map_down(ns, 1, gid) : gid;
}
uint32_t userns_from_kuid(const user_ns_t *ns, uint32_t kuid) {
  if (!ns)
    return kuid;
  uint32_t r = map_up(ns, 0, kuid);
  return r == USERNS_NONE ? USERNS_OVERFLOW_ID : r;
}
uint32_t userns_from_kgid(const user_ns_t *ns, uint32_t kgid) {
  if (!ns)
    return kgid;
  uint32_t r = map_up(ns, 1, kgid);
  return r == USERNS_NONE ? USERNS_OVERFLOW_ID : r;
}

uint32_t cur_uid_view(const process_t *p, uint32_t kuid) {
  return p ? userns_from_kuid(p->userns, kuid) : kuid;
}
uint32_t cur_gid_view(const process_t *p, uint32_t kgid) {
  return p ? userns_from_kgid(p->userns, kgid) : kgid;
}
uint32_t cur_make_kuid(const process_t *p, uint32_t uid) {
  return p ? userns_make_kuid(p->userns, uid) : uid;
}
uint32_t cur_make_kgid(const process_t *p, uint32_t gid) {
  return p ? userns_make_kgid(p->userns, gid) : gid;
}

int cap_in_ns(const process_t *p, int cap) {
  return p && ((p->cap_eff >> cap) & 1);
}

int userns_is_ancestor_or_same(const user_ns_t *a, const user_ns_t *b) {
  if (!a)
    return 1; // el inicial es ascendiente de todos
  for (; b; b = b->parent)
    if (b == a)
      return 1;
  return 0;
}

// ---------------------------------------------------------------------------
// /proc/PID/uid_map y gid_map
// ---------------------------------------------------------------------------
int userns_map_read(const user_ns_t *ns, int gid, char *buf, size_t cap) {
  size_t o = 0;
  if (!ns) {
    // Espacio inicial: identidad completa.
    return snprintf(buf, cap, "         0          0 4294967295\n");
  }
  int n = gid ? ns->ngid : ns->nuid;
  for (int i = 0; i < n && o + 40 < cap; i++) {
    uint32_t first = gid ? ns->gid[i].first : ns->uid[i].first;
    uint32_t lower = gid ? ns->gid[i].lower : ns->uid[i].lower;
    uint32_t count = gid ? ns->gid[i].count : ns->uid[i].count;
    // Linux muestra "lower" en el espacio del lector; aqui, el id del kernel
    // reducido al espacio padre si lo hay.
    uint32_t shown = lower;
    if (ns->parent) {
      uint32_t up = map_up(ns->parent, gid, lower);
      if (up != USERNS_NONE)
        shown = up;
    }
    o += (size_t)snprintf(buf + o, cap - o, "%10u %10u %10u\n", first, shown,
                          count);
  }
  return (int)o;
}

static int parse_u32(const char **s, const char *end, uint32_t *out) {
  while (*s < end && (**s == ' ' || **s == '\t'))
    (*s)++;
  if (*s >= end || **s < '0' || **s > '9')
    return -1;
  uint64_t v = 0;
  while (*s < end && **s >= '0' && **s <= '9') {
    v = v * 10 + (uint64_t)(**s - '0');
    if (v > 0xFFFFFFFFull)
      return -1;
    (*s)++;
  }
  *out = (uint32_t)v;
  return 0;
}

// Escribe el mapa (una sola vez). Reglas de Linux (simplificadas):
//  - hasta 5 extensiones, sin solaparse;
//  - el que escribe debe tener CAP_SETUID/CAP_SETGID dentro del espacio;
//  - sin privilegio en el espacio padre, solo un mapa de 1 id que sea el
//    uid/gid efectivo del que escribe; para gid_map hace falta antes
//    "setgroups deny".
int userns_map_write(process_t *w, user_ns_t *ns, int gid, const char *buf,
                     size_t len) {
  if (!ns)
    return -EPERM; // el espacio inicial no se toca
  if ((gid ? ns->ngid : ns->nuid) != 0)
    return -EPERM; // ya escrito
  int need = gid ? CAP_SETGID : CAP_SETUID;
  // El que escribe: el propio espacio (con caps) o su padre (con caps en el).
  int in_ns = w->userns == ns && cap_in_ns(w, need);
  int in_parent = w->userns == ns->parent && cap_in_ns(w, need);
  if (!in_ns && !in_parent)
    return -EPERM;
  if (len == 0 || len > 4096)
    return -EINVAL;

  uint32_t first[USERNS_MAX_EXTENTS], lower[USERNS_MAX_EXTENTS],
      count[USERNS_MAX_EXTENTS];
  int n = 0;
  const char *s = buf, *end = buf + len;
  while (s < end) {
    while (s < end && (*s == '\n' || *s == ' '))
      s++;
    if (s >= end)
      break;
    if (n >= USERNS_MAX_EXTENTS)
      return -EINVAL;
    if (parse_u32(&s, end, &first[n]) || parse_u32(&s, end, &lower[n]) ||
        parse_u32(&s, end, &count[n]))
      return -EINVAL;
    if (count[n] == 0 || first[n] + count[n] < first[n] ||
        lower[n] + count[n] < lower[n])
      return -EINVAL;
    n++;
  }
  if (n == 0)
    return -EINVAL;
  // Sin solapes (ni arriba ni abajo).
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++) {
      if (first[i] < first[j] + count[j] && first[j] < first[i] + count[i])
        return -EINVAL;
      if (lower[i] < lower[j] + count[j] && lower[j] < lower[i] + count[i])
        return -EINVAL;
    }

  // "lower" esta en el espacio del padre: convertirlo a ids del kernel.
  uint32_t klow[USERNS_MAX_EXTENTS];
  for (int i = 0; i < n; i++) {
    for (uint32_t k = 0; k < count[i]; k += (count[i] > 1 ? count[i] - 1 : 1)) {
      uint32_t v = gid ? userns_make_kgid(ns->parent, lower[i] + k)
                       : userns_make_kuid(ns->parent, lower[i] + k);
      if (v == USERNS_NONE)
        return -EPERM; // el padre no tiene ese id
      if (k == 0)
        klow[i] = v;
    }
  }

  // Privilegio para mapear mas de "si mismo".
  int privileged = w->userns == ns->parent && cap_in_ns(w, need) &&
                   (ns->parent ? 1 : cap_raised(w, need));
  if (!privileged) {
    uint32_t self = gid ? ns->owner_kgid : ns->owner_kuid;
    uint32_t wself = gid ? w->egid : w->euid;
    if (n != 1 || count[0] != 1 || klow[0] != self || wself != self)
      return -EPERM;
    if (gid && !ns->setgroups_deny)
      return -EPERM;
  }

  for (int i = 0; i < n; i++) {
    if (gid) {
      ns->gid[i].first = first[i];
      ns->gid[i].lower = klow[i];
      ns->gid[i].count = count[i];
    } else {
      ns->uid[i].first = first[i];
      ns->uid[i].lower = klow[i];
      ns->uid[i].count = count[i];
    }
  }
  if (gid)
    ns->ngid = n;
  else
    ns->nuid = n;
  return 0;
}

int userns_setgroups_write(process_t *w, user_ns_t *ns, const char *buf,
                           size_t len) {
  if (!ns)
    return -EPERM;
  if (ns->ngid != 0)
    return -EPERM; // ya hay gid_map
  if (w->userns != ns && w->userns != ns->parent)
    return -EPERM;
  if (len >= 4 && !memcmp(buf, "deny", 4)) {
    ns->setgroups_deny = 1;
    return 0;
  }
  if (len >= 5 && !memcmp(buf, "allow", 5)) {
    if (ns->parent && ns->parent->setgroups_deny)
      return -EPERM; // no se puede reactivar lo que denego el padre
    ns->setgroups_deny = 0;
    return 0;
  }
  return -EINVAL;
}
