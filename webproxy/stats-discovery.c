#include "stats-discovery.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static FILE *open_proc(int pid, const char *name) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
  return fopen(path, "re");
}

int native_proxy_parent(int pid) {
  FILE *file = open_proc(pid, "stat");
  if (!file) return -1;
  char line[1024];
  char *end = fgets(line, sizeof(line), file) ? strrchr(line, ')') : NULL;
  const char *name = end ? strchr(line, '(') : NULL;
  const char comm[] = "(mtproto-proxy)";
  char state;
  int parent;
  bool proxy = name && (size_t) (end - name + 1) == sizeof(comm) - 1 &&
               !memcmp(name, comm, sizeof(comm) - 1) &&
               sscanf(end + 1, " %c %d", &state, &parent) == 2 && state != 'Z';
  fclose(file);
  return proxy ? parent : -1;
}

static bool web_service(int pid) {
  FILE *file = open_proc(pid, "cgroup");
  if (!file) return false;
  static const char unit[] = "/mtproxy-web-backend.service";
  char line[512];
  bool web = false;
  while (fgets(line, sizeof(line), file)) {
    const char *name = strstr(line, unit);
    if (name && strchr("/\n", name[sizeof(unit) - 1])) {
      web = true;
      break;
    }
  }
  fclose(file);
  return web;
}

static uint16_t port_number(const char *text, const char **end) {
  unsigned value = 0;
  if (*text < '0' || *text > '9') return 0;
  while (*text >= '0' && *text <= '9') {
    value = value * 10 + (unsigned) (*text++ - '0');
    if (value > UINT16_MAX) return 0;
  }
  *end = text;
  return (uint16_t) value;
}

static void stats_ports(struct native_proxy *proxy, const char *text) {
  const char *end = text;
  uint16_t first = port_number(text, &end), last = first;
  if (first && *end == ':') last = port_number(end + 1, &end);
  bool fixed = proxy->stats_first && proxy->stats_first == proxy->stats_last;
  if (first && last >= first && !*end && (first == last || !fixed)) {
    proxy->stats_first = first;
    proxy->stats_last = last;
  }
}

static void client_ports(struct native_proxy *proxy, const char *text) {
  while (*text && proxy->client_port_count < NATIVE_CLIENT_PORTS) {
    const char *end;
    uint16_t port = port_number(text, &end);
    if (!port || (*end && *end != ',')) break;
    bool present = false;
    for (size_t i = 0; i < proxy->client_port_count; i++) {
      if (proxy->client_ports[i] == port) present = true;
    }
    if (!present) proxy->client_ports[proxy->client_port_count++] = port;
    text = *end ? end + 1 : end;
  }
}

static bool read_arguments(struct native_proxy *proxy) {
  FILE *file = open_proc(proxy->pid, "cmdline");
  if (!file) return false;
  char *arg = NULL;
  size_t size = 0;
  bool http = false, tcp = true;
  char option = 0;
  if (getdelim(&arg, &size, '\0', file) < 0 ||
      !strcmp(arg, "/opt/mtproxy-web/bin/mtproto-proxy")) goto done;
  while (getdelim(&arg, &size, '\0', file) >= 0) {
    const char *value = arg;
    if (!option) {
      if (!strcmp(arg, "--")) break;
      if (!strcmp(arg, "--http-stats")) http = true;
      else if (!strcmp(arg, "--disable-tcp")) tcp = false;
      else if (!strncmp(arg, "--port=", 7)) stats_ports(proxy, arg + 7);
      else if (!strncmp(arg, "--http-ports=", 13)) client_ports(proxy, arg + 13);
      else if (!strcmp(arg, "--port") || !strcmp(arg, "--http-ports")) {
        option = arg[2] == 'p' ? 'p' : 'H';
      } else if (arg[0] == '-' && arg[1] != '-' && arg[1]) {
        /* Short flags may be grouped, for example -6p8888. */
        while (*++value == '6') {}
        if (*value && strchr("pHbcSulPMDCWT", *value)) {
          option = *value++;
          if (!*value) continue;
          if (option == 'p') stats_ports(proxy, value);
          if (option == 'H') client_ports(proxy, value);
          option = 0;
        }
      }
      continue;
    }
    if (option == 'p') stats_ports(proxy, value);
    if (option == 'H') client_ports(proxy, value);
    option = 0;
  }
done:
  if (arg) explicit_bzero(arg, size);
  free(arg);
  fclose(file);
  if (!http || !tcp) proxy->stats_first = proxy->stats_last = 0;
  return proxy->client_port_count > 0 || proxy->stats_first > 0;
}

static int compare_proxies(const void *left, const void *right) {
  const struct native_proxy *a = left, *b = right;
  unsigned port_a = a->client_port_count ? a->client_ports[0] : a->stats_first;
  unsigned port_b = b->client_port_count ? b->client_ports[0] : b->stats_first;
  if (port_a != port_b) return port_a < port_b ? -1 : 1;
  return (a->pid > b->pid) - (a->pid < b->pid);
}

bool discover_native_proxies(struct native_proxy **proxies, size_t *count) {
  DIR *proc = opendir("/proc");
  if (!proc) return false;
  size_t capacity = 0;
  bool ok = true;
  struct dirent *entry;
  while ((entry = readdir(proc))) {
    if (!isdigit((unsigned char) entry->d_name[0])) continue;
    char *end;
    errno = 0;
    long number = strtol(entry->d_name, &end, 10);
    if (*end || errno || number <= 0 || number > INT_MAX) continue;
    struct native_proxy proxy = {.pid = (int) number};
    int parent = native_proxy_parent(proxy.pid);
    /* A worker and the stats child share their supervisor's arguments. */
    if (parent < 0 || (parent > 0 && native_proxy_parent(parent) >= 0) ||
        web_service(proxy.pid) || !read_arguments(&proxy)) continue;
    if (*count == capacity) {
      size_t next = capacity ? capacity * 2 : 8;
      struct native_proxy *list = reallocarray(*proxies, next, sizeof(**proxies));
      if (!list) {
        ok = false;
        break;
      }
      *proxies = list;
      capacity = next;
    }
    (*proxies)[(*count)++] = proxy;
  }
  closedir(proc);
  if (*count > 1) qsort(*proxies, *count, sizeof(**proxies), compare_proxies);
  return ok;
}

static bool read_listener_file(const char *path, unsigned char family, unsigned char ports[65536]) {
  FILE *file = fopen(path, "re");
  if (!file) return false;
  char line[256];
  while (fgets(line, sizeof(line), file)) {
    char address[33];
    unsigned port, state;
    if (sscanf(line, "%*d: %32[0-9A-Fa-f]:%4x %*s %2x", address, &port, &state) != 3 || state != 0x0a) continue;
    if (family == STATS_IPV4) {
      unsigned local;
      if (sscanf(address, "%8x", &local) == 1 && local == htonl(INADDR_LOOPBACK)) ports[port] |= family;
    } else {
      struct in6_addr local;
      uint32_t words[4];
      if (sscanf(address, "%8x%8x%8x%8x", &words[0], &words[1], &words[2], &words[3]) != 4) continue;
      memcpy(&local, words, sizeof(local));
      if (IN6_IS_ADDR_LOOPBACK(&local)) ports[port] |= family;
      if (IN6_IS_ADDR_V4MAPPED(&local) && words[3] == htonl(INADDR_LOOPBACK)) ports[port] |= STATS_IPV4;
    }
  }
  bool ok = !ferror(file);
  fclose(file);
  return ok;
}

// Request only listening sockets. A /proc/net/tcp scan also walks every established connection.
static bool read_listener_dump(int fd, int family, unsigned char ports[65536]) {
  const struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
  const struct {
    struct nlmsghdr header;
    struct inet_diag_req_v2 query;
  } request = {
    .header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct inet_diag_req_v2)), .nlmsg_type = SOCK_DIAG_BY_FAMILY,
               .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = (unsigned) family},
    .query = {.sdiag_family = family, .sdiag_protocol = IPPROTO_TCP, .idiag_states = 1U << TCP_LISTEN},
  };
  if (sendto(fd, &request, request.header.nlmsg_len, 0, (const void *) &kernel, sizeof(kernel)) !=
      (ssize_t) request.header.nlmsg_len) return false;

  union { struct nlmsghdr alignment; unsigned char data[32768]; } buffer;
  for (;;) {
    struct sockaddr_nl sender = {0};
    struct iovec iov = {.iov_base = buffer.data, .iov_len = sizeof(buffer.data)};
    struct msghdr received = {.msg_name = &sender, .msg_namelen = sizeof(sender), .msg_iov = &iov, .msg_iovlen = 1};
    ssize_t length = recvmsg(fd, &received, 0);
    if (length <= 0 || sender.nl_pid || (received.msg_flags & MSG_TRUNC)) return false;
    int remaining = (int) length;
    for (const struct nlmsghdr *msg = (const void *) buffer.data; NLMSG_OK(msg, remaining); msg = NLMSG_NEXT(msg, remaining)) {
      if (msg->nlmsg_seq != (unsigned) family || (msg->nlmsg_flags & NLM_F_DUMP_INTR)) return false;
      if (msg->nlmsg_type == NLMSG_DONE) {
        int error = 0;
        if (msg->nlmsg_len >= NLMSG_LENGTH(sizeof(error))) memcpy(&error, NLMSG_DATA(msg), sizeof(error));
        return error == 0;
      }
      if (msg->nlmsg_type != SOCK_DIAG_BY_FAMILY || msg->nlmsg_len < NLMSG_LENGTH(sizeof(struct inet_diag_msg))) return false;
      const struct inet_diag_msg *info = NLMSG_DATA(msg);
      if (info->idiag_family != family || info->idiag_state != TCP_LISTEN) continue;
      unsigned port = ntohs(info->id.idiag_sport);
      if (family == AF_INET) {
        if (info->id.idiag_src[0] == htonl(INADDR_LOOPBACK)) ports[port] |= STATS_IPV4;
      } else {
        struct in6_addr local;
        memcpy(&local, info->id.idiag_src, sizeof(local));
        if (IN6_IS_ADDR_LOOPBACK(&local)) ports[port] |= STATS_IPV6;
        if (IN6_IS_ADDR_V4MAPPED(&local) && info->id.idiag_src[3] == htonl(INADDR_LOOPBACK)) ports[port] |= STATS_IPV4;
      }
    }
    if (remaining) return false;
  }
}

bool read_loopback_listeners(unsigned char ports[65536]) {
  bool ipv4 = false, ipv6 = false;
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
  if (fd >= 0) {
    const struct timeval timeout = {.tv_usec = 100000};
    if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
      ipv4 = read_listener_dump(fd, AF_INET, ports);
      if (ipv4) ipv6 = read_listener_dump(fd, AF_INET6, ports);
    }
    close(fd);
  }
  if (!ipv4) ipv4 = read_listener_file("/proc/net/tcp", STATS_IPV4, ports);
  if (!ipv6) ipv6 = read_listener_file("/proc/net/tcp6", STATS_IPV6, ports);
  return ipv4 || ipv6;
}
