// kernel/uiter.h
//
// De donde salen o a donde van los datos de un envio: los trozos (iovec) de un
// programa, o memoria del kernel. Los sockets copian con esto directamente entre el
// programa y sus mensajes.
#ifndef KERNEL_UITER_H
#define KERNEL_UITER_H

#include "heap.h"
#include "string.h"
#include "uaccess.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UIO_MAX 1024
#define UIO_FAST 8

struct u_iovec { // struct iovec de Linux
  uint64_t base;
  uint64_t len;
};

typedef struct {
  const struct u_iovec *iov;
  size_t cnt;
  size_t off; // ya usado del primero
  bool kern;
} uiter_t;

// Mueve n bytes entre `k` y el iterador, que avanza. 0 o -EFAULT.
static inline int uiter_copy(uiter_t *it, void *kbuf, size_t n, bool to_iter) {
  uint8_t *k = (uint8_t *)kbuf;
  while (n) {
    if (!it->cnt)
      return -EFAULT;
    size_t c = (size_t)it->iov->len - it->off;
    if (c > n)
      c = n;
    if (c) {
      void *p = (void *)(it->iov->base + it->off);
      if (it->kern)
        memcpy(to_iter ? p : k, to_iter ? k : p, c);
      else if ((to_iter ? copy_to_user(p, k, c) : copy_from_user(k, p, c)) < 0)
        return -EFAULT;
      k += c;
      n -= c;
      it->off += c;
    }
    if (it->off == it->iov->len) {
      it->iov++;
      it->cnt--;
      it->off = 0;
    }
  }
  return 0;
}

// Trae los trozos de un msghdr a `fast` (UIO_FAST) o, si no caben, al heap. *out
// queda a NULL si falla. Se suelta con uio_drop.
static inline int uio_load(uint64_t uiov, uint64_t cnt, struct u_iovec *fast,
                           struct u_iovec **out, size_t *total) {
  *out = NULL;
  *total = 0;
  if (cnt > UIO_MAX)
    return -EMSGSIZE;
  size_t sz = (size_t)cnt * sizeof(*fast);
  struct u_iovec *iov =
      cnt <= UIO_FAST ? fast : (struct u_iovec *)kmalloc_dirty(sz);
  if (!iov)
    return -ENOMEM;
  int rc = cnt && copy_from_user(iov, (void *)uiov, sz) < 0 ? -EFAULT : 0;
  for (size_t i = 0; rc == 0 && i < cnt; i++) {
    if (iov[i].len > 0x7ffff000ULL - *total)
      rc = -EINVAL;
    else if (iov[i].len && !access_ok((void *)iov[i].base, (size_t)iov[i].len))
      rc = -EFAULT;
    *total += (size_t)iov[i].len;
  }
  if (rc < 0) {
    if (iov != fast)
      kfree(iov);
    return rc;
  }
  *out = iov;
  return 0;
}

static inline void uio_drop(struct u_iovec *iov, const struct u_iovec *fast) {
  if (iov && iov != fast)
    kfree(iov);
}

#endif
