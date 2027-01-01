// Netlink con MSG_PEEK|MSG_TRUNC, como GNetworkMonitor de GLib: mirar el
// tamano del siguiente mensaje no lo consume (si no, flatpak-portal se colgaba).
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define OK(c, n) (printf("NLPEEK %s %s\n", (c) ? "ok  " : "FAIL", n), fails += !(c))

int main(void) {
  int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  struct {
    struct nlmsghdr h;
    struct rtgenmsg g;
  } rq = {{sizeof(rq), RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 1, 0}, {AF_UNSPEC}};
  OK(send(s, &rq, sizeof(rq), 0) == sizeof(rq), "peticion");
  struct msghdr mh = {0};
  ssize_t n = recvmsg(s, &mh, MSG_PEEK | MSG_TRUNC);
  OK(n >= (ssize_t)sizeof(struct nlmsghdr), "mirar da el tamano real");
  char buf[16384];
  ssize_t m = recv(s, buf, sizeof(buf), MSG_PEEK);
  OK(m == n, "mirar otra vez da el mismo mensaje");
  m = recv(s, buf, sizeof(buf), 0);
  OK(m == n, "y leerlo tambien");
  int done = 0;
  for (int i = 0; i < 64 && !done && m > 0; i++) {
    int len = (int)m;
    for (struct nlmsghdr *h = (void *)buf; NLMSG_OK(h, len); h = NLMSG_NEXT(h, len))
      done |= h->nlmsg_type == NLMSG_DONE;
    if (!done)
      m = recv(s, buf, sizeof(buf), MSG_DONTWAIT);
  }
  OK(done, "llega NLMSG_DONE");
  close(s);
  printf("NLPEEK-TEST: %d fallos\n", fails);
  return fails != 0;
}
