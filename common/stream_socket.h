// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "co/coroutine.h"
#include "toolbelt/sockets.h"

#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace adastra {

// The names of the Unix sockets that the combined StageZero, Capcom and
// Flight Director process listens on are this prefix followed by one of the
// suffixes.
inline constexpr char kDefaultSocketPrefix[] = "/tmp/adastra";
inline constexpr char kStageZeroSocketSuffix[] = ".stagezero";
inline constexpr char kCapcomSocketSuffix[] = ".capcom";
inline constexpr char kFlightSocketSuffix[] = ".flight";

// A stream socket that is either TCP or Unix, depending on the address it is
// given.
//
// Unlike toolbelt::StreamSocket, this has no OS socket until it listens or
// connects, so a process that only uses Unix sockets never opens an AF_INET
// one, and it sets the TCP options that a server needs before it binds.
class StreamSocket {
public:
  StreamSocket() : socket_(toolbelt::UnixSocket(-1)) {}
  StreamSocket(toolbelt::TCPSocket s) : socket_(std::move(s)) {}
  StreamSocket(toolbelt::UnixSocket s) : socket_(std::move(s)) {}

  // Returns a close-on-exec socket listening on the address.  A Unix socket
  // in the filesystem replaces one left behind by a server that has gone, but
  // not one that is still being listened on.
  static absl::StatusOr<StreamSocket>
  Listen(const toolbelt::SocketAddress &addr);

  // Returns a close-on-exec socket connected to the address.
  static absl::StatusOr<StreamSocket>
  Connect(const toolbelt::SocketAddress &addr);

  // Returns a close-on-exec socket for the next incoming connection.
  absl::StatusOr<StreamSocket>
  Accept(const co::Coroutine *c = nullptr) const;

  // The address this is bound to.  For a TCP socket bound to port 0, it has
  // the port that was allocated.
  toolbelt::SocketAddress BoundAddress() const;

  // Remove the name of a listening Unix socket from the filesystem, if that's
  // where it is.  Existing connections are not affected.
  void Unlink() const;

  void Close() {
    std::visit([](auto &s) { s.Close(); }, socket_);
  }

  bool Connected() const {
    return std::visit([](const auto &s) { return s.Connected(); }, socket_);
  }

  toolbelt::FileDescriptor GetFileDescriptor() const {
    return std::visit([](const auto &s) { return s.GetFileDescriptor(); },
                      socket_);
  }

  // See toolbelt::Socket for these.  The buffer passed to SendMessage must
  // have 4 bytes available before it.
  absl::StatusOr<ssize_t>
  ReceiveMessage(char *buffer, size_t buflen,
                 const co::Coroutine *c = nullptr) {
    return std::visit(
        [&](auto &s) { return s.ReceiveMessage(buffer, buflen, c); }, socket_);
  }

  absl::StatusOr<std::vector<char>>
  ReceiveVariableLengthMessage(const co::Coroutine *c = nullptr) {
    return std::visit(
        [&](auto &s) { return s.ReceiveVariableLengthMessage(c); }, socket_);
  }

  absl::StatusOr<ssize_t>
  SendMessage(char *buffer, size_t length,
              const co::Coroutine *c = nullptr) {
    return std::visit(
        [&](auto &s) { return s.SendMessage(buffer, length, c); }, socket_);
  }

private:
  std::variant<toolbelt::TCPSocket, toolbelt::UnixSocket> socket_;
};

// The address for a server to listen on for an event channel connection from
// a client whose command connection was accepted from 'server'.  This is an
// ephemeral port for TCP and a unique name for a Unix socket.
toolbelt::SocketAddress
EventChannelListenAddress(const toolbelt::SocketAddress &server);

// Put the address of an event channel in an InitResponse.
template <typename InitResponse>
void SetEventChannel(const toolbelt::SocketAddress &addr,
                     InitResponse *response) {
  if (addr.Type() == toolbelt::SocketAddress::kAddressUnix) {
    response->set_event_socket(addr.GetUnixAddress());
  } else {
    response->set_event_port(addr.Port());
  }
}

// Get the address of the event channel from the InitResponse sent by
// 'server'.
template <typename InitResponse>
toolbelt::SocketAddress GetEventChannel(const toolbelt::SocketAddress &server,
                                        const InitResponse &response) {
  if (server.Type() == toolbelt::SocketAddress::kAddressUnix) {
    return std::string(response.event_socket());
  }
  toolbelt::InetAddress addr = server.GetInetAddress();
  addr.SetPort(response.event_port());
  return addr;
}

// Work out which server a command line program should connect to:
//
// 1. 'socket', if it isn't empty, is the name of a Unix socket.
// 2. If there's a hostname or a port (not 0), use TCP, with the default for
//    whichever is missing.
// 3. Otherwise use the combined process's Unix socket, with the given suffix,
//    if something is listening on it, or TCP to localhost if not.  DaveOS only
//    has the combined process, so it always uses the Unix socket.
toolbelt::SocketAddress ServerAddress(const std::string &socket,
                                      const std::string &hostname, int port,
                                      const std::string &socket_suffix,
                                      int default_port);

} // namespace adastra
