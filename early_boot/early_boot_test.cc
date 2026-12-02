// Copyright 2026 General Motors
// All Rights Reserved
// See LICENSE file for licensing information.

#include "absl/strings/str_format.h"
#include "capcom/client/client.h"
#include "common/event.h"
#include "toolbelt/sockets.h"
#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>
#endif

namespace {

using namespace std::chrono_literals;

// There is a small window between closing the socket and the server binding
// the port in which something else could take it.
int PickFreePort() {
  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    return -1;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  socklen_t len = sizeof(addr);
  int port = -1;
  if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
      ::getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) == 0) {
    port = ntohs(addr.sin_port);
  }
  ::close(s);
  return port;
}

std::filesystem::path TestTmpDir() {
  if (const char *dir = std::getenv("TEST_TMPDIR")) {
    return dir;
  }
  return std::filesystem::temp_directory_path();
}

std::string BinaryPath(const std::string &runfile) {
  return std::filesystem::absolute(runfile).string();
}

// The PIDs of processes running `exe` with `tag` in their command line.
std::vector<pid_t> FindPids(const std::string &exe, const std::string &tag) {
  std::vector<pid_t> pids;
  std::error_code ec;
  std::filesystem::path exe_path = std::filesystem::canonical(exe, ec);
  if (ec) {
    exe_path = exe;
  }
#if defined(__APPLE__)
  int n = proc_listallpids(nullptr, 0);
  if (n <= 0) {
    return pids;
  }
  std::vector<pid_t> all(n * 2);
  n = proc_listallpids(all.data(), int(all.size() * sizeof(pid_t)));
  for (int i = 0; i < n; i++) {
    pid_t pid = all[i];
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(pid, path, sizeof(path)) <= 0) {
      continue;
    }
    std::error_code path_ec;
    std::filesystem::path target = std::filesystem::canonical(path, path_ec);
    if (path_ec || target != exe_path) {
      continue;
    }
    // KERN_PROCARGS2 is argc followed by the exec path, NUL padding, the
    // NUL-separated argv strings and then the environment.
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t size = 0;
    if (sysctl(mib, 3, nullptr, &size, nullptr, 0) != 0) {
      continue;
    }
    std::vector<char> args(size);
    if (sysctl(mib, 3, args.data(), &size, nullptr, 0) != 0 ||
        size < sizeof(int)) {
      continue;
    }
    int argc;
    memcpy(&argc, args.data(), sizeof(argc));
    const char *p = args.data() + sizeof(argc);
    const char *end = args.data() + size;
    p += strnlen(p, end - p);
    while (p < end && *p == '\0') {
      p++;
    }
    bool found = false;
    for (int a = 0; a < argc && p < end; a++) {
      std::string arg(p, strnlen(p, end - p));
      if (arg.find(tag) != std::string::npos) {
        found = true;
        break;
      }
      p += arg.size() + 1;
    }
    if (found) {
      pids.push_back(pid);
    }
  }
#else
  for (auto &entry : std::filesystem::directory_iterator("/proc", ec)) {
    std::string name = entry.path().filename().string();
    if (name.empty() ||
        name.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    std::error_code link_ec;
    std::filesystem::path target =
        std::filesystem::read_symlink(entry.path() / "exe", link_ec);
    if (link_ec || target != exe_path) {
      continue;
    }
    std::ifstream in(entry.path() / "cmdline", std::ios::binary);
    std::string cmdline((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    if (cmdline.find(tag) != std::string::npos) {
      pids.push_back(std::stoi(name));
    }
  }
#endif
  return pids;
}

// Test runs can be concurrent (e.g. --runs_per_test) and FindPids matches
// processes system-wide, so tags must differ between test processes.  The
// trailing '.' stops one pid's tag matching as a prefix of another's.
std::string UniqueTag(const std::string &name) {
  return absl::StrFormat("%s.%d.", name, getpid());
}

bool WaitFor(const std::function<bool()> &pred,
             std::chrono::milliseconds timeout) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) {
      return true;
    }
    std::this_thread::sleep_for(100ms);
  }
  return pred();
}

// A child process whose stdout and stderr are collected, and that writes
// its readiness to a notification pipe given as --notify_fd.
class Child {
public:
  ~Child() {
    Terminate();
    if (notify_[0] != -1) {
      ::close(notify_[0]);
    }
  }

  bool Start(const std::string &exe, std::vector<std::string> args) {
    int out[2];
    if (::pipe(notify_) != 0 || ::pipe(out) != 0) {
      return false;
    }
    args.insert(args.begin(), exe);
    args.push_back(absl::StrFormat("--notify_fd=%d", notify_[1]));
    pid_ = ::fork();
    if (pid_ < 0) {
      return false;
    }
    if (pid_ == 0) {
      ::close(notify_[0]);
      ::close(out[0]);
      ::dup2(out[1], STDOUT_FILENO);
      ::dup2(out[1], STDERR_FILENO);
      std::vector<char *> argv;
      for (auto &arg : args) {
        argv.push_back(arg.data());
      }
      argv.push_back(nullptr);
      ::execv(exe.c_str(), argv.data());
      ::_exit(127);
    }
    ::close(notify_[1]);
    ::close(out[1]);
    out_fd_ = out[0];
    reader_ = std::thread([this] { ReadOutput(); });
    return true;
  }

  // Waits for the child to write to its notification pipe.
  bool WaitForReady(std::chrono::milliseconds timeout) {
    pollfd pfd = {.fd = notify_[0], .events = POLLIN};
    if (::poll(&pfd, 1, timeout.count()) <= 0) {
      return false;
    }
    int64_t val;
    return ::read(notify_[0], &val, sizeof(val)) == sizeof(val);
  }

  // Returns the exit status, or nullopt if the child is still running at
  // the timeout.
  std::optional<int> WaitForExit(std::chrono::milliseconds timeout) {
    if (exit_status_.has_value() || pid_ <= 0) {
      return exit_status_;
    }
    auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
      int status;
      if (::waitpid(pid_, &status, WNOHANG) == pid_) {
        exit_status_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return exit_status_;
      }
      std::this_thread::sleep_for(50ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return std::nullopt;
  }

  // SIGTERM, then SIGKILL if the child doesn't exit.
  std::optional<int> Terminate() {
    if (pid_ > 0 && !exit_status_.has_value()) {
      ::kill(pid_, SIGTERM);
      if (!WaitForExit(15s).has_value()) {
        ::kill(pid_, SIGKILL);
        WaitForExit(5s);
      }
    }
    stop_reading_ = true;
    if (reader_.joinable()) {
      reader_.join();
    }
    return exit_status_;
  }

  std::string Output() {
    std::lock_guard<std::mutex> lock(mutex_);
    return output_;
  }

  bool WaitForOutput(const std::string &text,
                     std::chrono::milliseconds timeout) {
    return WaitFor([&] { return Output().find(text) != std::string::npos; },
                   timeout);
  }

  pid_t Pid() const { return pid_; }

private:
  // Processes that share our pipe can keep it open after the child exits,
  // so this doesn't wait for EOF once asked to stop.
  void ReadOutput() {
    char buf[4096];
    while (!stop_reading_) {
      pollfd pfd = {.fd = out_fd_, .events = POLLIN};
      if (::poll(&pfd, 1, 100) <= 0) {
        continue;
      }
      ssize_t n = ::read(out_fd_, buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      output_.append(buf, n);
    }
    ::close(out_fd_);
  }

  pid_t pid_ = -1;
  int notify_[2] = {-1, -1};
  int out_fd_ = -1;
  std::optional<int> exit_status_;
  std::atomic<bool> stop_reading_ = false;
  std::thread reader_;
  std::mutex mutex_;
  std::string output_;
};

class EarlyBootTest : public ::testing::Test {
protected:
  void SetUp() override {
    stagezero_bin_ = BinaryPath("stagezero/stagezero");
    capcom_bin_ = BinaryPath("capcom/capcom");
    loop_bin_ = BinaryPath("testdata/loop");
    vars_bin_ = BinaryPath("testdata/vars");
    zygote_bin_ = BinaryPath("stagezero/zygote/standard_zygote");
    module_so_ = BinaryPath("testdata/module.so");
  }

  // Starts StageZero with `config` as its early boot config.
  bool StartStageZero(const std::string &config) {
    stagezero_port_ = PickFreePort();
    if (stagezero_port_ <= 0) {
      return false;
    }
    std::string config_file =
        (TestTmpDir() /
         absl::StrFormat(
             "%s.pb.txt",
             ::testing::UnitTest::GetInstance()->current_test_info()->name()))
            .string();
    std::ofstream(config_file) << config;
    return stagezero_.Start(stagezero_bin_,
                            {absl::StrFormat("--port=%d", stagezero_port_),
                             "--log_level=debug",
                             "--early_boot_config=" + config_file});
  }

  // A loop process that early boot runs until it is stopped.
  std::string LoopProcess(const std::string &name, const std::string &tag,
                          bool daemon = false) {
    return absl::StrFormat(R"pb(
      processes {
        name: "%s"
        executable: "%s"
        options {
          args: "%s"
          notify: true
          telemetry_shutdown: false
          daemon: %v
        }
      }
    )pb",
                           name, loop_bin_, tag, daemon);
  }

  std::string stagezero_bin_;
  std::string capcom_bin_;
  std::string loop_bin_;
  std::string vars_bin_;
  std::string zygote_bin_;
  std::string module_so_;
  int stagezero_port_ = 0;
  Child stagezero_;
};

TEST_F(EarlyBootTest, SetsGlobalsAndForwardsClientOutput) {
  ASSERT_TRUE(StartStageZero(absl::StrFormat(R"pb(
    global_variables { name: "greeting" value: "hello" exported: true }
    processes {
      name: "printer"
      executable: "%s"
      oneshot: true
      options {
        args: "${greeting}-world"
        telemetry_shutdown: false
      }
      stdout { where: CLIENT }
    }
  )pb",
                                             vars_bin_)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  ASSERT_TRUE(stagezero_.WaitForOutput("DONE", 10s)) << stagezero_.Output();
  std::string output = stagezero_.Output();
  EXPECT_NE(output.find("arg[1]: hello-world"), std::string::npos) << output;
  EXPECT_NE(output.find("greeting=hello"), std::string::npos) << output;

  // A oneshot isn't restarted.
  std::this_thread::sleep_for(3s);
  output = stagezero_.Output();
  EXPECT_EQ(output.find("DONE"), output.rfind("DONE")) << output;
}

TEST_F(EarlyBootTest, LaunchesVirtualProcessFromZygote) {
  ASSERT_TRUE(StartStageZero(absl::StrFormat(R"pb(
    processes {
      name: "zygote"
      executable: "%s"
      kind: ZYGOTE
      options { daemon: true }
    }
    processes {
      name: "module"
      kind: VIRTUAL
      virtual_process { zygote: "zygote" dso: "%s" main_func: "Main" }
      options { notify: true telemetry_shutdown: false }
      stdout { where: CLIENT }
    }
  )pb",
                                             zygote_bin_, module_so_)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  ASSERT_TRUE(stagezero_.WaitForOutput("Module loop", 10s))
      << stagezero_.Output();
}

TEST_F(EarlyBootTest, RestartsProcessThatDies) {
  const std::string tag = UniqueTag("early_boot_restart_static");
  ASSERT_TRUE(StartStageZero(LoopProcess("worker", tag)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  ASSERT_TRUE(
      WaitFor([&] { return FindPids(loop_bin_, tag).size() == 1; }, 10s))
      << stagezero_.Output();
  pid_t first = FindPids(loop_bin_, tag)[0];

  ::kill(first, SIGKILL);
  ASSERT_TRUE(WaitFor(
      [&] {
        std::vector<pid_t> pids = FindPids(loop_bin_, tag);
        return pids.size() == 1 && pids[0] != first;
      },
      10s))
      << stagezero_.Output();
}

TEST_F(EarlyBootTest, RestartsVirtualProcessThatDies) {
  ASSERT_TRUE(StartStageZero(absl::StrFormat(R"pb(
    processes {
      name: "zygote"
      executable: "%s"
      kind: ZYGOTE
    }
    processes {
      name: "module"
      kind: VIRTUAL
      virtual_process { zygote: "zygote" dso: "%s" main_func: "Main" }
      options { notify: true telemetry_shutdown: false }
    }
  )pb",
                                             zygote_bin_, module_so_)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  // The PIDs of the module from early boot's log of its launches.
  auto module_pids = [&] {
    std::vector<pid_t> pids;
    std::string output = stagezero_.Output();
    const std::string prefix = "Launched module: pid ";
    for (size_t pos = output.find(prefix); pos != std::string::npos;
         pos = output.find(prefix, pos + 1)) {
      pids.push_back(std::atoi(output.c_str() + pos + prefix.size()));
    }
    return pids;
  };
  ASSERT_TRUE(WaitFor([&] { return module_pids().size() == 1; }, 10s))
      << stagezero_.Output();
  pid_t first = module_pids()[0];
  ASSERT_TRUE(stagezero_.WaitForOutput("All 2 processes started", 10s))
      << stagezero_.Output();

  ::kill(first, SIGKILL);
  ASSERT_TRUE(WaitFor([&] { return module_pids().size() == 2; }, 10s))
      << stagezero_.Output();
  pid_t second = module_pids()[1];
  EXPECT_NE(first, second);
  EXPECT_EQ(0, ::kill(second, 0));
}

TEST_F(EarlyBootTest, StopsProcessesOnShutdown) {
  const std::string tag = UniqueTag("early_boot_shutdown");
  ASSERT_TRUE(StartStageZero(LoopProcess("worker", tag)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  ASSERT_TRUE(
      WaitFor([&] { return FindPids(loop_bin_, tag).size() == 1; }, 10s));

  EXPECT_EQ(0, stagezero_.Terminate());
  EXPECT_TRUE(FindPids(loop_bin_, tag).empty());
  EXPECT_NE(stagezero_.Output().find("All processes stopped"),
            std::string::npos)
      << stagezero_.Output();
}

TEST_F(EarlyBootTest, RejectsCgroupNotInList) {
  ASSERT_TRUE(StartStageZero(absl::StrFormat(R"pb(
    cgroups { name: "listed" }
    processes {
      name: "worker"
      executable: "%s"
      options { cgroup: "unlisted" }
    }
  )pb",
                                             loop_bin_)));
  EXPECT_EQ(1, stagezero_.WaitForExit(10s));
  EXPECT_NE(stagezero_.Output().find("not in the cgroups list"),
            std::string::npos)
      << stagezero_.Output();
}

// Capcom shares the daemons that early boot started, and doesn't stop any
// daemons when their subsystems go offline.
TEST_F(EarlyBootTest, CapcomSharesDaemons) {
  const std::string shared_tag = UniqueTag("early_boot_shared_daemon");
  ASSERT_TRUE(StartStageZero(LoopProcess("shared_daemon", shared_tag, true)));
  ASSERT_TRUE(stagezero_.WaitForReady(10s));
  std::vector<pid_t> shared_pids;
  ASSERT_TRUE(WaitFor(
      [&] {
        shared_pids = FindPids(loop_bin_, shared_tag);
        return shared_pids.size() == 1;
      },
      10s))
      << stagezero_.Output();

  int capcom_port = PickFreePort();
  ASSERT_GT(capcom_port, 0);
  Child capcom;
  ASSERT_TRUE(capcom.Start(
      capcom_bin_,
      {absl::StrFormat("--port=%d", capcom_port),
       absl::StrFormat("--local_stagezero_port=%d", stagezero_port_),
       "--log_level=debug"}));
  ASSERT_TRUE(capcom.WaitForReady(10s)) << capcom.Output();

  adastra::capcom::client::Client client(
      adastra::capcom::client::ClientMode::kNonBlocking);
  ASSERT_TRUE(client
                  .Init(toolbelt::InetAddress("127.0.0.1", capcom_port),
                        "early_boot_test", adastra::kSubsystemStatusEvents)
                  .ok());

  auto loop = [&](const std::string &name, const std::string &tag,
                  bool daemon) {
    return adastra::capcom::client::StaticProcess{
        .name = name,
        .executable = loop_bin_,
        .args = {tag},
        .sigint_shutdown_timeout_secs = 2,
        .sigterm_shutdown_timeout_secs = 2,
        .notify = true,
        .daemon = daemon,
    };
  };
  const std::string capcom_daemon_tag = UniqueTag("early_boot_capcom_daemon");
  const std::string worker_tag = UniqueTag("early_boot_capcom_worker");
  const std::string app_tag = UniqueTag("early_boot_capcom_app");

  // A subsystem with only a daemon that is already running, one that mixes
  // a daemon with a normal process, and a top level one.
  ASSERT_TRUE(
      client
          .AddSubsystem("shared", {.static_processes = {loop("shared_daemon",
                                                             shared_tag, true)},
                                   .max_restarts = 0})
          .ok());
  ASSERT_TRUE(
      client
          .AddSubsystem(
              "mixed", {.static_processes = {loop("capcom_daemon",
                                                  capcom_daemon_tag, true),
                                             loop("worker", worker_tag, false)},
                        .children = {"shared"},
                        .max_restarts = 0})
          .ok());
  ASSERT_TRUE(
      client
          .AddSubsystem("app",
                        {.static_processes = {loop("app_main", app_tag, false)},
                         .children = {"mixed"},
                         .max_restarts = 0})
          .ok());

  auto wait_for_state = [&](const std::string &subsystem,
                            adastra::AdminState admin,
                            adastra::OperState oper) {
    for (int i = 0; i < 100; i++) {
      absl::StatusOr<std::shared_ptr<adastra::Event>> event =
          client.WaitForEvent();
      if (!event.ok()) {
        return false;
      }
      if ((*event)->type != adastra::EventType::kSubsystemStatus) {
        continue;
      }
      auto &status = std::get<0>((*event)->event);
      if (status.subsystem == subsystem && status.admin_state == admin &&
          status.oper_state == oper) {
        return true;
      }
    }
    return false;
  };

  ASSERT_TRUE(client.StartSubsystem("app").ok());
  ASSERT_TRUE(wait_for_state("app", adastra::AdminState::kOnline,
                             adastra::OperState::kOnline))
      << capcom.Output();
  EXPECT_EQ(shared_pids, FindPids(loop_bin_, shared_tag));
  std::vector<pid_t> capcom_daemon_pids =
      FindPids(loop_bin_, capcom_daemon_tag);
  EXPECT_EQ(1, capcom_daemon_pids.size());
  EXPECT_EQ(1, FindPids(loop_bin_, worker_tag).size());
  EXPECT_EQ(1, FindPids(loop_bin_, app_tag).size());

  ASSERT_TRUE(client.StopSubsystem("app").ok());
  ASSERT_TRUE(wait_for_state("app", adastra::AdminState::kOffline,
                             adastra::OperState::kOffline))
      << capcom.Output();
  EXPECT_TRUE(
      WaitFor([&] { return FindPids(loop_bin_, worker_tag).empty(); }, 5s));
  EXPECT_TRUE(
      WaitFor([&] { return FindPids(loop_bin_, app_tag).empty(); }, 5s));
  EXPECT_EQ(shared_pids, FindPids(loop_bin_, shared_tag));
  EXPECT_EQ(capcom_daemon_pids, FindPids(loop_bin_, capcom_daemon_tag));

  // Starting again picks up the daemons that are still running.
  ASSERT_TRUE(client.StartSubsystem("app").ok());
  ASSERT_TRUE(wait_for_state("app", adastra::AdminState::kOnline,
                             adastra::OperState::kOnline))
      << capcom.Output();
  EXPECT_EQ(shared_pids, FindPids(loop_bin_, shared_tag));
  EXPECT_EQ(capcom_daemon_pids, FindPids(loop_bin_, capcom_daemon_tag));
  EXPECT_EQ(1, FindPids(loop_bin_, worker_tag).size());

  ASSERT_TRUE(client.StopSubsystem("app").ok());
  ASSERT_TRUE(wait_for_state("app", adastra::AdminState::kOffline,
                             adastra::OperState::kOffline))
      << capcom.Output();
}

} // namespace
