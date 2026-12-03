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

// A Flight Director config with one subsystem that is started automatically
// and one that isn't.  The cgroup and variable are sent to StageZero when
// Capcom connects to it.
std::filesystem::path WriteConfig() {
  std::filesystem::path root =
      std::filesystem::path(getenv("TEST_TMPDIR")) / "flight";
  std::filesystem::remove_all(root);
  WriteFile(root / "computes.pb.txt", absl::StrFormat(R"(
compute {
  name: "localhost"
  ip_addr: "127.0.0.1"
  port: %d
  cgroups {
    name: "combined_test"
  }
}
var {
  name: "combined_test_var"
  value: "foo"
}
)",
                                                      kStageZeroPort));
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
  }

  bool Start(const std::filesystem::path &config_root) {
    int notify[2];
    if (::pipe(notify) != 0) {
      return false;
    }
    std::vector<std::string> args = {
        std::filesystem::absolute("combined/adastra").string(),
        absl::StrFormat("--stagezero_port=%d", kStageZeroPort),
        absl::StrFormat("--capcom_port=%d", kCapcomPort),
        absl::StrFormat("--flight_port=%d", kFlightPort),
        absl::StrFormat("--config_root_dir=%s", config_root.string()),
        absl::StrFormat("--notify_fd=%d", notify[1]),
        absl::StrFormat("--capcom_log_file=%s/capcom.pb", getenv("TEST_TMPDIR")),
        absl::StrFormat("--logdir=%s", getenv("TEST_TMPDIR")),
        "--log_level=debug",
    };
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

TEST(CombinedTest, RunsSubsystemsAndStops) {
  Combined combined;
  ASSERT_TRUE(combined.Start(WriteConfig()));
  ASSERT_EQ(kReady, combined.WaitForNotify(10s));

  adastra::flight::client::Client client;
  ASSERT_TRUE(client
                  .Init(toolbelt::InetAddress("127.0.0.1", kFlightPort),
                        "combined_test")
                  .ok());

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
}

} // namespace
