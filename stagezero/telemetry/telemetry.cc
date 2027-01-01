// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry.h"
#include "stagezero/telemetry/telemetry_fd.h"

#include "absl/strings/str_format.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>

namespace stagezero {

namespace {

// Another owner of 'fd', such as the environment or a test, may close it
// independently, so each Telemetry owns a duplicate.
absl::StatusOr<toolbelt::FileDescriptor> DuplicateTelemetryFd(int fd) {
  if (absl::Status status = ValidateTelemetryFd(fd); !status.ok()) {
    return status;
  }
  toolbelt::FileDescriptor duplicate(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
  if (!duplicate.Valid()) {
    return absl::InternalError(absl::StrFormat(
        "Failed to duplicate telemetry fd %d: %s", fd, strerror(errno)));
  }
  return duplicate;
}

} // namespace

toolbelt::FileDescriptor Telemetry::EnvironmentFd() {
  if (!HasTelemetryFdEnvironment()) {
    return {};
  }
  absl::StatusOr<int> fd = GetTelemetryFdFromEnvironment();
  if (!fd.ok()) {
    std::cerr << "Telemetry is unavailable: " << fd.status().message()
              << std::endl;
    return {};
  }
  if (absl::Status status = SetTelemetryFdCloseOnExec(*fd); !status.ok()) {
    std::cerr << "Telemetry is unavailable: " << status.message() << std::endl;
    return {};
  }
  absl::StatusOr<toolbelt::FileDescriptor> duplicate = DuplicateTelemetryFd(*fd);
  if (!duplicate.ok()) {
    std::cerr << "Telemetry is unavailable: " << duplicate.status().message()
              << std::endl;
    return {};
  }
  return std::move(*duplicate);
}

absl::StatusOr<std::unique_ptr<Telemetry>>
Telemetry::Create(const toolbelt::FileDescriptor &fd) {
  absl::StatusOr<toolbelt::FileDescriptor> duplicate =
      DuplicateTelemetryFd(fd.Fd());
  if (!duplicate.ok()) {
    return duplicate.status();
  }
  return std::unique_ptr<Telemetry>(
      new Telemetry(FromFd{}, std::move(*duplicate), nullptr, nullptr));
}

absl::StatusOr<std::unique_ptr<Telemetry>> Telemetry::Create(
    const toolbelt::FileDescriptor &fd, co::CoroutineScheduler &scheduler,
    absl::flat_hash_set<std::unique_ptr<co::Coroutine>> *coroutines) {
  absl::StatusOr<toolbelt::FileDescriptor> duplicate =
      DuplicateTelemetryFd(fd.Fd());
  if (!duplicate.ok()) {
    return duplicate.status();
  }
  return std::unique_ptr<Telemetry>(
      new Telemetry(FromFd{}, std::move(*duplicate), &scheduler, coroutines));
}

Telemetry::Telemetry(
    FromFd, toolbelt::FileDescriptor fd, co::CoroutineScheduler *scheduler,
    absl::flat_hash_set<std::unique_ptr<co::Coroutine>> *coroutines) {
  if (scheduler == nullptr) {
    Init(std::move(fd), local_scheduler_, &local_coroutines_);
  } else {
    Init(std::move(fd), *scheduler, coroutines);
  }
}

void Telemetry::Init(
    toolbelt::FileDescriptor fd, co::CoroutineScheduler &scheduler,
    absl::flat_hash_set<std::unique_ptr<co::Coroutine>> *coroutines) {
  fd_ = std::move(fd);

  // Set up the shutdown trigger.
  if (absl::Status status = shutdown_fd_.Open(); !status.ok()) {
    std::cerr << "Failed to open shutdown trigger: " << status.message()
              << std::endl;
  }
  scheduler_ = &scheduler;
  if (coroutines == nullptr) {
    coroutines_ = &local_coroutines_;
  } else {
    coroutines_ = coroutines;
  }

  local_scheduler_.SetCompletionCallback(
      [this](co::Coroutine *c) { local_coroutines_.erase(c); });
}

bool Telemetry::Wait(co::Coroutine *c) {
  int fd = c->Wait(std::vector<int>{fd_.Fd(), shutdown_fd_.GetPollFd().Fd()}, POLLIN);
  if (fd == shutdown_fd_.GetPollFd().Fd()) {
    return false;
  }
  return true;
}

absl::Status Telemetry::HandleCommand(co::Coroutine *c) {
  if (!Wait(c)) {
    running_ = false;
    return absl::OkStatus();
  }

  absl::StatusOr<TelemetryReceiveResult> received =
      ReceiveTelemetryPacket(fd_.Fd(), receive_buffer_);
  if (!received.ok()) {
    // An oversized command has already been discarded, so only that error
    // leaves the socket usable.
    if (!absl::IsOutOfRange(received.status())) {
      running_ = false;
    }
    return received.status();
  }
  if (received->state == TelemetryReceiveState::kWouldBlock) {
    return absl::OkStatus();
  }
  if (received->state == TelemetryReceiveState::kClosed) {
    running_ = false;
    return absl::InternalError("Telemetry socket closed by StageZero");
  }

  adastra::proto::telemetry::Command command;
  if (!command.ParseFromArray(received->packet.data(),
                              int(received->packet.size()))) {
    return absl::InternalError("Failed to parse command message");
  }

  // Pass this to all modules asking them to parse it.
  for (auto & [ name, module ] : modules_) {
    absl::StatusOr<std::unique_ptr<TelemetryCommand>> cmd =
        module->ParseCommand(command);
    if (!cmd.ok()) {
      return cmd.status();
    }
    if (*cmd != nullptr) {
      // Command is known to module, ask it to handle it.
      return module->HandleCommand(std::move(*cmd), c);
    }
  }
  return absl::InternalError("Unknown telemetry command");
}

void Telemetry::CallEvery(std::chrono::nanoseconds period,
                          std::function<void(co::Coroutine *)> callback) {
  AddCoroutine(std::make_unique<co::Coroutine>(*scheduler_, [
    this, period, callback = std::move(callback)
  ](co::Coroutine * c) {
    // Two coroutines can't wait for the same fd, so we duplicate the shutdown
    // fd.
    toolbelt::FileDescriptor shutdown_fd(dup(shutdown_fd_.GetPollFd().Fd()));
    while (running_) {
      int fd = c->Wait(shutdown_fd.Fd(), POLLIN, period.count());
      if (fd == shutdown_fd.Fd()) {
        running_ = false;
        break;
      }
      callback(c);
    }
  }));
}

void Telemetry::CallAfter(std::chrono::nanoseconds timeout,
                          std::function<void(co::Coroutine *)> callback) {
  AddCoroutine(std::make_unique<co::Coroutine>(*scheduler_, [
    this, timeout, callback = std::move(callback)
  ](co::Coroutine * c) {
    // Two coroutines can't wait for the same fd, so we duplicate the shutdown
    // fd.
    toolbelt::FileDescriptor shutdown_fd(dup(shutdown_fd_.GetPollFd().Fd()));
    int fd = c->Wait(shutdown_fd.Fd(), POLLIN, timeout.count());
    if (fd == shutdown_fd.Fd()) {
      running_ = false;
      return;
    }
    callback(c);
  }));
}

void Telemetry::Run() {
  running_ = true;
  AddCoroutine(
      std::make_unique<co::Coroutine>(*scheduler_, [this](co::Coroutine *c) {
        running_ = true;
        while (running_) {
          absl::Status status = HandleCommand(c);
          if (!status.ok()) {
            std::cerr << "Failed to handle telemetry command: "
                      << status.message() << std::endl;
          }
        }
      }));

  // If we are using our own scheduler, run it.  Otherwise the scheduler passed
  // to Run() will be used.
  if (scheduler_ == &local_scheduler_) {
    scheduler_->Run();
  }
}

// System telemetry module.
absl::StatusOr<std::unique_ptr<TelemetryCommand>> SystemTelemetry::ParseCommand(
    const adastra::proto::telemetry::Command &command) {
  if (adastra::IsAny<adastra::proto::telemetry::ShutdownCommand>(
          command.command())) {
    adastra::proto::telemetry::ShutdownCommand shutdown;
    if (!adastra::UnpackAny(command.command(), &shutdown)) {
      return absl::InternalError("Failed to unpack shutdown command");
    }
    return std::make_unique<ShutdownCommand>(
        ShutdownCommand(shutdown.exit_code(), shutdown.timeout_seconds()));
  }
  return nullptr;
}

absl::Status
SystemTelemetry::HandleCommand(std::unique_ptr<TelemetryCommand> command,
                               co::Coroutine *c) {
  switch (command->Code()) {
  case SystemTelemetry::kShutdownCommand: {
    auto shutdown = dynamic_cast<ShutdownCommand *>(command.get());
    exit(shutdown->exit_code);
    break;
  }

  default:
    return absl::InternalError(absl::StrFormat(
        "Unknown system telemetry command code: %d", command->Code()));
  }
  return absl::OkStatus();
}

absl::Status
Telemetry::SendStatus(const adastra::proto::telemetry::Status &status,
                      co::Coroutine *c) {
  if (!fd_.Valid()) {
    return absl::FailedPreconditionError("Telemetry is not open");
  }
  return SendTelemetryMessage(status, fd_.Fd(), c);
}

} // namespace stagezero
