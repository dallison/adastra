// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "absl/strings/str_format.h"
#include "flight/client/client.h"
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;

namespace {

// Not the standalone servers' ports, so this can run alongside their tests.
constexpr int kStageZeroPort = 6632;
constexpr int kCapcomPort = 6633;
constexpr int kFlightPort = 6634;

constexpr int64_t kReady = 1;
constexpr int64_t kStopped = 2;

bool WaitFor(const std::function<bool()> &pred,
             std::chrono::milliseconds timeout) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(50ms);
  }
  return pred();
}

void WriteFile(const std::filesystem::path &path, const std::string &text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path) << text;
}

// Whether the servers use Unix sockets or TCP.
enum class Transport { kUnix, kTCP };

// Short, as TEST_TMPDIR can be too long for a socket name.
std::string SocketPrefix() {
  return absl::StrFormat("/tmp/combined_test.%d", ::getpid());
}

// A Flight Director config with one subsystem that is started automatically
// and one that isn't.  The cgroup and variable are sent to StageZero when
// Capcom connects to it.
std::filesystem::path WriteConfig(Transport transport) {
  std::filesystem::path root =
      std::filesystem::path(getenv("TEST_TMPDIR")) / "flight";
  std::filesystem::remove_all(root);
  std::string address =
      transport == Transport::kUnix
          ? absl::StrFormat("unix_socket: \"%s.stagezero\"", SocketPrefix())
          : absl::StrFormat("ip_addr: \"127.0.0.1\" port: %d", kStageZeroPort);
  WriteFile(root / "computes.pb.txt", absl::StrFormat(R"(
compute {
  name: "localhost"
  %s
  cgroups {
    name: "combined_test"
  }
}
var {
  name: "combined_test_var"
  value: "foo"
}
)",
                                                      address));
  for (const char *name : {"autoloop", "loop"}) {
    WriteFile(root / absl::StrFormat("%s.pb.txt", name),
              absl::StrFormat(R"(
subsystem {
  name: "%s"
  static_process {
    name: "%s"
    executable: "${runfiles_dir}/_main/testdata/loop"
    compute: "localhost"
  }
}
interface: "%s"
)",
                              name, name, name));
  }
  WriteFile(root / "autostart.pb.txt", "autostart: \"autoloop\"\n");
  return root;
}

class Combined {
public:
  ~Combined() {
    if (pid_ > 0 && !exit_status_.has_value()) {
      ::kill(pid_, SIGKILL);
      WaitForExit(5s);
    }
    if (notify_ != -1) {
      ::close(notify_);
    }
    // A server that is killed leaves these behind on some systems.
    std::vector<std::filesystem::path> sockets;
    for (auto &entry : std::filesystem::directory_iterator("/tmp")) {
      if (entry.path().string().rfind(SocketPrefix(), 0) == 0) {
        sockets.push_back(entry.path());
      }
    }
    for (auto &path : sockets) {
      std::error_code error;
      std::filesystem::remove(path, error);
    }
  }

  bool Start(const std::filesystem::path &config_root, Transport transport,
             const std::optional<std::string> &early_boot_config =
                 std::nullopt) {
    int notify[2];
    if (::pipe(notify) != 0) {
      return false;
    }
    std::vector<std::string> args = {
        std::filesystem::absolute("combined/adastra").string(),
        absl::StrFormat("--stagezero_port=%d", kStageZeroPort),
        absl::StrFormat("--capcom_port=%d", kCapcomPort),
        absl::StrFormat("--flight_port=%d", kFlightPort),
        absl::StrFormat("--socket_prefix=%s",
                        transport == Transport::kUnix ? SocketPrefix() : ""),
        absl::StrFormat("--config_root_dir=%s", config_root.string()),
        absl::StrFormat("--notify_fd=%d", notify[1]),
        absl::StrFormat("--capcom_log_file=%s/capcom.pb", getenv("TEST_TMPDIR")),
        absl::StrFormat("--logdir=%s", getenv("TEST_TMPDIR")),
        "--log_level=debug",
    };
    if (early_boot_config.has_value()) {
      args.push_back("--early_boot_config=" + *early_boot_config);
    }
    pid_ = ::fork();
    if (pid_ < 0) {
      return false;
    }
    if (pid_ == 0) {
      ::close(notify[0]);
      std::vector<char *> argv;
      for (auto &arg : args) {
        argv.push_back(arg.data());
      }
      argv.push_back(nullptr);
      ::execv(argv[0], argv.data());
      ::_exit(127);
    }
    ::close(notify[1]);
    notify_ = notify[0];
    return true;
  }

  std::optional<int64_t> WaitForNotify(std::chrono::milliseconds timeout) {
    pollfd pfd = {.fd = notify_, .events = POLLIN};
    if (::poll(&pfd, 1, timeout.count()) <= 0) {
      return std::nullopt;
    }
    int64_t val;
    if (::read(notify_, &val, sizeof(val)) != sizeof(val)) {
      return std::nullopt;
    }
    return val;
  }

  void Signal(int sig) { ::kill(pid_, sig); }

  // Returns the exit status, or nullopt if still running at the timeout.
  std::optional<int> WaitForExit(std::chrono::milliseconds timeout) {
    WaitFor(
        [this] {
          int status;
          if (::waitpid(pid_, &status, WNOHANG) == pid_) {
            exit_status_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
          }
          return exit_status_.has_value();
        },
        timeout);
    return exit_status_;
  }

private:
  pid_t pid_ = -1;
  int notify_ = -1;
  std::optional<int> exit_status_;
};

std::optional<adastra::SubsystemStatus>
FindSubsystem(adastra::flight::client::Client &client,
              const std::string &name) {
  absl::StatusOr<std::vector<adastra::SubsystemStatus>> subsystems =
      client.GetSubsystems();
  if (!subsystems.ok()) {
    return std::nullopt;
  }
  for (auto &s : *subsystems) {
    if (s.subsystem == name) {
      return s;
    }
  }
  return std::nullopt;
}

bool IsOnline(adastra::flight::client::Client &client,
              const std::string &name) {
  std::optional<adastra::SubsystemStatus> s = FindSubsystem(client, name);
  return s.has_value() && s->admin_state == adastra::AdminState::kOnline &&
         s->oper_state == adastra::OperState::kOnline;
}

class CombinedTest : public testing::TestWithParam<Transport> {};

TEST_P(CombinedTest, RunsSubsystemsAndStops) {
  Combined combined;
  ASSERT_TRUE(combined.Start(WriteConfig(GetParam()), GetParam()));
  ASSERT_EQ(kReady, combined.WaitForNotify(10s));

  adastra::flight::client::Client client;
  toolbelt::SocketAddress tcp_addr =
      toolbelt::InetAddress("127.0.0.1", kFlightPort);
  toolbelt::SocketAddress unix_addr = SocketPrefix() + ".flight";
  bool use_unix = GetParam() == Transport::kUnix;
  absl::Status init =
      client.Init(use_unix ? unix_addr : tcp_addr, "combined_test");
  ASSERT_TRUE(init.ok()) << init;

  // It only listens on one of them.
  adastra::flight::client::Client other;
  ASSERT_FALSE(other.Init(use_unix ? tcp_addr : unix_addr, "other").ok());

  ASSERT_TRUE(WaitFor([&] { return IsOnline(client, "autoloop"); }, 10s));

  absl::Status status = client.StartSubsystem("loop");
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_TRUE(IsOnline(client, "loop"));

  std::vector<pid_t> pids;
  for (const char *name : {"autoloop", "loop"}) {
    std::optional<adastra::SubsystemStatus> s = FindSubsystem(client, name);
    ASSERT_TRUE(s.has_value());
    ASSERT_EQ(1, s->processes.size());
    ASSERT_TRUE(s->processes[0].running);
    pids.push_back(s->processes[0].pid);
  }

  status = client.StopSubsystem("loop");
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_TRUE(WaitFor([&] { return ::kill(pids[1], 0) != 0; }, 5s));

  client.Close();
  combined.Signal(SIGTERM);
  ASSERT_EQ(kStopped, combined.WaitForNotify(10s));
  ASSERT_EQ(0, combined.WaitForExit(10s));

  // Stopping StageZero kills the processes it started.
  ASSERT_TRUE(WaitFor([&] { return ::kill(pids[0], 0) != 0; }, 5s));

  // The servers remove their socket names if they are in the filesystem.
  for (const char *suffix : {".stagezero", ".capcom", ".flight"}) {
    EXPECT_FALSE(std::filesystem::exists(SocketPrefix() + suffix)) << suffix;
  }
}

// Early boot and Flight Director share a daemon process: starting its
// subsystem picks up the running process, and stopping the subsystem
// leaves it running for early boot to stop at shutdown.
TEST(CombinedUnixTest, SharesEarlyBootDaemonWithFlight) {
  std::filesystem::path root = WriteConfig(Transport::kUnix);
  WriteFile(root / "shared.pb.txt", R"(
subsystem {
  name: "shared"
  static_process {
    name: "shared"
    executable: "${runfiles_dir}/_main/testdata/loop"
    compute: "localhost"
    options {
      daemon: true
    }
  }
}
interface: "shared"
)");
  WriteFile(root / "autostart.pb.txt", "autostart: \"shared\"\n");

  std::filesystem::path early_boot_config =
      std::filesystem::path(getenv("TEST_TMPDIR")) / "early_boot.pb.txt";
  WriteFile(early_boot_config, R"(
processes {
  name: "shared"
  executable: "${runfiles_dir}/_main/testdata/loop"
  options {
    daemon: true
    telemetry_shutdown: false
  }
}
)");

  Combined combined;
  ASSERT_TRUE(combined.Start(root, Transport::kUnix,
                             early_boot_config.string()));
  ASSERT_EQ(kReady, combined.WaitForNotify(10s));

  adastra::flight::client::Client client;
  ASSERT_TRUE(client.Init(SocketPrefix() + ".flight", "combined_test").ok());
  ASSERT_TRUE(WaitFor([&] { return IsOnline(client, "shared"); }, 10s));

  std::optional<adastra::SubsystemStatus> subsystem =
      FindSubsystem(client, "shared");
  ASSERT_TRUE(subsystem.has_value());
  ASSERT_EQ(1, subsystem->processes.size());
  ASSERT_TRUE(subsystem->processes[0].running);
  pid_t pid = subsystem->processes[0].pid;
  ASSERT_GT(pid, 0);
  ASSERT_EQ(0, ::kill(pid, 0));

  // Stopping the subsystem leaves the early boot daemon running.
  ASSERT_TRUE(client.StopSubsystem("shared").ok());
  ASSERT_TRUE(WaitFor([&] { return !IsOnline(client, "shared"); }, 5s));
  EXPECT_EQ(0, ::kill(pid, 0));

  // Starting it again picks up the same process.
  ASSERT_TRUE(client.StartSubsystem("shared").ok());
  ASSERT_TRUE(WaitFor([&] { return IsOnline(client, "shared"); }, 10s));
  subsystem = FindSubsystem(client, "shared");
  ASSERT_TRUE(subsystem.has_value());
  ASSERT_EQ(1, subsystem->processes.size());
  EXPECT_EQ(pid, subsystem->processes[0].pid);

  client.Close();
  combined.Signal(SIGTERM);
  ASSERT_EQ(kStopped, combined.WaitForNotify(10s));
  ASSERT_EQ(0, combined.WaitForExit(10s));
  ASSERT_TRUE(WaitFor([&] { return ::kill(pid, 0) != 0; }, 5s));
}

// A server that is killed can't remove its socket names, which mustn't stop
// the next one from starting.
TEST(CombinedUnixTest, RestartsAfterBeingKilled) {
  std::filesystem::path config = WriteConfig(Transport::kUnix);
  Combined killed;
  ASSERT_TRUE(killed.Start(config, Transport::kUnix));
  ASSERT_EQ(kReady, killed.WaitForNotify(10s));
  killed.Signal(SIGKILL);
  ASSERT_TRUE(killed.WaitForExit(5s).has_value());

  Combined combined;
  ASSERT_TRUE(combined.Start(config, Transport::kUnix));
  ASSERT_EQ(kReady, combined.WaitForNotify(10s));

  // A second one can't take over from one that is running.
  Combined second;
  ASSERT_TRUE(second.Start(config, Transport::kUnix));
  ASSERT_EQ(1, second.WaitForExit(10s));

  adastra::flight::client::Client client;
  absl::Status status = client.Init(SocketPrefix() + ".flight", "test");
  ASSERT_TRUE(status.ok()) << status;
  client.Close();
  combined.Signal(SIGTERM);
  ASSERT_EQ(0, combined.WaitForExit(10s));
}

INSTANTIATE_TEST_SUITE_P(Transports, CombinedTest,
                         testing::Values(Transport::kUnix, Transport::kTCP),
                         [](const auto &info) {
                           return info.param == Transport::kUnix ? "Unix"
                                                                 : "TCP";
                         });

} // namespace
