// Portions of this file are contributed by General Motors.

#pragma once

// Helpers for the telemetry socket a process receives from StageZero.
//
// StageZero leaves the socket open across the exec of the process, which
// finds it through STAGEZERO_TELEMETRY_FD.  The process then marks it
// close-on-exec so that programs it runs don't inherit it.  Validation
// catches a stale variable whose descriptor number was reused by an unrelated
// descriptor.

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace stagezero {

inline constexpr char kTelemetryFdEnvVar[] = "STAGEZERO_TELEMETRY_FD";

// Returns whether STAGEZERO_TELEMETRY_FD is set.
bool HasTelemetryFdEnvironment();

// Returns an error unless 'fd' is an open AF_UNIX socket of the type used for
// telemetry on this platform.
absl::Status ValidateTelemetryFd(int fd);

// Gets the telemetry socket named by STAGEZERO_TELEMETRY_FD and validates it.
// The caller does not own the returned descriptor.
absl::StatusOr<int> GetTelemetryFdFromEnvironment();

// Marks the telemetry socket close-on-exec.
absl::Status SetTelemetryFdCloseOnExec(int fd);

} // namespace stagezero
