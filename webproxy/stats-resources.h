#ifndef STATS_RESOURCES_H
#define STATS_RESOURCES_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

enum { RESOURCE_MAX_WORKERS = 256 };

struct process_resources {
  int pid;
  uint64_t rss, pss, open_fds, nofile_soft, nofile_hard;
};

struct proxy_resources {
  size_t workers;
  uint64_t generation;
  struct process_resources supervisor, stats, worker[RESOURCE_MAX_WORKERS];
};

struct resource_sample {
  time_t sampled_at;
  double memory_some_avg10, memory_full_avg10;
  uint64_t system_file_handles, system_file_max;
  size_t count;
  struct proxy_resources groups[];
};

void collect_resources(struct resource_sample *sample);
void write_resource_system(FILE *out, const struct resource_sample *sample);
void write_resource_group(FILE *out, const struct proxy_resources *group);

#endif
