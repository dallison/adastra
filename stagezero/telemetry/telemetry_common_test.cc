// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry_common.h"

#include "proto/telemetry.pb.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace stagezero {
namespace {

bool IsPacketSocket() { return TelemetrySocketType() == SOCK_SEQPACKET; }

std::vector<char> Packet(const std::string &contents) {
  return std::vector<char>(contents.begin(), contents.end());
}

adastra::proto::telemetry::Status NonEmptyStatus() {
  adastra::proto::telemetry::Status status;
  status.mutable_status()->set_type_url("type.googleapis.com/test.Status");
  return status;
}

// Writes 'bytes' to 'fd' as they would appear on the wire for one packet,
// bypassing the size checks of the senders under test.
void RawSend(int fd, const std::vector<char> &bytes) {
  std::vector<char> wire;
  if (!IsPacketSocket()) {
    uint32_t length = uint32_t(bytes.size());
    wire.resize(sizeof(length));
    memcpy(wire.data(), &length, sizeof(length));
  }
  wire.insert(wire.end(), bytes.begin(), bytes.end());
  ASSERT_EQ(::send(fd, wire.data(), wire.size(), 0), ssize_t(wire.size()));
}

struct Received {
  TelemetryReceiveState state = TelemetryReceiveState::kWouldBlock;
  std::vector<char> packet;
};

Received Receive(int fd, TelemetryReceiveBuffer &buffer) {
  absl::StatusOr<TelemetryReceiveResult> received =
      ReceiveTelemetryPacket(fd, buffer);
  EXPECT_TRUE(received.ok()) << received.status();
  if (!received.ok()) {
    return {};
  }
  return {.state = received->state,
          .packet = std::vector<char>(received->packet.begin(),
                                      received->packet.end())};
}

void ExpectSent(int fd, const std::vector<char> &packet, int flags = 0) {
  absl::StatusOr<TelemetrySendResult> result =
      SendTelemetryPacket(fd, packet, flags);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(TelemetrySendResult::kSent, *result);
}

void ExpectPacket(int fd, TelemetryReceiveBuffer &buffer,
                  const std::vector<char> &expected) {
  Received received = Receive(fd, buffer);
  ASSERT_EQ(TelemetryReceiveState::kPacket, received.state);
  EXPECT_EQ(expected, received.packet);
}

TEST(TelemetrySocketPairTest, CreatesBlockingInheritablePair) {
  // The pair has the platform's telemetry socket type and leaves blocking
  // mode and close-on-exec to the caller.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  for (int fd : {sockets->stagezero_end.Fd(), sockets->process_end.Fd()}) {
    int type = 0;
    socklen_t length = sizeof(type);
    ASSERT_EQ(0, ::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length));
    EXPECT_EQ(TelemetrySocketType(), type);
    EXPECT_EQ(0, ::fcntl(fd, F_GETFL) & O_NONBLOCK);
    EXPECT_EQ(0, ::fcntl(fd, F_GETFD) & FD_CLOEXEC);
  }
}

TEST(TelemetrySocketPairTest, SendBufferHoldsAMessageAtTheLimit) {
  if (!IsPacketSocket()) {
    GTEST_SKIP() << "A byte stream sends a message in pieces";
  }
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  for (int fd : {sockets->stagezero_end.Fd(), sockets->process_end.Fd()}) {
    int send_buffer = 0;
    socklen_t length = sizeof(send_buffer);
    ASSERT_EQ(0,
              ::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, &length));
    EXPECT_GT(size_t(send_buffer), kMaxTelemetryMessageBytes);
  }
}

TEST(TelemetryPacketTest, DeliversEachSendAsOnePacket) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  ExpectSent(sender, Packet("first"));
  ExpectSent(sender, Packet("second"));

  TelemetryReceiveBuffer buffer;
  ExpectPacket(receiver, buffer, Packet("first"));
  ExpectPacket(receiver, buffer, Packet("second"));
  EXPECT_EQ(TelemetryReceiveState::kWouldBlock,
            Receive(receiver, buffer).state);
}

TEST(TelemetryPacketTest, LeavesTheNextPacketReadable) {
  // A reader that polls before each receive must see the second packet after
  // taking the first, so a receive never takes more than one packet out of
  // the socket.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int receiver = sockets->stagezero_end.Fd();
  ExpectSent(sockets->process_end.Fd(), Packet("first"));
  ExpectSent(sockets->process_end.Fd(), Packet("second"));

  TelemetryReceiveBuffer buffer;
  ExpectPacket(receiver, buffer, Packet("first"));
  struct pollfd pfd = {.fd = receiver, .events = POLLIN, .revents = 0};
  ASSERT_EQ(1, ::poll(&pfd, 1, 0));
  ExpectPacket(receiver, buffer, Packet("second"));
}

TEST(TelemetryPacketTest, ReassemblesAPacketThatArrivesInPieces) {
  if (IsPacketSocket()) {
    GTEST_SKIP() << "Packets always arrive whole";
  }
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  const std::string contents = "pieces";
  uint32_t length = uint32_t(contents.size());
  std::vector<char> wire(sizeof(length));
  memcpy(wire.data(), &length, sizeof(length));
  wire.insert(wire.end(), contents.begin(), contents.end());

  TelemetryReceiveBuffer buffer;
  for (size_t i = 0; i < wire.size(); i++) {
    EXPECT_EQ(TelemetryReceiveState::kWouldBlock,
              Receive(receiver, buffer).state);
    ASSERT_EQ(1, ::send(sender, &wire[i], 1, 0));
  }
  ExpectPacket(receiver, buffer, Packet(contents));
}

TEST(TelemetryPacketTest, ReportsErrorsOnADescriptorThatIsNotASocket) {
  // Sending and receiving on a pipe fail outright instead of reporting a full
  // socket or end-of-file.
  int fds[2];
  ASSERT_EQ(0, ::pipe(fds));
  toolbelt::FileDescriptor read_end(fds[0]);
  toolbelt::FileDescriptor write_end(fds[1]);

  EXPECT_FALSE(SendTelemetryPacket(write_end.Fd(), Packet("status")).ok());
  EXPECT_FALSE(SendTelemetryMessage(NonEmptyStatus(), write_end.Fd()).ok());
  TelemetryReceiveBuffer buffer;
  absl::StatusOr<TelemetryReceiveResult> received =
      ReceiveTelemetryPacket(read_end.Fd(), buffer);
  ASSERT_FALSE(received.ok());
  EXPECT_NE(std::string::npos,
            received.status().message().find("Failed to receive"));
}

TEST(TelemetryPacketTest, ReportsClosedAfterQueuedPacketsWhenPeerCloses) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int receiver = sockets->stagezero_end.Fd();
  ASSERT_TRUE(SendTelemetryPacketBlocking(sockets->process_end.Fd(),
                                          Packet("last words"))
                  .ok());
  sockets->process_end.Close();

  TelemetryReceiveBuffer buffer;
  ExpectPacket(receiver, buffer, Packet("last words"));
  EXPECT_EQ(TelemetryReceiveState::kClosed, Receive(receiver, buffer).state);
}

TEST(TelemetryPacketTest, DeliversQueuedPacketsWhenPeerClosesWithUnreadPackets) {
  // The reset reported when a peer closes with unread packets does not hide
  // the packets that peer sent first.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int stagezero = sockets->stagezero_end.Fd();
  ASSERT_TRUE(
      SendTelemetryPacketBlocking(sockets->process_end.Fd(), Packet("status"))
          .ok());
  ASSERT_TRUE(
      SendTelemetryPacketBlocking(stagezero, Packet("unread command")).ok());
  sockets->process_end.Close();

  TelemetryReceiveBuffer buffer;
  ExpectPacket(stagezero, buffer, Packet("status"));
  EXPECT_EQ(TelemetryReceiveState::kClosed, Receive(stagezero, buffer).state);
}

TEST(TelemetryPacketTest, RejectsEmptyPacket) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  absl::StatusOr<TelemetrySendResult> result =
      SendTelemetryPacket(sockets->process_end.Fd(), {});
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(absl::IsInvalidArgument(result.status()));
  TelemetryReceiveBuffer buffer;
  EXPECT_EQ(TelemetryReceiveState::kWouldBlock,
            Receive(sockets->stagezero_end.Fd(), buffer).state);
}

TEST(TelemetryPacketTest, RejectsEmptyMessage) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  absl::Status status = SendTelemetryMessage(adastra::proto::telemetry::Status(),
                                             sockets->process_end.Fd());
  EXPECT_TRUE(absl::IsInvalidArgument(status)) << status;
  TelemetryReceiveBuffer buffer;
  EXPECT_EQ(TelemetryReceiveState::kWouldBlock,
            Receive(sockets->stagezero_end.Fd(), buffer).state);
}

TEST(TelemetryPacketTest, DeliversPacketAtTheLimit) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  std::vector<char> packet(kMaxTelemetryMessageBytes);
  for (size_t i = 0; i < packet.size(); ++i) {
    packet[i] = char(i % 251);
  }
  // A byte stream may need the receiver to drain it before the whole packet
  // fits, so send from another thread.
  std::thread sender([&]() {
    EXPECT_TRUE(
        SendTelemetryPacketBlocking(sockets->process_end.Fd(), packet).ok());
  });
  TelemetryReceiveBuffer buffer;
  Received received;
  while (received.state == TelemetryReceiveState::kWouldBlock) {
    struct pollfd pfd = {
        .fd = sockets->stagezero_end.Fd(), .events = POLLIN, .revents = 0};
    ASSERT_EQ(1, ::poll(&pfd, 1, 5000));
    received = Receive(sockets->stagezero_end.Fd(), buffer);
  }
  sender.join();
  ASSERT_EQ(TelemetryReceiveState::kPacket, received.state);
  EXPECT_EQ(packet, received.packet);
}

TEST(TelemetryPacketTest, RejectsPacketOverTheLimit) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  const std::vector<char> packet(kMaxTelemetryMessageBytes + 1, 'x');
  absl::StatusOr<TelemetrySendResult> result =
      SendTelemetryPacket(sockets->process_end.Fd(), packet);
  ASSERT_FALSE(result.ok());
  EXPECT_TRUE(absl::IsOutOfRange(result.status()));
  TelemetryReceiveBuffer buffer;
  EXPECT_EQ(TelemetryReceiveState::kWouldBlock,
            Receive(sockets->stagezero_end.Fd(), buffer).state);
}

TEST(TelemetryPacketTest, DiscardsReceivedPacketOverTheLimit) {
  // A receiver drops an oversized packet from a raw sender and keeps going.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  const std::vector<char> oversized(kMaxTelemetryMessageBytes + 1, 'x');
  std::thread writer([&]() {
    RawSend(sender, oversized);
    EXPECT_TRUE(SendTelemetryPacketBlocking(sender, Packet("next")).ok());
  });

  TelemetryReceiveBuffer buffer;
  bool discarded = false;
  Received next;
  while (next.state != TelemetryReceiveState::kPacket) {
    struct pollfd pfd = {.fd = receiver, .events = POLLIN, .revents = 0};
    ASSERT_EQ(1, ::poll(&pfd, 1, 5000));
    absl::StatusOr<TelemetryReceiveResult> received =
        ReceiveTelemetryPacket(receiver, buffer);
    if (!received.ok()) {
      EXPECT_TRUE(absl::IsOutOfRange(received.status())) << received.status();
      EXPECT_FALSE(discarded);
      discarded = true;
      continue;
    }
    next = {.state = received->state,
            .packet = std::vector<char>(received->packet.begin(),
                                        received->packet.end())};
  }
  writer.join();
  EXPECT_TRUE(discarded);
  EXPECT_EQ(Packet("next"), next.packet);
}

TEST(TelemetryPacketTest, ReceivesPacketsOfAnySizeIntoOneBuffer) {
  // A reused buffer reports each packet's own length, including a short packet
  // after a long one.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  const std::vector<char> large(64 * 1024, 'L');
  std::thread writer([&]() {
    EXPECT_TRUE(SendTelemetryPacketBlocking(sender, large).ok());
    EXPECT_TRUE(SendTelemetryPacketBlocking(sender, Packet("short")).ok());
  });

  TelemetryReceiveBuffer buffer;
  std::vector<std::vector<char>> packets;
  const char *last_data = nullptr;
  while (packets.size() < 2) {
    struct pollfd pfd = {.fd = receiver, .events = POLLIN, .revents = 0};
    ASSERT_EQ(1, ::poll(&pfd, 1, 5000));
    absl::StatusOr<TelemetryReceiveResult> received =
        ReceiveTelemetryPacket(receiver, buffer);
    ASSERT_TRUE(received.ok()) << received.status();
    if (received->state == TelemetryReceiveState::kPacket) {
      packets.emplace_back(received->packet.begin(), received->packet.end());
      last_data = received->packet.data();
    }
  }
  writer.join();
  EXPECT_EQ(large, packets[0]);
  EXPECT_EQ(Packet("short"), packets[1]);
  EXPECT_EQ(buffer.Data(), last_data);
}

TEST(TelemetryPacketTest, ReportsWouldBlockWhenTheSocketIsFull) {
  if (!IsPacketSocket()) {
    GTEST_SKIP() << "A send that partly fits on a byte stream waits for the "
                    "rest to fit";
  }
  // A nonblocking send reports a full socket instead of failing, and succeeds
  // again once the receiver drains it.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  const std::vector<char> packet(16 * 1024, 'x');
  size_t sent = 0;
  for (;;) {
    absl::StatusOr<TelemetrySendResult> result =
        SendTelemetryPacket(sender, packet, MSG_DONTWAIT);
    ASSERT_TRUE(result.ok()) << result.status();
    if (*result == TelemetrySendResult::kWouldBlock) {
      break;
    }
    ++sent;
    ASSERT_LT(sent, 1000u) << "Telemetry socket never filled";
  }
  ASSERT_GT(sent, 0u);

  TelemetryReceiveBuffer buffer;
  for (size_t i = 0; i < sent; ++i) {
    ExpectPacket(receiver, buffer, packet);
  }
  ExpectSent(sender, packet, MSG_DONTWAIT);
}

TEST(TelemetryPacketTest, QueuesMorePacketsThanTheDatagramQueueLengthLimit) {
  // Queued packets are bounded by the send buffer, not by
  // net.unix.max_dgram_qlen, whose historical default is 10.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  constexpr size_t kPackets = 64;
  for (size_t i = 0; i < kPackets; ++i) {
    ExpectSent(sockets->process_end.Fd(), Packet(std::to_string(i)),
               MSG_DONTWAIT);
  }
  TelemetryReceiveBuffer buffer;
  for (size_t i = 0; i < kPackets; ++i) {
    ExpectPacket(sockets->stagezero_end.Fd(), buffer,
                 Packet(std::to_string(i)));
  }
}

TEST(TelemetryPacketTest, ConcurrentWritersNeverInterleave) {
  if (!IsPacketSocket()) {
    GTEST_SKIP() << "Concurrent writers can interleave on a byte stream";
  }
  // Packets larger than PIPE_BUF from concurrent writers on one descriptor
  // each arrive whole.
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int sender = sockets->process_end.Fd();
  int receiver = sockets->stagezero_end.Fd();
  constexpr size_t kWriters = 4;
  constexpr size_t kPacketsPerWriter = 50;
  static constexpr std::array<size_t, 3> kSizes = {1, 8 * 1024, 64 * 1024};

  std::vector<std::thread> writers;
  for (size_t writer = 0; writer < kWriters; ++writer) {
    writers.emplace_back([sender, writer]() {
      for (size_t i = 0; i < kPacketsPerWriter; ++i) {
        const std::vector<char> packet(kSizes[i % kSizes.size()],
                                       char('a' + writer));
        EXPECT_TRUE(SendTelemetryPacketBlocking(sender, packet).ok());
      }
    });
  }

  TelemetryReceiveBuffer buffer;
  std::array<size_t, kWriters> received_per_writer = {};
  for (size_t received = 0; received < kWriters * kPacketsPerWriter;) {
    struct pollfd pfd = {.fd = receiver, .events = POLLIN, .revents = 0};
    ASSERT_EQ(1, ::poll(&pfd, 1, 5000))
        << "Timed out after " << received << " packets";
    Received result = Receive(receiver, buffer);
    if (result.state == TelemetryReceiveState::kWouldBlock) {
      continue;
    }
    ASSERT_EQ(TelemetryReceiveState::kPacket, result.state);
    ASSERT_FALSE(result.packet.empty());
    const char tag = result.packet.front();
    ASSERT_TRUE(std::all_of(result.packet.begin(), result.packet.end(),
                            [tag](char c) { return c == tag; }))
        << "Packet of " << result.packet.size() << " bytes mixes writers";
    const size_t writer = size_t(tag - 'a');
    ASSERT_LT(writer, kWriters);
    ++received_per_writer[writer];
    ++received;
  }
  for (auto &writer : writers) {
    writer.join();
  }
  for (size_t count : received_per_writer) {
    EXPECT_EQ(kPacketsPerWriter, count);
  }
}

} // namespace
} // namespace stagezero
