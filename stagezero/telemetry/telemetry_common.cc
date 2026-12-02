// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry_common.h"

#include "absl/strings/str_format.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

namespace stagezero {
namespace {

// ADASTRA_TELEMETRY_STREAM_SOCKET selects the byte stream on Linux too, so
// that it can be tested there.
#if defined(__linux__) && !defined(ADASTRA_TELEMETRY_STREAM_SOCKET)
constexpr bool kPacketSocket = true;
#else
constexpr bool kPacketSocket = false;
#endif

#if defined(MSG_NOSIGNAL)
constexpr int kNoSignal = MSG_NOSIGNAL;
#else
constexpr int kNoSignal = 0;
#endif

constexpr size_t kHeaderBytes = sizeof(uint32_t);

// The kernel charges each queued packet's bookkeeping, not just its payload,
// against the send buffer.
constexpr size_t kSendBufferHeadroomBytes = 4096;

absl::Status SetTelemetrySendBuffer(int fd) {
  const int requested = int(kMaxTelemetryMessageBytes + kSendBufferHeadroomBytes);
  if (::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &requested, sizeof(requested)) ==
      -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to set telemetry send buffer: %s", strerror(errno)));
  }
  if (!kPacketSocket) {
    // A byte stream can send a message in pieces, so it doesn't need room for
    // a whole one.  Some platforms also limit a stream by the receiver's
    // buffer, so raise that as far as they allow.
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &requested,
                       sizeof(requested));
    return absl::OkStatus();
  }
  int actual = 0;
  socklen_t actual_length = sizeof(actual);
  if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &actual, &actual_length) == -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to read telemetry send buffer: %s", strerror(errno)));
  }
  if (actual < requested) {
    return absl::InternalError(absl::StrFormat(
        "Telemetry send buffer is %d bytes, too small for a %zu-byte message; "
        "raise net.core.wmem_max",
        actual, kMaxTelemetryMessageBytes));
  }
  return absl::OkStatus();
}

absl::Status SetNoSigPipe([[maybe_unused]] int fd) {
#if defined(SO_NOSIGPIPE)
  int on = 1;
  if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) == -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to set SO_NOSIGPIPE on telemetry socket: %s", strerror(errno)));
  }
#endif
  return absl::OkStatus();
}

absl::Status CheckPacketSize(size_t size) {
  if (size == 0) {
    return absl::InvalidArgumentError("Telemetry messages must not be empty");
  }
  if (size > kMaxTelemetryMessageBytes) {
    return absl::OutOfRangeError(absl::StrFormat(
        "Telemetry message of %zu bytes exceeds the %zu-byte limit", size,
        kMaxTelemetryMessageBytes));
  }
  return absl::OkStatus();
}

bool WouldBlock(int error) { return error == EAGAIN || error == EWOULDBLOCK; }

// Waits for 'fd' to become writable.  With a coroutine this waits on
// 'wait_fd', a duplicate of 'fd' created on first use, because another
// coroutine may be waiting on 'fd' itself.
absl::Status WaitWritable(int fd, co::Coroutine *c,
                          toolbelt::FileDescriptor &wait_fd) {
  if (c == nullptr) {
    struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
    if (::poll(&pfd, 1, -1) == -1 && errno != EINTR) {
      return absl::InternalError(absl::StrFormat(
          "Failed to wait to send telemetry message: %s", strerror(errno)));
    }
    return absl::OkStatus();
  }
  if (!wait_fd.Valid()) {
    wait_fd.SetFd(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
    if (!wait_fd.Valid()) {
      return absl::InternalError(absl::StrFormat(
          "Failed to duplicate telemetry socket: %s", strerror(errno)));
    }
  }
  c->Wait(wait_fd.Fd(), POLLOUT);
  return absl::OkStatus();
}

// Sends the bytes of a length-prefixed packet from 'offset' onwards, returning
// how many were sent.  Zero means the socket was full.
absl::StatusOr<size_t> SendStreamBytes(int fd, const char (&header)[kHeaderBytes],
                                       absl::Span<const char> packet,
                                       size_t offset, int flags) {
  struct iovec iov[2];
  int iovcnt = 0;
  if (offset < kHeaderBytes) {
    iov[iovcnt++] = {.iov_base = const_cast<char *>(header + offset),
                     .iov_len = kHeaderBytes - offset};
    iov[iovcnt++] = {.iov_base = const_cast<char *>(packet.data()),
                     .iov_len = packet.size()};
  } else {
    size_t packet_offset = offset - kHeaderBytes;
    iov[iovcnt++] = {
        .iov_base = const_cast<char *>(packet.data() + packet_offset),
        .iov_len = packet.size() - packet_offset};
  }
  struct msghdr msg = {};
  msg.msg_iov = iov;
  msg.msg_iovlen = iovcnt;
  for (;;) {
    ssize_t n = ::sendmsg(fd, &msg, flags | kNoSignal);
    if (n >= 0) {
      return size_t(n);
    }
    if (errno == EINTR) {
      continue;
    }
    if (WouldBlock(errno)) {
      return 0;
    }
    return absl::InternalError(absl::StrFormat(
        "Failed to send telemetry message: %s", strerror(errno)));
  }
}

absl::Status SendStreamPacket(int fd, absl::Span<const char> packet,
                              size_t offset, co::Coroutine *c) {
  uint32_t length = uint32_t(packet.size());
  char header[kHeaderBytes];
  memcpy(header, &length, sizeof(header));
  const size_t total = kHeaderBytes + packet.size();
  toolbelt::FileDescriptor wait_fd;
  while (offset < total) {
    absl::StatusOr<size_t> n =
        SendStreamBytes(fd, header, packet, offset, MSG_DONTWAIT);
    if (!n.ok()) {
      return n.status();
    }
    offset += *n;
    if (offset < total) {
      if (absl::Status status = WaitWritable(fd, c, wait_fd); !status.ok()) {
        return status;
      }
    }
  }
  return absl::OkStatus();
}

// A peer that closes with packets of ours still unread reports ECONNRESET
// once, ahead of any packets it already queued for us, so that error is
// retried rather than treated as fatal.
ssize_t ReceiveRetrying(int fd, void *buffer, size_t length, int flags) {
  ssize_t n;
  do {
    n = ::recv(fd, buffer, length, flags);
  } while (n == -1 && (errno == EINTR || errno == ECONNRESET));
  return n;
}

absl::Status ReceiveError() {
  return absl::InternalError(absl::StrFormat(
      "Failed to receive telemetry message: %s", strerror(errno)));
}

} // namespace

// Receives length-prefixed packets from a byte stream.  It never reads past
// the end of the current packet, so a following packet stays in the socket
// and keeps it readable for poll.
struct TelemetryStreamReceiver {
  static void Reset(TelemetryReceiveBuffer &buffer) {
    buffer.header_received_ = 0;
    buffer.packet_length_ = 0;
    buffer.packet_received_ = 0;
  }

  static absl::StatusOr<TelemetryReceiveResult>
  Receive(int fd, TelemetryReceiveBuffer &buffer) {
    char *data = buffer.Data();
    while (buffer.header_received_ < kHeaderBytes) {
      ssize_t n = ReceiveRetrying(fd, buffer.header_ + buffer.header_received_,
                                  kHeaderBytes - buffer.header_received_,
                                  MSG_DONTWAIT);
      if (n == -1) {
        if (WouldBlock(errno)) {
          return TelemetryReceiveResult{};
        }
        return ReceiveError();
      }
      if (n == 0) {
        Reset(buffer);
        return TelemetryReceiveResult{.state = TelemetryReceiveState::kClosed};
      }
      buffer.header_received_ += size_t(n);
      if (buffer.header_received_ == kHeaderBytes) {
        uint32_t length;
        memcpy(&length, buffer.header_, sizeof(length));
        if (length == 0) {
          Reset(buffer);
          return absl::InternalError("Received an empty telemetry message");
        }
        buffer.packet_length_ = length;
      }
    }
    while (buffer.packet_received_ < buffer.packet_length_) {
      // An oversized packet is read through the buffer in pieces and
      // discarded.
      size_t offset = buffer.packet_length_ > kMaxTelemetryMessageBytes
                          ? 0
                          : buffer.packet_received_;
      size_t wanted =
          std::min(buffer.packet_length_ - buffer.packet_received_,
                   kMaxTelemetryMessageBytes - offset);
      ssize_t n = ReceiveRetrying(fd, data + offset, wanted, MSG_DONTWAIT);
      if (n == -1) {
        if (WouldBlock(errno)) {
          return TelemetryReceiveResult{};
        }
        return ReceiveError();
      }
      if (n == 0) {
        Reset(buffer);
        return TelemetryReceiveResult{.state = TelemetryReceiveState::kClosed};
      }
      buffer.packet_received_ += size_t(n);
    }
    size_t length = buffer.packet_length_;
    Reset(buffer);
    if (length > kMaxTelemetryMessageBytes) {
      return absl::OutOfRangeError(absl::StrFormat(
          "Discarded a %zu-byte telemetry message that exceeds the %zu-byte "
          "limit",
          length, kMaxTelemetryMessageBytes));
    }
    return TelemetryReceiveResult{.state = TelemetryReceiveState::kPacket,
                                  .packet = absl::Span<const char>(data, length)};
  }
};

int TelemetrySocketType() {
  return kPacketSocket ? SOCK_SEQPACKET : SOCK_STREAM;
}

absl::StatusOr<TelemetrySocketPair> CreateTelemetrySocketPair() {
  int fds[2];
  if (::socketpair(AF_UNIX, TelemetrySocketType(), 0, fds) == -1) {
    return absl::InternalError(absl::StrFormat(
        "Failed to create telemetry socket pair: %s", strerror(errno)));
  }
  TelemetrySocketPair pair{
      .stagezero_end = toolbelt::FileDescriptor(fds[0]),
      .process_end = toolbelt::FileDescriptor(fds[1]),
  };
  for (int fd : {pair.stagezero_end.Fd(), pair.process_end.Fd()}) {
    if (absl::Status status = SetTelemetrySendBuffer(fd); !status.ok()) {
      return status;
    }
    if (absl::Status status = SetNoSigPipe(fd); !status.ok()) {
      return status;
    }
  }
  return pair;
}

absl::StatusOr<std::vector<char>>
SerializeTelemetryMessage(const google::protobuf::MessageLite &message) {
  const size_t size = message.ByteSizeLong();
  if (absl::Status status = CheckPacketSize(size); !status.ok()) {
    return status;
  }
  std::vector<char> packet(size);
  if (!message.SerializeToArray(packet.data(), int(size))) {
    return absl::InternalError("Failed to serialize telemetry message");
  }
  return packet;
}

absl::StatusOr<TelemetrySendResult>
SendTelemetryPacket(int fd, absl::Span<const char> packet, int flags) {
  if (absl::Status status = CheckPacketSize(packet.size()); !status.ok()) {
    return status;
  }
  if (!kPacketSocket) {
    uint32_t length = uint32_t(packet.size());
    char header[kHeaderBytes];
    memcpy(header, &length, sizeof(header));
    absl::StatusOr<size_t> n = SendStreamBytes(fd, header, packet, 0, flags);
    if (!n.ok()) {
      return n.status();
    }
    if (*n == 0) {
      return TelemetrySendResult::kWouldBlock;
    }
    // Part of the packet is in the stream, so the rest must follow it.
    if (absl::Status status = SendStreamPacket(fd, packet, *n, nullptr);
        !status.ok()) {
      return status;
    }
    return TelemetrySendResult::kSent;
  }
  for (;;) {
    if (::send(fd, packet.data(), packet.size(), flags | kNoSignal) != -1) {
      return TelemetrySendResult::kSent;
    }
    if (errno == EINTR) {
      continue;
    }
    if (WouldBlock(errno)) {
      return TelemetrySendResult::kWouldBlock;
    }
    return absl::InternalError(absl::StrFormat(
        "Failed to send telemetry message: %s", strerror(errno)));
  }
}

absl::Status SendTelemetryPacketBlocking(int fd, absl::Span<const char> packet,
                                         co::Coroutine *c) {
  if (absl::Status status = CheckPacketSize(packet.size()); !status.ok()) {
    return status;
  }
  if (!kPacketSocket) {
    return SendStreamPacket(fd, packet, 0, c);
  }
  toolbelt::FileDescriptor wait_fd;
  for (;;) {
    absl::StatusOr<TelemetrySendResult> result =
        SendTelemetryPacket(fd, packet, MSG_DONTWAIT);
    if (!result.ok()) {
      return result.status();
    }
    if (*result == TelemetrySendResult::kSent) {
      return absl::OkStatus();
    }
    if (absl::Status status = WaitWritable(fd, c, wait_fd); !status.ok()) {
      return status;
    }
  }
}

absl::Status
SendTelemetryMessage(const google::protobuf::MessageLite &message, int fd,
                     co::Coroutine *c) {
  absl::StatusOr<std::vector<char>> packet = SerializeTelemetryMessage(message);
  if (!packet.ok()) {
    return packet.status();
  }
  return SendTelemetryPacketBlocking(fd, *packet, c);
}

char *TelemetryReceiveBuffer::Data() {
  if (data_ == nullptr) {
    data_.reset(new char[kMaxTelemetryMessageBytes]);
  }
  return data_.get();
}

absl::StatusOr<TelemetryReceiveResult>
ReceiveTelemetryPacket(int fd, TelemetryReceiveBuffer &buffer) {
  if (!kPacketSocket) {
    return TelemetryStreamReceiver::Receive(fd, buffer);
  }
  char *data = buffer.Data();
  // With MSG_TRUNC, recv returns the packet's full length even when it didn't
  // fit, and the kernel discards whatever didn't fit.
  const ssize_t size = ReceiveRetrying(fd, data, kMaxTelemetryMessageBytes,
                                       MSG_TRUNC | MSG_DONTWAIT);
  if (size == -1) {
    if (WouldBlock(errno)) {
      return TelemetryReceiveResult{};
    }
    return ReceiveError();
  }
  if (size == 0) {
    return TelemetryReceiveResult{.state = TelemetryReceiveState::kClosed};
  }
  if (size_t(size) > kMaxTelemetryMessageBytes) {
    return absl::OutOfRangeError(absl::StrFormat(
        "Discarded a %zd-byte telemetry message that exceeds the %zu-byte "
        "limit",
        size, kMaxTelemetryMessageBytes));
  }
  return TelemetryReceiveResult{
      .state = TelemetryReceiveState::kPacket,
      .packet = absl::Span<const char>(data, size_t(size))};
}

} // namespace stagezero
