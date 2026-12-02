// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "co/coroutine.h"
#include "early_boot/early_boot.h"
#include "stagezero/stagezero.h"

#include <atomic>
#include <iostream>
#include <memory>
#include <signal.h>

adastra::stagezero::StageZero *g_stagezero;
co::CoroutineScheduler *g_scheduler;
adastra::early_boot::EarlyBoot *g_early_boot;

// Counts SIGINT and SIGTERM so that repeating one escalates the shutdown.
static std::atomic<int> g_shutdown_signals{0};

#if defined(__DAVECC_DAVEOS__)
ABSL_FLAG(int, port, 512, "TCP listening port");
#else
ABSL_FLAG(int, port, 6522, "TCP listening port");
#endif
ABSL_FLAG(int, notify_fd, -1, "Notification file descriptor");
ABSL_FLAG(std::string, listen_address, "",
          "IP Address or hostname to listen on");
ABSL_FLAG(bool, silent, false, "Don't log messages to output");
ABSL_FLAG(std::string, logdir, "/tmp",
          "Directory to hold log files from processes");
ABSL_FLAG(std::string, log_level, "info",
          "Log level (verbose, debug, info, warning, error)");
ABSL_FLAG(std::string, runfiles_dir, "",
          "Root dir for runfiles (value of ${runfiles_dir})");
ABSL_FLAG(std::string, early_boot_config, "",
          "Text format adastra.early_boot.proto.ProcessList of processes to "
          "launch and keep running.  See early_boot/README.md");
ABSL_FLAG(int, early_boot_max_restart_delay_secs, 60,
          "Longest delay before an early boot process is restarted");

static void Signal(int sig) {
  if (sig == SIGQUIT && g_scheduler != nullptr) {
    g_scheduler->Show();
  }
  if (sig == SIGINT || sig == SIGTERM) {
    // The first signal lets early boot stop its processes before StageZero
    // stops.  The second stops StageZero straight away, and the third kills
    // us.
    int count = ++g_shutdown_signals;
    if (count == 1 && g_early_boot != nullptr) {
      g_early_boot->ShutdownTrigger().Trigger();
      return;
    }
    if (count <= 2) {
      if (g_stagezero != nullptr) {
        g_stagezero->Stop();
      }
      return;
    }
  } else if (g_stagezero != nullptr) {
    g_stagezero->Stop();
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

int main(int argc, char **argv) {
  absl::ParseCommandLine(argc, argv);

  signal(SIGINT, Signal);
  signal(SIGTERM, Signal);
  signal(SIGHUP, Signal);
  signal(SIGQUIT, Signal);
  signal(SIGPIPE, SIG_IGN);

  co::CoroutineScheduler scheduler;
  g_scheduler = &scheduler;

  std::string listen_addr = absl::GetFlag(FLAGS_listen_address);
  int listen_port = absl::GetFlag(FLAGS_port);
  toolbelt::InetAddress stagezero_addr(
      listen_addr.empty() ? toolbelt::InetAddress::AnyAddress(listen_port)
                          : toolbelt::InetAddress(listen_addr, listen_port));

  auto stagezero = std::make_unique<adastra::stagezero::StageZero>(
      scheduler, stagezero_addr, !absl::GetFlag(FLAGS_silent),
      absl::GetFlag(FLAGS_logdir), absl::GetFlag(FLAGS_log_level),
      absl::GetFlag(FLAGS_runfiles_dir), absl::GetFlag(FLAGS_notify_fd));
  g_stagezero = stagezero.get();

  // Early boot's coroutines run once StageZero is running the scheduler, by
  // which time StageZero is listening for its connection.
  std::unique_ptr<adastra::early_boot::EarlyBoot> early_boot;
  if (std::string config = absl::GetFlag(FLAGS_early_boot_config);
      !config.empty()) {
    toolbelt::InetAddress early_boot_addr =
        listen_addr.empty() ? toolbelt::InetAddress("127.0.0.1", listen_port)
                            : stagezero_addr;
    early_boot = std::make_unique<adastra::early_boot::EarlyBoot>(
        scheduler, early_boot_addr, config, "early_boot",
        absl::GetFlag(FLAGS_log_level),
        absl::GetFlag(FLAGS_early_boot_max_restart_delay_secs),
        [] { g_stagezero->Stop(); });
    if (absl::Status status = early_boot->Start(); !status.ok()) {
      std::cerr << "Failed to start early boot: " << status.ToString()
                << std::endl;
      exit(1);
    }
    g_early_boot = early_boot.get();
  }

  if (absl::Status status = stagezero->Run(); !status.ok()) {
    std::cerr << "Failed to run StageZero: " << status.ToString() << std::endl;
    exit(1);
  }
}
