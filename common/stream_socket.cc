// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "common/stream_socket.h"

#include "absl/strings/str_format.h"

#include <atomic>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace adastra {

namespace {

// Toolbelt puts Unix sockets in the abstract namespace on Linux (and DaveOS),
// where the name goes away with the socket.
#if defined(__linux__)
constexpr bool kSocketsInFilesystem = false;
#else
constexpr bool kSocketsInFilesystem = true;
#endif

// Toolbelt truncates names that are too long, which could make two different
// ones the same.  It needs a byte for a NUL at each end.
absl::Status CheckUnixName(const std::string &name) {
  constexpr size_t kMaxLength = sizeof(sockaddr_un::sun_path) - 2;
  if (name.empty()) {
    return absl::InvalidArgumentError("Empty Unix socket name");
  }
  if (name.size() > kMaxLength) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Unix socket name %s is longer than %d characters",
                        name, kMaxLength));
  }
  return absl::OkStatus();
}

absl::StatusOr<toolbelt::UnixSocket> ConnectUnix(const std::string &name) {
  if (absl::Status status = CheckUnixName(name); !status.ok()) {
    return status;
  }
  toolbelt::UnixSocket s;
  if (absl::Status status = s.SetCloseOnExec(); !status.ok()) {
    return status;
  }
  if (absl::Status status = s.Connect(name); !status.ok()) {
    return status;
  }
  return s;
}

absl::StatusOr<toolbelt::UnixSocket> ListenUnix(const std::string &name) {
  if (absl::Status status = CheckUnixName(name); !status.ok()) {
    return status;
  }
  if (kSocketsInFilesystem) {
    struct stat st;
    if (::lstat(name.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
      if (ConnectUnix(name).ok()) {
        return absl::AlreadyExistsError(absl::StrFormat(
            "Another process is listening on Unix socket %s", name));
      }
      (void)::unlink(name.c_str());
    }
  }
  toolbelt::UnixSocket s;
  if (absl::Status status = s.SetCloseOnExec(); !status.ok()) {
    return status;
  }
  if (absl::Status status = s.Bind(name, true); !status.ok()) {
    return status;
  }
  return s;
}

absl::StatusOr<toolbelt::TCPSocket>
ListenTCP(const toolbelt::InetAddress &addr) {
  toolbelt::TCPSocket s;
  if (absl::Status status = s.SetCloseOnExec(); !status.ok()) {
    return status;
  }
  // The port must not be shared if it's allocated by the OS.
  if (addr.Port() != 0) {
    if (absl::Status status = s.SetReuseAddr(); !status.ok()) {
      return status;
    }
    if (absl::Status status = s.SetReusePort(); !status.ok()) {
      return status;
    }
  }
  if (absl::Status status = s.Bind(addr, true); !status.ok()) {
    return status;
  }
  return s;
}

} // namespace

absl::StatusOr<StreamSocket>
StreamSocket::Listen(const toolbelt::SocketAddress &addr) {
  switch (addr.Type()) {
  case toolbelt::SocketAddress::kAddressInet: {
    absl::StatusOr<toolbelt::TCPSocket> s = ListenTCP(addr.GetInetAddress());
    if (!s.ok()) {
      return s.status();
    }
    return StreamSocket(std::move(*s));
  }
  case toolbelt::SocketAddress::kAddressUnix: {
    absl::StatusOr<toolbelt::UnixSocket> s = ListenUnix(addr.GetUnixAddress());
    if (!s.ok()) {
      return s.status();
    }
    return StreamSocket(std::move(*s));
  }
  }
  return absl::InvalidArgumentError(absl::StrFormat(
      "Can't listen on address %s: not TCP or Unix", addr.ToString()));
}

absl::StatusOr<StreamSocket>
StreamSocket::Connect(const toolbelt::SocketAddress &addr) {
  switch (addr.Type()) {
  case toolbelt::SocketAddress::kAddressInet: {
    toolbelt::TCPSocket s;
    if (absl::Status status = s.SetCloseOnExec(); !status.ok()) {
      return status;
    }
    if (absl::Status status = s.Connect(addr.GetInetAddress()); !status.ok()) {
      return status;
    }
    return StreamSocket(std::move(s));
  }
  case toolbelt::SocketAddress::kAddressUnix: {
    absl::StatusOr<toolbelt::UnixSocket> s = ConnectUnix(addr.GetUnixAddress());
    if (!s.ok()) {
      return s.status();
    }
    return StreamSocket(std::move(*s));
  }
  }
  return absl::InvalidArgumentError(absl::StrFormat(
      "Can't connect to address %s: not TCP or Unix", addr.ToString()));
}

absl::StatusOr<StreamSocket>
StreamSocket::Accept(const co::Coroutine *c) const {
  return std::visit(
      [c](const auto &listener) -> absl::StatusOr<StreamSocket> {
        auto s = listener.Accept(c);
        if (!s.ok()) {
          return s.status();
        }
        if (absl::Status status = s->SetCloseOnExec(); !status.ok()) {
          return status;
        }
        return StreamSocket(std::move(*s));
      },
      socket_);
}

toolbelt::SocketAddress StreamSocket::BoundAddress() const {
  return std::visit(
      [](const auto &s) { return toolbelt::SocketAddress(s.BoundAddress()); },
      socket_);
}

void StreamSocket::Unlink() const {
  if (!kSocketsInFilesystem) {
    return;
  }
  if (auto *s = std::get_if<toolbelt::UnixSocket>(&socket_);
      s != nullptr && !s->BoundAddress().empty()) {
    (void)::unlink(s->BoundAddress().c_str());
  }
}

toolbelt::SocketAddress
EventChannelListenAddress(const toolbelt::SocketAddress &server) {
  if (server.Type() == toolbelt::SocketAddress::kAddressUnix) {
    // The pid keeps this apart from the names used by an earlier server.
    static std::atomic<uint64_t> next_id{0};
    return absl::StrFormat("%s.%d.%d", server.GetUnixAddress(), ::getpid(),
                           next_id++);
  }
  toolbelt::InetAddress addr = server.GetInetAddress();
  addr.SetPort(0);
  return addr;
}

toolbelt::SocketAddress ServerAddress(const std::string &socket,
                                      const std::string &hostname, int port,
                                      const std::string &socket_suffix,
                                      int default_port) {
  if (!socket.empty()) {
    return socket;
  }
  if (hostname.empty() && port == 0) {
    std::string name = kDefaultSocketPrefix + socket_suffix;
#if defined(__DAVECC_DAVEOS__)
    return name;
#else
    if (ConnectUnix(name).ok()) {
      return name;
    }
#endif
  }
  return toolbelt::InetAddress(hostname.empty() ? "localhost" : hostname,
                               port == 0 ? default_port : port);
}

} // namespace adastra
