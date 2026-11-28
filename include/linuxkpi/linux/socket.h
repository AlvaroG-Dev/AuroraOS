#ifndef _LKPI_LINUX_SOCKET_H
#define _LKPI_LINUX_SOCKET_H
#include <linux/types.h>
typedef int __kernel_clockid_t;
struct sockaddr { unsigned short sa_family; char sa_data[14]; };
struct sockaddr_storage { unsigned short ss_family; char __data[126]; };
#ifndef AF_UNSPEC
#define AF_UNSPEC 0
#endif
#define SIOCGMIIPHY 0x8947
#define SIOCGMIIREG 0x8948
#define SIOCSMIIREG 0x8949
#define SIOCSHWTSTAMP 0x89b0
#define SIOCGHWTSTAMP 0x89b1
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x40
#endif
#endif
