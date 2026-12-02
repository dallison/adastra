// Portions of this file are contributed by General Motors.

#include "stagezero/telemetry/telemetry_fd.h"
#include "stagezero/telemetry/telemetry_common.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace stagezero {
namespace {

class TelemetryFdTest : public testing::Test {
protected:
  void SetUp() override { unsetenv(kTelemetryFdEnvVar); }
  void TearDown() override { unsetenv(kTelemetryFdEnvVar); }

  static void PublishFd(int fd) {
    ASSERT_EQ(0, setenv(kTelemetryFdEnvVar, std::to_string(fd).c_str(), 1));
  }
};

void ExpectErrorContaining(const absl::Status &status,
                           const std::string &text) {
  EXPECT_FALSE(status.ok());
  EXPECT_NE(std::string::npos, status.message().find(text)) << status;
}

TEST_F(TelemetryFdTest, DetectsEnvironmentPresence) {
  EXPECT_FALSE(HasTelemetryFdEnvironment());
  ASSERT_EQ(0, setenv(kTelemetryFdEnvVar, "configured", 1));
  EXPECT_TRUE(HasTelemetryFdEnvironment());
}

TEST_F(TelemetryFdTest, AcceptsTelemetrySocket) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  PublishFd(sockets->process_end.Fd());

  absl::StatusOr<int> fd = GetTelemetryFdFromEnvironment();
  ASSERT_TRUE(fd.ok()) << fd.status();
  EXPECT_EQ(sockets->process_end.Fd(), *fd);
}

TEST_F(TelemetryFdTest, SetsCloseOnExec) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  int fd = sockets->process_end.Fd();
  ASSERT_EQ(0, fcntl(fd, F_GETFD) & FD_CLOEXEC);
  ASSERT_TRUE(SetTelemetryFdCloseOnExec(fd).ok());
  EXPECT_NE(0, fcntl(fd, F_GETFD) & FD_CLOEXEC);
}

TEST_F(TelemetryFdTest, RejectsMissingEnvironment) {
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "not available");
}

TEST_F(TelemetryFdTest, RejectsNegativeDescriptor) {
  ASSERT_EQ(0, setenv(kTelemetryFdEnvVar, "-1", 1));
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "Invalid telemetry file descriptor");
}

TEST_F(TelemetryFdTest, RejectsMalformedEnvironment) {
  ASSERT_EQ(0, setenv(kTelemetryFdEnvVar, "not-an-fd", 1));
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "Failed to parse");
}

// The old two-descriptor 'read:write' format must not be read as its first
// descriptor.
TEST_F(TelemetryFdTest, RejectsTwoDescriptorFormat) {
  ASSERT_EQ(0, setenv(kTelemetryFdEnvVar, "12:13", 1));
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "Failed to parse");
}

TEST_F(TelemetryFdTest, CloseOnExecRejectsClosedDescriptor) {
  int fds[2];
  ASSERT_EQ(0, pipe(fds));
  close(fds[0]);
  close(fds[1]);
  ExpectErrorContaining(SetTelemetryFdCloseOnExec(fds[0]),
                        "Failed to get telemetry fd");
}

TEST_F(TelemetryFdTest, RejectsClosedDescriptor) {
  absl::StatusOr<TelemetrySocketPair> sockets = CreateTelemetrySocketPair();
  ASSERT_TRUE(sockets.ok()) << sockets.status();
  PublishFd(sockets->process_end.Fd());
  sockets->process_end.Close();
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "Invalid telemetry fd");
}

TEST_F(TelemetryFdTest, RejectsPipe) {
  int fds[2];
  ASSERT_EQ(0, pipe(fds));
  toolbelt::FileDescriptor read_end(fds[0]);
  toolbelt::FileDescriptor write_end(fds[1]);
  PublishFd(write_end.Fd());
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "is not a socket");
}

TEST_F(TelemetryFdTest, RejectsSocketOfTheWrongType) {
  int sockets[2];
  ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets));
  toolbelt::FileDescriptor first(sockets[0]);
  toolbelt::FileDescriptor second(sockets[1]);
  PublishFd(second.Fd());
  ExpectErrorContaining(GetTelemetryFdFromEnvironment().status(),
                        "is not an AF_UNIX socket of type");
}

} // namespace
} // namespace stagezero
