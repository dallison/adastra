// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "proto/telemetry.pb.h"
#include "stagezero/telemetry/telemetry_common.h"
#include "toolbelt/fd.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace stagezero {

class Telemetry;

// Whether TelemetryTestChannel::Create sets STAGEZERO_TELEMETRY_FD to the
// process end.
enum class TelemetryFdEnvironment {
  // Set the variable to the process end and restore the previous value on
  // destruction.
  kSet,
  // Leave the variable as it is.  CreateTelemetry() binds a Telemetry to the
  // process end.
  kLeaveUnchanged,
};

// Plays StageZero's side of a process's telemetry channel in tests.
//
// Create() builds the socket pair and, by default, sets STAGEZERO_TELEMETRY_FD
// to the process end, the way StageZero does before it runs a process.  The
// test then sends commands and receives statuses as StageZero would.
// CreateTelemetry() binds a Telemetry to a duplicate of the process end, so
// the channel keeps the socket.  Destruction closes every descriptor the
// channel still owns and, when the variable was set, restores its previous
// value.
class TelemetryTestChannel {
public:
  static absl::StatusOr<TelemetryTestChannel>
  Create(TelemetryFdEnvironment environment = TelemetryFdEnvironment::kSet);

  TelemetryTestChannel(TelemetryTestChannel &&other) noexcept;
  TelemetryTestChannel &operator=(TelemetryTestChannel &&other) noexcept;
  TelemetryTestChannel(const TelemetryTestChannel &) = delete;
  TelemetryTestChannel &operator=(const TelemetryTestChannel &) = delete;
  ~TelemetryTestChannel();

  // The value Create wrote to STAGEZERO_TELEMETRY_FD.  Empty when the variable
  // was left unchanged.
  const std::string &EnvironmentValue() const { return environment_value_; }

  // The descriptor the process receives commands on and sends statuses on.
  // The channel owns it.
  int ProcessFd() const { return process_fd_.Fd(); }

  // StageZero's end, for tests that send packets SendCommand would refuse.
  int StageZeroFd() const { return stagezero_fd_.Fd(); }

  // A Telemetry that uses a duplicate of the process end.  The channel keeps
  // the original socket and still receives the statuses it sends.
  absl::StatusOr<std::unique_ptr<Telemetry>> CreateTelemetry() const;

  // Closes the process end now.  StageZero's end sees end-of-file.
  void CloseProcessEnd();

  // Closes StageZero's end, as StageZero exiting would.  The process sees
  // end-of-file.
  void CloseStageZeroEnd();

  // Sends one command to the process.
  absl::Status SendCommand(const adastra::proto::telemetry::Command &command);

  // Returns whether a status arrives within 'timeout'.
  bool StatusReadable(
      std::chrono::milliseconds timeout = std::chrono::milliseconds(0)) const;

  // Receives one status, waiting up to 'timeout' for it to arrive.
  absl::StatusOr<adastra::proto::telemetry::Status>
  ReceiveStatus(std::chrono::milliseconds timeout = std::chrono::seconds(5));

  // Receives every status already queued, without waiting.  Empty when none
  // is queued.  A malformed status fails the call.  A closed process end
  // fails the call when nothing is queued; statuses already queued are
  // returned, and the next call reports the closure.
  absl::StatusOr<std::vector<adastra::proto::telemetry::Status>>
  ReceivePendingStatuses();

  // Discards every status the process has sent that has not been received
  // yet, without waiting.
  void DiscardPendingStatusData();

private:
  TelemetryTestChannel() = default;

  void CloseAll();

  toolbelt::FileDescriptor stagezero_fd_;
  toolbelt::FileDescriptor process_fd_;
  TelemetryReceiveBuffer receive_buffer_;
  std::string environment_value_;
  bool restore_environment_ = false;
  std::optional<std::string> previous_environment_;
};

} // namespace stagezero
