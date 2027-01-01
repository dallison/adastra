// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "co/coroutine.h"
#include "proto/message_util.h"
#include "toolbelt/fd.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace stagezero {

// Telemetry between StageZero and a process goes over one connected AF_UNIX
// socket pair per process.  Each message is one packet holding the serialized
// protobuf.  Senders never send an empty packet, so a receive that reports the
// peer closed always means it closed.
//
// On Linux the socket is SOCK_SEQPACKET: the kernel delivers each packet whole
// or not at all, so senders on any number of threads never interleave.  Other
// platforms (macOS) have no AF_UNIX SOCK_SEQPACKET, so the socket is
// SOCK_STREAM and each packet is preceded by its 4-byte length in host order.
// There, concurrent senders in one process must not send at the same time.

// The largest serialized telemetry message, in bytes.  Sending and receiving
// both enforce it.
inline constexpr size_t kMaxTelemetryMessageBytes = 128 * 1024;

// The socket type used for telemetry on this platform.
int TelemetrySocketType();

struct TelemetrySocketPair {
  toolbelt::FileDescriptor stagezero_end;
  toolbelt::FileDescriptor process_end;
};

// Creates the socket pair for one process's telemetry.  Neither end is
// nonblocking or close-on-exec; the caller decides which end a child process
// inherits.
absl::StatusOr<TelemetrySocketPair> CreateTelemetrySocketPair();

// Validates that a serialized telemetry packet size is in (0, kMaxTelemetryMessageBytes].
absl::Status CheckTelemetryPacketSize(size_t size);

// Serializes one telemetry message into a packet.  Empty messages and messages
// larger than kMaxTelemetryMessageBytes are rejected.
template <typename Message>
absl::StatusOr<std::vector<char>>
SerializeTelemetryMessage(const Message &message) {
  const size_t size = adastra::SerializedSize(message);
  if (absl::Status status = CheckTelemetryPacketSize(size); !status.ok()) {
    return status;
  }
  std::vector<char> packet(size);
  if (!message.SerializeToArray(packet.data(), int(size))) {
    return absl::InternalError("Failed to serialize telemetry message");
  }
  return packet;
}

enum class TelemetrySendResult {
  kSent,
  kWouldBlock,
};

// Sends one packet, adding 'flags' to the send flags.  Returns kWouldBlock
// instead of an error when the socket is full and either 'fd' is nonblocking
// or 'flags' includes MSG_DONTWAIT; nothing has been sent in that case.
// Otherwise this waits until there is room.  On a byte stream, a packet that
// only partly fits is always completed, waiting if necessary, because the
// stream would lose its framing otherwise.  This does not own 'fd'.
absl::StatusOr<TelemetrySendResult>
SendTelemetryPacket(int fd, absl::Span<const char> packet, int flags = 0);

// Sends one packet, waiting whenever the socket is full.  With a coroutine
// this yields while waiting, without one it blocks.  Another coroutine may be
// waiting to receive on 'fd', so the coroutine waits on a duplicate of it.
absl::Status SendTelemetryPacketBlocking(int fd, absl::Span<const char> packet,
                                         co::Coroutine *c = nullptr);

// Serializes 'message' and sends it with SendTelemetryPacketBlocking.
template <typename Message>
absl::Status SendTelemetryMessage(const Message &message, int fd,
                                  co::Coroutine *c = nullptr) {
  absl::StatusOr<std::vector<char>> packet = SerializeTelemetryMessage(message);
  if (!packet.ok()) {
    return packet.status();
  }
  return SendTelemetryPacketBlocking(fd, *packet, c);
}

enum class TelemetryReceiveState {
  kPacket,
  kWouldBlock,
  kClosed,
};

// Space for ReceiveTelemetryPacket to receive one packet at the cap into.  It
// is allocated on first use and never zeroed, so a reader that keeps one pays
// for one allocation, not one per packet.  On platforms where telemetry is a
// byte stream it also holds a partly received packet between calls, so each
// socket needs its own buffer.
class TelemetryReceiveBuffer {
public:
  char *Data();

private:
  friend struct TelemetryStreamReceiver;

  std::unique_ptr<char[]> data_;

  // Progress through the current packet when telemetry is a byte stream.
  char header_[sizeof(uint32_t)];
  size_t header_received_ = 0;
  size_t packet_length_ = 0;
  size_t packet_received_ = 0;
};

struct TelemetryReceiveResult {
  TelemetryReceiveState state = TelemetryReceiveState::kWouldBlock;
  // The packet's bytes when 'state' is kPacket, and empty otherwise.  They
  // point into the receive buffer and stay valid until the next receive into
  // it.
  absl::Span<const char> packet;
};

// Receives the next packet from 'fd' into 'buffer' without blocking.  A
// packet larger than kMaxTelemetryMessageBytes is discarded and reported as
// an OutOfRange error, so the next call receives the packet after it.
absl::StatusOr<TelemetryReceiveResult>
ReceiveTelemetryPacket(int fd, TelemetryReceiveBuffer &buffer);

} // namespace stagezero
