// NETLINK_ROUTE minimo (getifaddrs, if_nameindex, if_nametoindex) que usan
// glibc y el nsiproxy de Wine (iphlpapi). Uso: estatico glibc, boot-test.
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
  int fallos = 0;
  int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  struct sockaddr_nl sa = {.nl_family = AF_NETLINK, .nl_groups = 0x51};
  if (s < 0 || bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
    printf("NLR FALLA socket/bind route\n");
    fallos++;
  }
  if (s >= 0)
    close(s);
  struct if_nameindex *ni = if_nameindex();
  if (!ni) {
    printf("NLR FALLA if_nameindex\n");
    fallos++;
  } else {
    for (struct if_nameindex *p = ni; p->if_index; p++) {
      unsigned idx = if_nametoindex(p->if_name);
      char nm[IF_NAMESIZE] = "";
      if_indextoname(p->if_index, nm);
      printf("NLR if %u %s nametoindex=%u indextoname=%s\n", p->if_index,
             p->if_name, idx, nm);
      if (idx != p->if_index || strcmp(nm, p->if_name)) {
        printf("NLR FALLA indices de %s\n", p->if_name);
        fallos++;
      }
    }
    if (!ni[0].if_index) {
      printf("NLR FALLA sin interfaces\n");
      fallos++;
    }
    if_freenameindex(ni);
  }
  struct ifaddrs *ia;
  if (getifaddrs(&ia) < 0) {
    printf("NLR FALLA getifaddrs\n");
    fallos++;
  } else {
    int v4 = 0;
    for (struct ifaddrs *p = ia; p; p = p->ifa_next) {
      if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET) {
        char b[32];
        inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, b,
                  sizeof(b));
        printf("NLR addr %s %s\n", p->ifa_name, b);
        v4++;
      } else {
        printf("NLR link %s fam=%d\n", p->ifa_name,
               p->ifa_addr ? p->ifa_addr->sa_family : -1);
      }
    }
    if (!v4) {
      printf("NLR FALLA getifaddrs sin IPv4\n");
      fallos++;
    }
    freeifaddrs(ia);
  }
  printf("NLR %d fallos\nNLR-DONE\n", fallos);
  return fallos != 0;
}
