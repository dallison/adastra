// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry.h"

#include "co/coroutine.h"
#include "proto/telemetry.pb.h"
#include "stagezero/telemetry/telemetry_common.h"
#include "stagezero/telemetry/telemetry_fd.h"
#include "stagezero/telemetry/telemetry_test_utils.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace stagezero {
namespace {

adastra::proto::telemetry::Status MakeStatus(int exit_code) {
  adastra::proto::telemetry::Status status;
  adastra::proto::telemetry::ShutdownCommand payload;
  payload.set_exit_code(exit_code);
  EXPECT_TRUE(adastra::PackAny(payload, status.mutable_status()));
  return status;
}

int ExitCode(const adastra::proto::telemetry::Status &status) {
  adastra::proto::telemetry::ShutdownCommand unpacked;
  EXPECT_TRUE(adastra::UnpackAny(status.status(), &unpacked));
  return unpacked.exit_code();
}

void ExpectExitCode(TelemetryTestChannel &channel, int exit_code) {
  absl::StatusOr<adastra::proto::telemetry::Status> status =
      channel.ReceiveStatus();
  ASSERT_TRUE(status.ok()) << status.status();
  EXPECT_EQ(exit_code, ExitCode(*status));
}

class TelemetryTest : public ::testing::Test {
protected:
  void SetUp() override { ::unsetenv(kTelemetryFdEnvVar); }
  void TearDown() override { ::unsetenv(kTelemetryFdEnvVar); }
};

TEST_F(TelemetryTest, IsClosedWithoutEnvironment) {
  Telemetry telemetry;
  EXPECT_FALSE(telemetry.IsOpen());
  EXPECT_FALSE(telemetry.SendStatus(MakeStatus(1)).ok());
}

TEST_F(TelemetryTest, IsClosedWithInvalidEnvironment) {
  ASSERT_EQ(0, ::setenv(kTelemetryFdEnvVar, "not-a-number", 1));
  Telemetry telemetry;
  EXPECT_FALSE(telemetry.IsOpen());
}

// The environment constructor sends on a close-on-exec duplicate and leaves
// the published descriptor open.
TEST_F(TelemetryTest, EnvironmentConstructorOwnsADuplicate) {
  absl::StatusOr<TelemetryTestChannel> channel = TelemetryTestChannel::Create();
  ASSERT_TRUE(channel.ok()) << channel.status();
  const int process_fd = channel->ProcessFd();
  {
    Telemetry telemetry;
    ASSERT_TRUE(telemetry.IsOpen());
    EXPECT_NE(process_fd, telemetry.Fd());
    EXPECT_NE(0, ::fcntl(telemetry.Fd(), F_GETFD) & FD_CLOEXEC);
    EXPECT_NE(0, ::fcntl(process_fd, F_GETFD) & FD_CLOEXEC);
    ASSERT_TRUE(telemetry.SendStatus(MakeStatus(3)).ok());
    ExpectExitCode(*channel, 3);
  }
  EXPECT_NE(-1, ::fcntl(process_fd, F_GETFD));
}

// Create(fd) uses a duplicate of the caller's socket and ignores the
// environment.
TEST_F(TelemetryTest, CreateFromFdOwnsADuplicate) {
  ASSERT_EQ(0, ::setenv(kTelemetryFdEnvVar, "not-a-number", 1));
  absl::StatusOr<TelemetryTestChannel> channel =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  ASSERT_TRUE(channel.ok()) << channel.status();
  const int process_fd = channel->ProcessFd();

  absl::StatusOr<std::unique_ptr<Telemetry>> telemetry =
      channel->CreateTelemetry();
  ASSERT_TRUE(telemetry.ok()) << telemetry.status();
  EXPECT_NE(process_fd, (*telemetry)->Fd());

  ASSERT_TRUE((*telemetry)->SendStatus(MakeStatus(11)).ok());
  ExpectExitCode(*channel, 11);

  telemetry->reset();
  EXPECT_NE(-1, ::fcntl(process_fd, F_GETFD));
  EXPECT_EQ(process_fd, channel->ProcessFd());
}

TEST_F(TelemetryTest, CreateFromFdKeepsSocketsSeparate) {
  absl::StatusOr<TelemetryTestChannel> first =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  absl::StatusOr<TelemetryTestChannel> second =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  ASSERT_TRUE(first.ok() && second.ok());
  absl::StatusOr<std::unique_ptr<Telemetry>> first_telemetry =
      first->CreateTelemetry();
  absl::StatusOr<std::unique_ptr<Telemetry>> second_telemetry =
      second->CreateTelemetry();
  ASSERT_TRUE(first_telemetry.ok() && second_telemetry.ok());

  ASSERT_TRUE((*first_telemetry)->SendStatus(MakeStatus(1)).ok());
  ASSERT_TRUE((*second_telemetry)->SendStatus(MakeStatus(2)).ok());

  ExpectExitCode(*first, 1);
  ExpectExitCode(*second, 2);
}

TEST_F(TelemetryTest, CreateFromFdRejectsNonSocket) {
  toolbelt::FileDescriptor fd(::open("/dev/null", O_RDONLY));
  ASSERT_TRUE(fd.Valid());
  absl::StatusOr<std::unique_ptr<Telemetry>> telemetry = Telemetry::Create(fd);
  ASSERT_FALSE(telemetry.ok());
  EXPECT_NE(std::string::npos,
            telemetry.status().message().find("is not a socket"));
}

TEST_F(TelemetryTest, CreateFromFdRejectsInvalidFd) {
  EXPECT_FALSE(Telemetry::Create(toolbelt::FileDescriptor()).ok());
}

struct RecordedCommand : public TelemetryCommand {
  explicit RecordedCommand(int exit_code) : exit_code(exit_code) {}
  int exit_code;
};

// Records the exit code of each shutdown command instead of exiting, and
// shuts telemetry down after 'expected' commands.
class RecordingModule : public TelemetryModule {
public:
  RecordingModule(Telemetry &telemetry, size_t expected)
      : TelemetryModule(telemetry, "recording"), expected_(expected) {}

  absl::StatusOr<std::unique_ptr<TelemetryCommand>>
  ParseCommand(const adastra::proto::telemetry::Command &command) override {
    adastra::proto::telemetry::ShutdownCommand shutdown;
    if (!adastra::UnpackAny(command.command(), &shutdown)) {
      return nullptr;
    }
    return std::make_unique<RecordedCommand>(shutdown.exit_code());
  }

  absl::Status HandleCommand(std::unique_ptr<TelemetryCommand> command,
                             co::Coroutine *c) override {
    auto *recorded = static_cast<RecordedCommand *>(command.get());
    exit_codes.push_back(recorded->exit_code);
    adastra::proto::telemetry::Status reply = MakeStatus(recorded->exit_code);
    if (absl::Status status = telemetry_.SendStatus(reply, c); !status.ok()) {
      return status;
    }
    if (exit_codes.size() == expected_) {
      telemetry_.Shutdown();
    }
    return absl::OkStatus();
  }

  std::vector<int> exit_codes;

private:
  size_t expected_;
};

// Commands sent by StageZero reach the process's modules in order, and
// statuses sent from a module reach StageZero.
TEST_F(TelemetryTest, DeliversCommandsToModules) {
  absl::StatusOr<TelemetryTestChannel> channel =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  ASSERT_TRUE(channel.ok()) << channel.status();
  co::CoroutineScheduler scheduler;
  absl::StatusOr<std::unique_ptr<Telemetry>> telemetry =
      Telemetry::Create(toolbelt::FileDescriptor(channel->ProcessFd(), false),
                        scheduler);
  ASSERT_TRUE(telemetry.ok()) << telemetry.status();

  constexpr int kCommands = 3;
  auto module = std::make_shared<RecordingModule>(**telemetry, kCommands);
  (*telemetry)->AddModule(module);
  for (int i = 0; i < kCommands; i++) {
    ASSERT_TRUE(channel->SendCommand(ShutdownCommand(i, 0).AsProto()).ok());
  }

  (*telemetry)->Run();
  scheduler.Run();

  EXPECT_EQ((std::vector<int>{0, 1, 2}), module->exit_codes);
  absl::StatusOr<std::vector<adastra::proto::telemetry::Status>> statuses =
      channel->ReceivePendingStatuses();
  ASSERT_TRUE(statuses.ok()) << statuses.status();
  ASSERT_EQ(size_t(kCommands), statuses->size());
  for (int i = 0; i < kCommands; i++) {
    EXPECT_EQ(i, ExitCode((*statuses)[i]));
  }
}

// The command loop ends when StageZero closes its end.
TEST_F(TelemetryTest, StopsWhenStageZeroCloses) {
  absl::StatusOr<TelemetryTestChannel> channel =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  ASSERT_TRUE(channel.ok()) << channel.status();
  co::CoroutineScheduler scheduler;
  absl::StatusOr<std::unique_ptr<Telemetry>> telemetry =
      Telemetry::Create(toolbelt::FileDescriptor(channel->ProcessFd(), false),
                        scheduler);
  ASSERT_TRUE(telemetry.ok()) << telemetry.status();
  channel->CloseStageZeroEnd();

  (*telemetry)->Run();
  scheduler.Run();
}

TEST_F(TelemetryTest, ChannelRestoresEnvironment) {
  ASSERT_EQ(0, ::setenv(kTelemetryFdEnvVar, "previous", 1));
  {
    absl::StatusOr<TelemetryTestChannel> channel =
        TelemetryTestChannel::Create();
    ASSERT_TRUE(channel.ok()) << channel.status();
    EXPECT_EQ(channel->EnvironmentValue(), ::getenv(kTelemetryFdEnvVar));
    EXPECT_EQ(std::to_string(channel->ProcessFd()), channel->EnvironmentValue());
  }
  EXPECT_STREQ("previous", ::getenv(kTelemetryFdEnvVar));
}

TEST_F(TelemetryTest, ChannelReportsClosureAfterQueuedStatuses) {
  absl::StatusOr<TelemetryTestChannel> channel =
      TelemetryTestChannel::Create(TelemetryFdEnvironment::kLeaveUnchanged);
  ASSERT_TRUE(channel.ok()) << channel.status();
  ASSERT_TRUE(SendTelemetryMessage(MakeStatus(4), channel->ProcessFd()).ok());
  channel->CloseProcessEnd();

  absl::StatusOr<std::vector<adastra::proto::telemetry::Status>> statuses =
      channel->ReceivePendingStatuses();
  ASSERT_TRUE(statuses.ok()) << statuses.status();
  ASSERT_EQ(1u, statuses->size());
  EXPECT_EQ(4, ExitCode((*statuses)[0]));
  EXPECT_FALSE(channel->ReceivePendingStatuses().ok());
}

} // namespace
} // namespace stagezero
