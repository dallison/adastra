// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry_fd.h"

#include "absl/strings/str_format.h"
#include "stagezero/telemetry/telemetry_common.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace stagezero {
namespace {

absl::StatusOr<int> GetSocketDomain(int fd) {
#if defined(SO_DOMAIN)
  int domain = 0;
  socklen_t length = sizeof(domain);
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &length) == -1) {
    return absl::InternalError(
        absl::StrFormat("Failed to inspect telemetry fd %d socket domain: %s",
                        fd, strerror(errno)));
  }
  return domain;
#else
  struct sockaddr_storage addr = {};
  socklen_t length = sizeof(addr);
  if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &length) ==
      -1) {
    return absl::InternalError(
        absl::StrFormat("Failed to inspect telemetry fd %d socket address: %s",
                        fd, strerror(errno)));
  }
  return int(addr.ss_family);
#endif
}

} // namespace

absl::Status ValidateTelemetryFd(int fd) {
  if (fcntl(fd, F_GETFD) == -1) {
    return absl::InternalError(
        absl::StrFormat("Invalid telemetry fd %d: %s", fd, strerror(errno)));
  }

  struct stat info = {};
  if (fstat(fd, &info) == -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to inspect telemetry fd %d: %s", fd, strerror(errno)));
  }
  if (!S_ISSOCK(info.st_mode)) {
    return absl::InternalError(
        absl::StrFormat("Telemetry fd %d is not a socket", fd));
  }

  absl::StatusOr<int> domain = GetSocketDomain(fd);
  if (!domain.ok()) {
    return domain.status();
  }
  int type = 0;
  socklen_t length = sizeof(type);
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) == -1) {
    return absl::InternalError(
        absl::StrFormat("Failed to inspect telemetry fd %d socket type: %s",
                        fd, strerror(errno)));
  }
  if (*domain != AF_UNIX || type != TelemetrySocketType()) {
    return absl::InternalError(absl::StrFormat(
        "Telemetry fd %d is not an AF_UNIX socket of type %d (domain %d, "
        "type %d)",
        fd, TelemetrySocketType(), *domain, type));
  }
  return absl::OkStatus();
}

bool HasTelemetryFdEnvironment() {
  return getenv(kTelemetryFdEnvVar) != nullptr;
}

absl::StatusOr<int> GetTelemetryFdFromEnvironment() {
  const char *env = getenv(kTelemetryFdEnvVar);
  if (env == nullptr) {
    return absl::NotFoundError("Telemetry is not available");
  }

  int fd = -1;
  char trailing = '\0';
  if (sscanf(env, "%d%c", &fd, &trailing) != 1) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Failed to parse %s value '%s'", kTelemetryFdEnvVar, env));
  }
  if (fd < 0) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Invalid telemetry file descriptor: %d", fd));
  }

  if (absl::Status status = ValidateTelemetryFd(fd); !status.ok()) {
    return status;
  }
  return fd;
}

absl::Status SetTelemetryFdCloseOnExec(int fd) {
  const int flags = fcntl(fd, F_GETFD);
  if (flags == -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to get telemetry fd %d flags: %s", fd, strerror(errno)));
  }
  if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1) {
    return absl::InternalError(
        absl::StrFormat("Failed to set close-on-exec on telemetry fd %d: %s",
                        fd, strerror(errno)));
  }
  return absl::OkStatus();
}

} // namespace stagezero
