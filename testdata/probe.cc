// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

// Reports what this process inherited from its launcher.  Prints one line:
//   <num sockets> <num eventfds> <1 if SIGPIPE is ignored, else 0>
// On macOS there are no eventfds; trigger fds are pipes, so FIFOs are counted
// instead.

#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main() {
#if defined(__linux__)
  DIR *dir = opendir("/proc/self/fd");
#else
  DIR *dir = opendir("/dev/fd");
#endif
  if (dir == nullptr) {
    return 1;
  }
  int num_sockets = 0;
  int num_eventfds = 0;
  while (struct dirent *entry = readdir(dir)) {
    if (entry->d_name[0] == '.') {
      continue;
    }
#if defined(__linux__)
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/proc/self/fd/%s", entry->d_name);
    char target[PATH_MAX];
    ssize_t len = readlink(path, target, sizeof(target) - 1);
    if (len <= 0) {
      continue;
    }
    target[len] = '\0';
    if (strncmp(target, "socket:[", 8) == 0) {
      num_sockets++;
    } else if (strcmp(target, "anon_inode:[eventfd]") == 0) {
      num_eventfds++;
    }
#else
    int fd = atoi(entry->d_name);
    if (fd == dirfd(dir)) {
      continue;
    }
    struct stat st;
    if (fstat(fd, &st) == -1) {
      continue;
    }
    if (S_ISSOCK(st.st_mode)) {
      num_sockets++;
    } else if (S_ISFIFO(st.st_mode)) {
      num_eventfds++;
    }
#endif
  }
  closedir(dir);

  struct sigaction action;
  if (sigaction(SIGPIPE, nullptr, &action) == -1) {
    return 1;
  }
  int sigpipe_ignored = action.sa_handler == SIG_IGN ? 1 : 0;

  printf("%d %d %d\n", num_sockets, num_eventfds, sigpipe_ignored);
  return 0;
}
