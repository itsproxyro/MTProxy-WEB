#ifndef MTPROXY_STATS_DISCOVERY_H
#define MTPROXY_STATS_DISCOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NATIVE_CLIENT_PORTS 128

struct native_proxy {
  int pid;
  uint16_t stats_first, stats_last;
  uint16_t client_ports[NATIVE_CLIENT_PORTS];
  size_t client_port_count;
};

bool discover_native_proxies(struct native_proxy **proxies, size_t *count);
int native_proxy_parent(int pid);
enum { STATS_IPV4 = 1, STATS_IPV6 = 2 };
bool read_loopback_listeners(unsigned char ports[65536]);

#endif
