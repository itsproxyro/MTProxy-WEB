#include "stats-client-ips.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/random.h>
#include <unistd.h>

enum { TCP_STATE_ESTABLISHED = 1, DIAG_TIMEOUT_SECONDS = 15 };

struct client_ip {
  unsigned char address[16];
  uint16_t port;
  bool two_way, any_two_way;
};

struct client_ip_list {
  struct client_ip *rows;
  uint32_t *slots;
  size_t count, row_capacity, slot_capacity;
  uint64_t seed;
  bool by_port;
};

static uint64_t hash_address(const struct client_ip_list *list, const struct client_ip *key) {
  uint64_t first, second;
  memcpy(&first, key->address, sizeof(first));
  memcpy(&second, key->address + sizeof(first), sizeof(second));
  uint64_t value = first ^ (second * UINT64_C(0x9e3779b97f4a7c15)) ^ list->seed;
  if (list->by_port) value ^= key->port * UINT64_C(0xd6e8feb86659fd93);
  value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

static size_t find_slot(const struct client_ip_list *list, const struct client_ip *key) {
  size_t mask = list->slot_capacity - 1;
  size_t slot = hash_address(list, key) & mask;
  while (list->slots[slot]) {
    const struct client_ip *row = &list->rows[list->slots[slot] - 1];
    if ((!list->by_port || row->port == key->port) && !memcmp(row->address, key->address, sizeof(key->address))) break;
    slot = (slot + 1) & mask;
  }
  return slot;
}

static bool grow_index(struct client_ip_list *list) {
  if (list->slot_capacity > SIZE_MAX / 2 / sizeof(*list->slots)) return false;
  size_t capacity = list->slot_capacity ? list->slot_capacity * 2 : 256;
  uint32_t *slots = calloc(capacity, sizeof(*slots));
  if (!slots) return false;
  free(list->slots);
  list->slots = slots;
  list->slot_capacity = capacity;
  for (size_t i = 0; i < list->count; i++) {
    slots[find_slot(list, &list->rows[i])] = (uint32_t) (i + 1);
  }
  return true;
}

static struct client_ip *find_or_insert(struct client_ip_list *list, const struct client_ip *key) {
  if (!list->slot_capacity && !grow_index(list)) return NULL;
  size_t slot = find_slot(list, key);
  if (list->slots[slot]) return &list->rows[list->slots[slot] - 1];
  if (list->count >= UINT32_MAX) return NULL;
  if (list->count >= list->slot_capacity - list->slot_capacity / 4) {
    if (!grow_index(list)) return NULL;
    slot = find_slot(list, key);
  }
  if (list->count == list->row_capacity) {
    if (list->row_capacity > SIZE_MAX / 2 / sizeof(*list->rows)) return NULL;
    size_t capacity = list->row_capacity ? list->row_capacity * 2 : 128;
    struct client_ip *rows = realloc(list->rows, capacity * sizeof(*rows));
    if (!rows) return NULL;
    list->rows = rows;
    list->row_capacity = capacity;
  }
  struct client_ip *row = &list->rows[list->count++];
  *row = *key;
  list->slots[slot] = (uint32_t) list->count;
  return row;
}

static bool insert_row(struct client_ip_list *addresses, struct client_ip_list *additional_ports,
                       const struct client_ip *key) {
  struct client_ip *primary = find_or_insert(addresses, key);
  if (!primary) return false;
  primary->any_two_way |= key->two_way;
  if (primary->port != key->port) {
    primary = find_or_insert(additional_ports, key);
    if (!primary) return false;
  }
  primary->two_way |= key->two_way;
  return true;
}

static size_t port_index(const struct client_ip_sample *sample, uint16_t port) {
  size_t low = 0, high = sample->count;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (sample->ports[mid].port < port) low = mid + 1;
    else high = mid;
  }
  return low < sample->count && sample->ports[low].port == port ? low : sample->count;
}

static bool add_socket(struct client_ip_list *list, struct client_ip_list *additional_ports,
                       const struct client_ip_sample *sample,
                       const struct nlmsghdr *message, unsigned family) {
  if (message->nlmsg_len < NLMSG_LENGTH(sizeof(struct inet_diag_msg))) return false;
  const struct inet_diag_msg *socket_info = NLMSG_DATA(message);
  if (socket_info->idiag_family != family || socket_info->idiag_state != TCP_STATE_ESTABLISHED) return false;
  uint16_t port = ntohs(socket_info->id.idiag_sport);
  size_t index = port_index(sample, port);
  if (index == sample->count) return true;

  int left = (int) message->nlmsg_len - NLMSG_LENGTH(sizeof(*socket_info));
  const struct rtattr *attr = (const void *) ((const char *) socket_info + NLMSG_ALIGN(sizeof(*socket_info)));
  bool have_tcp_info = false, two_way = false;
  for (; RTA_OK(attr, left); attr = RTA_NEXT(attr, left)) {
    if (attr->rta_type != INET_DIAG_INFO) continue;
    const size_t required = offsetof(struct tcp_info, tcpi_bytes_received) + sizeof(uint64_t);
    if (RTA_PAYLOAD(attr) < required) return false;
    const char *payload = RTA_DATA(attr);
    uint64_t received, acked;
    memcpy(&received, payload + offsetof(struct tcp_info, tcpi_bytes_received), sizeof(received));
    memcpy(&acked, payload + offsetof(struct tcp_info, tcpi_bytes_acked), sizeof(acked));
    have_tcp_info = true;
    two_way = received > 0 && acked > 1;
    break;
  }
  if (!have_tcp_info) return false;

  struct client_ip row = {.port = port, .two_way = two_way};
  if (family == AF_INET) {
    row.address[10] = row.address[11] = 0xff;
    memcpy(row.address + 12, socket_info->id.idiag_dst, 4);
  } else {
    memcpy(row.address, socket_info->id.idiag_dst, sizeof(row.address));
  }
  return insert_row(list, additional_ports, &row);
}

static bool family_unavailable(unsigned family, int error) {
  return family == AF_INET6 && (error == -EAFNOSUPPORT || error == -ENOENT);
}

static bool read_dump(int fd, unsigned family, struct client_ip_sample *sample,
                      struct client_ip_list *list, struct client_ip_list *additional_ports) {
  const struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
  const struct {
    struct nlmsghdr header;
    struct inet_diag_req_v2 query;
  } request = {
    .header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct inet_diag_req_v2)), .nlmsg_type = SOCK_DIAG_BY_FAMILY,
               .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = family},
    .query = {.sdiag_family = family, .sdiag_protocol = IPPROTO_TCP,
              .idiag_ext = 1 << (INET_DIAG_INFO - 1), .idiag_states = 1 << TCP_STATE_ESTABLISHED},
  };
  if (sendto(fd, &request, request.header.nlmsg_len, 0, (const void *) &kernel, sizeof(kernel)) !=
      (ssize_t) request.header.nlmsg_len) return false;

  struct timespec started, now;
  if (clock_gettime(CLOCK_MONOTONIC, &started)) return false;
  union { struct nlmsghdr alignment; unsigned char data[65536]; } buffer;
  while (!clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec - started.tv_sec < DIAG_TIMEOUT_SECONDS) {
    struct sockaddr_nl sender = {0};
    struct iovec iov = {.iov_base = buffer.data, .iov_len = sizeof(buffer.data)};
    struct msghdr received = {.msg_name = &sender, .msg_namelen = sizeof(sender), .msg_iov = &iov, .msg_iovlen = 1};
    ssize_t bytes = recvmsg(fd, &received, 0);
    if (bytes < 0 && errno == EINTR) continue;
    if (bytes <= 0 || sender.nl_pid || (received.msg_flags & MSG_TRUNC)) return false;
    int left = (int) bytes;
    for (const struct nlmsghdr *msg = (const void *) buffer.data; NLMSG_OK(msg, left); msg = NLMSG_NEXT(msg, left)) {
      if (msg->nlmsg_seq != family || (msg->nlmsg_flags & NLM_F_DUMP_INTR)) return false;
      if (msg->nlmsg_type == NLMSG_DONE) {
        int error = 0;
        if (msg->nlmsg_len >= NLMSG_LENGTH(sizeof(error))) memcpy(&error, NLMSG_DATA(msg), sizeof(error));
        return error == 0 || family_unavailable(family, error);
      }
      if (msg->nlmsg_type == NLMSG_ERROR) {
        const struct nlmsgerr *error = NLMSG_DATA(msg);
        return msg->nlmsg_len >= NLMSG_LENGTH(sizeof(*error)) && family_unavailable(family, error->error);
      }
      if (msg->nlmsg_type != SOCK_DIAG_BY_FAMILY || !add_socket(list, additional_ports, sample, msg, family)) return false;
    }
    if (left) return false;
  }
  return false;
}

static void count_rows(struct client_ip_sample *sample, const struct client_ip_list *list) {
  for (size_t i = 0; i < list->count; i++) {
    const struct client_ip *row = &list->rows[i];
    size_t port = port_index(sample, row->port);
    sample->ports[port].clients.unique++;
    sample->ports[port].clients.two_way += row->two_way;
    if (!list->by_port) {
      sample->total.unique++;
      sample->total.two_way += row->any_two_way;
    }
  }
}

void collect_client_ips(struct client_ip_sample *sample) {
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
  if (fd < 0) return;
  struct timeval timeout = {.tv_sec = 2};
  struct client_ip_list list = {0};
  struct client_ip_list additional_ports = {.by_port = true};
  bool seeded = getrandom(&list.seed, sizeof(list.seed), GRND_NONBLOCK) == sizeof(list.seed);
  additional_ports.seed = list.seed;
  if (seeded &&
      !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
      read_dump(fd, AF_INET, sample, &list, &additional_ports) &&
      read_dump(fd, AF_INET6, sample, &list, &additional_ports)) {
    count_rows(sample, &list);
    count_rows(sample, &additional_ports);
    sample->sampled_at = time(NULL);
    sample->available = true;
  }
  free(list.rows);
  free(list.slots);
  free(additional_ports.rows);
  free(additional_ports.slots);
  close(fd);
}
