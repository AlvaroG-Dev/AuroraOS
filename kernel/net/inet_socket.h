// kernel/net/inet_socket.h
//
// Wrapper VFS para exponer un socket_t como fd de proceso.

#ifndef KERNEL_NET_INET_SOCKET_H
#define KERNEL_NET_INET_SOCKET_H

#include "socket.h"
#include <stdbool.h>
#include <stdint.h>

struct process;
struct vfs_node;

// Crea un socket y lo mete en proc->fds[] con un vnode propio.
// Devuelve el fd (>=0) o un errno negativo.
// Los flags SOCK_CLOEXEC / SOCK_NONBLOCK del argumento `type` se
// aplican al fd y al socket respectivamente.
int64_t inet_socket_create(struct process *proc, int type, int protocol);

// Busca el socket_t asociado a un fd, o NULL si no es un socket.
struct socket *inet_socket_from_fd(struct process *proc, int fd);

// Envuelve un socket_t ya creado en un fd del proceso. Devuelve fd >= 0
// o errno negativo. Usado por socket_accept para exponer la conn hija.
int64_t inet_socket_wrap(struct process *proc, struct socket *s);

// send, recv y compañia. to_ip NULL = al par. -ENOTSOCK si el fd no es de red.
bool inet_node_is(const struct vfs_node *n);
int64_t inet_sys_send(struct process *proc, int fd, uiter_t *it, size_t len,
                      int flags, const uint32_t *to_ip, uint16_t to_port);
int64_t inet_sys_recv(struct process *proc, int fd, uiter_t *it, size_t len,
                      int flags, sock_rx_t *ri, uint8_t *ttl);
int64_t inet_sys_rwv(struct process *proc, int fd, uint64_t uiov, uint64_t cnt,
                     bool write);
int inet_sys_shutdown(struct process *proc, int fd, int how);

#endif
