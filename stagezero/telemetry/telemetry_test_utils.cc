// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry_test_utils.h"

#include "absl/strings/str_format.h"
#include "stagezero/telemetry/telemetry.h"
#include "stagezero/telemetry/telemetry_fd.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <utility>

namespace stagezero {
namespace {

int RemainingMillis(std::chrono::steady_clock::time_point deadline) {
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now());
  return remaining.count() > 0 ? int(remaining.count()) : 0;
}

bool WaitReadable(int fd, int timeout_millis) {
  struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
  int n = 0;
  do {
    n = ::poll(&pfd, 1, timeout_millis);
  } while (n == -1 && errno == EINTR);
  return n == 1;
}

} // namespace

absl::StatusOr<TelemetryTestChannel>
TelemetryTestChannel::Create(TelemetryFdEnvironment environment) {
  TelemetryTestChannel channel;
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  if (!sockets.ok()) {
    return sockets.status();
  }
  channel.stagezero_fd_ = std::move(sockets->stagezero_end);
  channel.process_fd_ = std::move(sockets->process_end);
  if (environment == TelemetryFdEnvironment::kLeaveUnchanged) {
    return channel;
  }

  if (const char *previous = ::getenv(kTelemetryFdEnvVar); previous != nullptr) {
    channel.previous_environment_ = previous;
  }
  channel.environment_value_ = absl::StrFormat("%d", channel.process_fd_.Fd());
  if (::setenv(kTelemetryFdEnvVar, channel.environment_value_.c_str(), 1) !=
      0) {
    return absl::InternalError(absl::StrFormat(
        "Failed to set %s: %s", kTelemetryFdEnvVar, strerror(errno)));
  }
  channel.restore_environment_ = true;
  return channel;
}

TelemetryTestChannel::TelemetryTestChannel(
    TelemetryTestChannel &&other) noexcept {
  *this = std::move(other);
}

TelemetryTestChannel &
TelemetryTestChannel::operator=(TelemetryTestChannel &&other) noexcept {
  if (this != &other) {
    CloseAll();
    stagezero_fd_ = std::move(other.stagezero_fd_);
    process_fd_ = std::move(other.process_fd_);
    receive_buffer_ = std::move(other.receive_buffer_);
    environment_value_ = std::move(other.environment_value_);
    restore_environment_ = std::exchange(other.restore_environment_, false);
    previous_environment_ =
        std::exchange(other.previous_environment_, std::nullopt);
  }
  return *this;
}

TelemetryTestChannel::~TelemetryTestChannel() { CloseAll(); }

void TelemetryTestChannel::CloseAll() {
  CloseStageZeroEnd();
  CloseProcessEnd();
  if (restore_environment_) {
    if (previous_environment_.has_value()) {
      ::setenv(kTelemetryFdEnvVar, previous_environment_->c_str(), 1);
    } else {
      ::unsetenv(kTelemetryFdEnvVar);
    }
    restore_environment_ = false;
  }
}

absl::StatusOr<std::unique_ptr<Telemetry>>
TelemetryTestChannel::CreateTelemetry() const {
  return Telemetry::Create(process_fd_);
}

void TelemetryTestChannel::CloseProcessEnd() { process_fd_.Close(); }

void TelemetryTestChannel::CloseStageZeroEnd() { stagezero_fd_.Close(); }

absl::Status TelemetryTestChannel::SendCommand(
    const adastra::proto::telemetry::Command &command) {
  if (!stagezero_fd_.Valid()) {
    return absl::FailedPreconditionError("Telemetry test channel is closed");
  }
  return SendTelemetryMessage(command, stagezero_fd_.Fd());
}

bool TelemetryTestChannel::StatusReadable(
    std::chrono::milliseconds timeout) const {
  return stagezero_fd_.Valid() &&
         WaitReadable(stagezero_fd_.Fd(), int(timeout.count()));
}

absl::StatusOr<adastra::proto::telemetry::Status>
TelemetryTestChannel::ReceiveStatus(std::chrono::milliseconds timeout) {
  if (!stagezero_fd_.Valid()) {
    return absl::FailedPreconditionError("Telemetry test channel is closed");
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    if (!WaitReadable(stagezero_fd_.Fd(), RemainingMillis(deadline))) {
      return absl::DeadlineExceededError(
          "Timed out waiting for telemetry status");
    }
    absl::StatusOr<TelemetryReceiveResult> received =
        ReceiveTelemetryPacket(stagezero_fd_.Fd(), receive_buffer_);
    if (!received.ok()) {
      return received.status();
    }
    switch (received->state) {
    case TelemetryReceiveState::kWouldBlock:
      continue;
    case TelemetryReceiveState::kClosed:
      return absl::UnavailableError("Telemetry status channel closed");
    case TelemetryReceiveState::kPacket:
      break;
    }
    adastra::proto::telemetry::Status status;
    if (!status.ParseFromArray(received->packet.data(),
                               int(received->packet.size()))) {
      return absl::DataLossError("Failed to parse telemetry status");
    }
    return status;
  }
}

absl::StatusOr<std::vector<adastra::proto::telemetry::Status>>
TelemetryTestChannel::ReceivePendingStatuses() {
  if (!stagezero_fd_.Valid()) {
    return absl::FailedPreconditionError("Telemetry test channel is closed");
  }
  std::vector<adastra::proto::telemetry::Status> statuses;
  while (StatusReadable()) {
    absl::StatusOr<adastra::proto::telemetry::Status> status =
        ReceiveStatus(std::chrono::milliseconds(0));
    if (absl::IsDeadlineExceeded(status.status())) {
      // Only part of a length-prefixed packet has arrived.
      return statuses;
    }
    if (!status.ok()) {
      // The peer closing leaves this socket readable after the last packet.
      // Keep the statuses already taken; the next call reports the closure
      // once nothing is left.
      if (!statuses.empty() && absl::IsUnavailable(status.status())) {
        return statuses;
      }
      return status.status();
    }
    statuses.push_back(std::move(*status));
  }
  return statuses;
}

void TelemetryTestChannel::DiscardPendingStatusData() {
  if (!stagezero_fd_.Valid()) {
    return;
  }
  for (;;) {
    absl::StatusOr<TelemetryReceiveResult> received =
        ReceiveTelemetryPacket(stagezero_fd_.Fd(), receive_buffer_);
    if (received.ok() && received->state != TelemetryReceiveState::kPacket) {
      return;
    }
    if (!received.ok() && !absl::IsOutOfRange(received.status())) {
      return;
    }
  }
}

} // namespace stagezero
