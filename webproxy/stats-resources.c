#include "stats-resources.h"
#include "stats-discovery.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UNAVAILABLE UINT64_MAX

static FILE *open_proc_file(int pid_fd, const char *name) {
  int fd = openat(pid_fd, name, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  FILE *file = fdopen(fd, "r");
  if (!file) close(fd);
  return file;
}

static uint64_t parse_limit(const char *value) {
  char *end;
  if (*value < '0' || *value > '9') return UNAVAILABLE;
  errno = 0;
  uint64_t result = strtoull(value, &end, 10);
  return errno || *end ? UNAVAILABLE : result;
}

static void collect_process(struct process_resources *process, int expected_parent) {
  int pid = process->pid;
  process->rss = process->pss = process->open_fds = process->nofile_soft = process->nofile_hard = UNAVAILABLE;
  if (pid <= 0) return;

  char path[64];
  snprintf(path, sizeof(path), "/proc/%d", pid);
  int pid_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (pid_fd < 0) return;
  int parent = native_proxy_parent(pid);
  if (parent < 0 || (expected_parent && parent != expected_parent)) {
    close(pid_fd);
    return;
  }

  char line[256];
  FILE *file = open_proc_file(pid_fd, "smaps_rollup");
  if (file) {
    while (fgets(line, sizeof(line), file)) {
      uint64_t kb;
      if (sscanf(line, "Rss: %" SCNu64 " kB", &kb) == 1 && kb <= UINT64_MAX / 1024) {
        process->rss = kb * 1024;
      } else if (sscanf(line, "Pss: %" SCNu64 " kB", &kb) == 1 && kb <= UINT64_MAX / 1024) {
        process->pss = kb * 1024;
      }
    }
    fclose(file);
  }
  if (process->rss == UNAVAILABLE && (file = open_proc_file(pid_fd, "statm"))) {
    uint64_t size, rss;
    long page = sysconf(_SC_PAGESIZE);
    if (page > 0 && fscanf(file, "%" SCNu64 " %" SCNu64, &size, &rss) == 2 &&
        rss <= UINT64_MAX / (unsigned long) page) {
      process->rss = rss * (unsigned long) page;
    }
    fclose(file);
  }
  if ((file = open_proc_file(pid_fd, "limits"))) {
    while (fgets(line, sizeof(line), file)) {
      char soft[32], hard[32];
      if (sscanf(line, "Max open files %31s %31s", soft, hard) == 2) {
        process->nofile_soft = parse_limit(soft);
        process->nofile_hard = parse_limit(hard);
        break;
      }
    }
    fclose(file);
  }

  int fd = openat(pid_fd, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd >= 0) {
    DIR *entries = fdopendir(fd);
    if (!entries) {
      close(fd);
    } else {
      uint64_t count = 0;
      errno = 0;
      for (struct dirent *entry; (entry = readdir(entries));) {
        count += entry->d_name[0] != '.';
      }
      if (!errno) process->open_fds = count;
      closedir(entries);
    }
  }
  close(pid_fd);
}

void collect_resources(struct resource_sample *sample) {
  sample->memory_some_avg10 = sample->memory_full_avg10 = -1;
  sample->system_file_handles = sample->system_file_max = UNAVAILABLE;
  FILE *file = fopen("/proc/pressure/memory", "re");
  if (file) {
    char line[256];
    while (fgets(line, sizeof(line), file)) {
      if (sscanf(line, "some avg10=%lf", &sample->memory_some_avg10) == 1) continue;
      if (sscanf(line, "full avg10=%lf", &sample->memory_full_avg10) == 1) continue;
    }
    fclose(file);
  }
  file = fopen("/proc/sys/fs/file-nr", "re");
  if (file) {
    uint64_t allocated, unused, maximum;
    if (fscanf(file, "%" SCNu64 " %" SCNu64 " %" SCNu64, &allocated, &unused, &maximum) == 3) {
      sample->system_file_handles = allocated;
      sample->system_file_max = maximum;
    }
    fclose(file);
  }
  for (size_t i = 0; i < sample->count; i++) {
    struct proxy_resources *group = &sample->groups[i];
    collect_process(&group->supervisor, 0);
    collect_process(&group->stats, group->supervisor.pid);
    for (size_t j = 0; j < group->workers; j++) {
      collect_process(&group->worker[j], group->supervisor.pid);
    }
  }
  sample->sampled_at = time(NULL);
}

static void write_measurement(FILE *out, const char *key, uint64_t value) {
  fprintf(out, "\"%s\":", key);
  if (value == UNAVAILABLE) fputs("null", out);
  else fprintf(out, "%" PRIu64, value);
}

static void write_pressure(FILE *out, const char *key, double value) {
  fprintf(out, "\"%s\":", key);
  if (value >= 0 && value <= 100) fprintf(out, "%.2f", value);
  else fputs("null", out);
}

void write_resource_system(FILE *out, const struct resource_sample *sample) {
  fputc('{', out);
  write_pressure(out, "memorySomeAvg10Percent", sample->memory_some_avg10);
  fputc(',', out);
  write_pressure(out, "memoryFullAvg10Percent", sample->memory_full_avg10);
  fputc(',', out);
  write_measurement(out, "allocatedFileHandles", sample->system_file_handles);
  fputc(',', out);
  write_measurement(out, "fileMax", sample->system_file_max);
  fputc('}', out);
}

static void write_process(FILE *out, const struct process_resources *process) {
  if (!process->pid) {
    fputs("null", out);
    return;
  }
  fprintf(out, "{\"pid\":%d,", process->pid);
  write_measurement(out, "rssBytes", process->rss);
  fputc(',', out);
  write_measurement(out, "pssBytes", process->pss);
  fputc(',', out);
  write_measurement(out, "openFds", process->open_fds);
  fputc(',', out);
  write_measurement(out, "nofileSoft", process->nofile_soft);
  fputc(',', out);
  write_measurement(out, "nofileHard", process->nofile_hard);
  fputc('}', out);
}

static uint64_t checked_sum(uint64_t left, uint64_t right) {
  return UNAVAILABLE - left < right ? UNAVAILABLE : left + right;
}

void write_resource_group(FILE *out, const struct proxy_resources *group) {
  uint64_t rss = 0, pss = group->stats.pss;
  int partial = group->stats.rss == UNAVAILABLE || group->stats.open_fds == UNAVAILABLE;
  if (group->supervisor.pid) {
    partial |= group->supervisor.rss == UNAVAILABLE || group->supervisor.open_fds == UNAVAILABLE;
    pss = checked_sum(pss, group->supervisor.pss);
  }
  for (size_t i = 0; i < group->workers; i++) {
    const struct process_resources *worker = &group->worker[i];
    rss = checked_sum(rss, worker->rss);
    pss = checked_sum(pss, worker->pss);
    partial |= worker->open_fds == UNAVAILABLE;
  }
  fprintf(out, "{\"partial\":%s,\"supervisor\":", partial || rss == UNAVAILABLE || pss == UNAVAILABLE ? "true" : "false");
  write_process(out, &group->supervisor);
  fputs(",\"statsProcess\":", out);
  write_process(out, &group->stats);
  fputs(",\"workers\":[", out);
  for (size_t i = 0; i < group->workers; i++) {
    const struct process_resources *worker = &group->worker[i];
    if (i) fputc(',', out);
    write_process(out, worker);
  }
  fputs("],", out);
  write_measurement(out, "workerRssSumBytes", rss);
  fputc(',', out);
  write_measurement(out, "processGroupPssBytes", pss);
  fputc('}', out);
}
