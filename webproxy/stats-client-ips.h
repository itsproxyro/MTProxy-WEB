#ifndef MTPROXY_STATS_CLIENT_IPS_H
#define MTPROXY_STATS_CLIENT_IPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct client_ip_counts {
  size_t unique, two_way;
};

struct client_ip_port {
  uint16_t port;
  struct client_ip_counts clients;
};

struct client_ip_sample {
  bool available;
  time_t sampled_at;
  struct client_ip_counts total;
  size_t count;
  struct client_ip_port ports[];
};

/* Ports are unique and sorted numerically. */
void collect_client_ips(struct client_ip_sample *sample);

#endif
