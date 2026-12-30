// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

// Runs StageZero, Capcom and Flight Director in one single-threaded process
// on one coroutine scheduler, for systems that don't need them separate.  They
// still talk to each other, and to outside clients, over sockets.  These are
// Unix sockets unless --socket_prefix is empty, so nothing here depends on the
// network, which might be run by a process that StageZero launches.

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "capcom/capcom.h"
#include "co/coroutine.h"
#include "common/stream_socket.h"
#include "common/startup_profile.h"
#include "early_boot/early_boot.h"
#include "flight/flight_director.h"
#include "stagezero/stagezero.h"

#include <atomic>
#include <filesystem>
#include <iostream>
#include <memory>
#include <signal.h>

co::CoroutineScheduler *g_scheduler;
adastra::early_boot::EarlyBoot *g_early_boot;

// Counts SIGINT and SIGTERM so that repeating one escalates the shutdown.
static std::atomic<int> g_shutdown_signals{0};

#if defined(__DAVECC_DAVEOS__)
ABSL_FLAG(int, stagezero_port, 512, "StageZero TCP listening port");
ABSL_FLAG(int, capcom_port, 513, "Capcom TCP listening port");
ABSL_FLAG(int, flight_port, 514, "Flight Director TCP listening port");
#else
ABSL_FLAG(int, stagezero_port, 6522, "StageZero TCP listening port");
ABSL_FLAG(int, capcom_port, 6523, "Capcom TCP listening port");
ABSL_FLAG(int, flight_port, 6524, "Flight Director TCP listening port");
#endif
ABSL_FLAG(std::string, socket_prefix, adastra::kDefaultSocketPrefix,
          "Listen on Unix sockets with this prefix followed by .stagezero, "
          ".capcom and .flight.  If empty, listen on the TCP ports instead");
ABSL_FLAG(int, notify_fd, -1,
          "Notification file descriptor.  Written with 1 once Flight Director "
          "has connected to Capcom and 2 once everything has stopped");
ABSL_FLAG(std::string, listen_address, "",
          "IP Address or hostname to listen on if using TCP");
ABSL_FLAG(bool, silent, false, "Don't log messages to output");
ABSL_FLAG(std::string, log_level, "info",
          "Log level (verbose, debug, info, warning, error)");
ABSL_FLAG(std::string, logdir, "/tmp",
          "Directory to hold log files from processes");
ABSL_FLAG(std::string, runfiles_dir, "",
          "Root dir for runfiles (value of ${runfiles_dir})");
ABSL_FLAG(std::string, early_boot_config, "",
          "Text format adastra.early_boot.proto.ProcessList of processes to "
          "launch and keep running.  See early_boot/README.md");
ABSL_FLAG(int, early_boot_max_restart_delay_secs, 60,
          "Longest delay before an early boot process is restarted");
ABSL_FLAG(std::string, capcom_log_file, "", "Capcom log file");
ABSL_FLAG(bool, test_mode, false, "Exit if any subsystem fails (no restarts)");
ABSL_FLAG(bool, log_process_output, true,
          "Log process output to the capcom logger (default: true)");
ABSL_FLAG(std::string, config_root_dir, "",
          "Root directory for Flight Director configuration");

static void Signal(int sig) {
  if (sig == SIGQUIT && g_scheduler != nullptr) {
    g_scheduler->Show();
  }
  if (sig == SIGINT || sig == SIGTERM) {
    // The first signal lets early boot stop its processes before we stop.
    // The second stops straight away, and the third kills us.
    int count = ++g_shutdown_signals;
    if (count == 1 && g_early_boot != nullptr) {
      g_early_boot->ShutdownTrigger().Trigger();
      return;
    }
    if (count <= 2) {
      if (g_scheduler != nullptr) {
        g_scheduler->Stop();
      }
      return;
    }
  } else if (g_scheduler != nullptr) {
    g_scheduler->Stop();
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

// The address for a server to listen on.
static toolbelt::SocketAddress ListenAddress(const std::string &suffix,
                                             int port) {
  if (std::string prefix = absl::GetFlag(FLAGS_socket_prefix);
      !prefix.empty()) {
    return prefix + suffix;
  }
  std::string addr = absl::GetFlag(FLAGS_listen_address);
  return addr.empty() ? toolbelt::InetAddress::AnyAddress(port)
                      : toolbelt::InetAddress(addr, port);
}

// The address to connect to a server listening on ListenAddress(suffix, port).
static toolbelt::SocketAddress ConnectAddress(const std::string &suffix,
                                              int port) {
  if (std::string prefix = absl::GetFlag(FLAGS_socket_prefix);
      !prefix.empty()) {
    return prefix + suffix;
  }
  std::string addr = absl::GetFlag(FLAGS_listen_address);
  return addr.empty() ? toolbelt::InetAddress("127.0.0.1", port)
                      : toolbelt::InetAddress(addr, port);
}

int main(int argc, char **argv) {
  adastra::StartupMark("main");
  absl::ParseCommandLine(argc, argv);
  adastra::StartupMark("flags");

  std::string root_dir = absl::GetFlag(FLAGS_config_root_dir);
  if (root_dir.empty()) {
    std::cerr << "Please provide --config_root_dir flag\n";
    exit(1);
  }
  if (!std::filesystem::exists(root_dir)) {
    std::cerr << "--config_root_dir directory not found\n";
    exit(1);
  }

  signal(SIGINT, Signal);
  signal(SIGTERM, Signal);
  signal(SIGHUP, Signal);
  signal(SIGQUIT, Signal);
  signal(SIGPIPE, SIG_IGN);

  co::CoroutineScheduler scheduler;
  g_scheduler = &scheduler;

  int stagezero_port = absl::GetFlag(FLAGS_stagezero_port);
  int capcom_port = absl::GetFlag(FLAGS_capcom_port);
  bool log_to_output = !absl::GetFlag(FLAGS_silent);
  std::string log_level = absl::GetFlag(FLAGS_log_level);

  // Only Flight Director gets the notify fd as it is the last to be ready,
  // and it is shut down last.
  auto stagezero = std::make_unique<adastra::stagezero::StageZero>(
      scheduler,
      ListenAddress(adastra::kStageZeroSocketSuffix, stagezero_port),
      log_to_output,
      absl::GetFlag(FLAGS_logdir), log_level, absl::GetFlag(FLAGS_runfiles_dir));

  auto capcom = std::make_unique<adastra::capcom::Capcom>(
      scheduler, ListenAddress(adastra::kCapcomSocketSuffix, capcom_port),
      log_to_output,
      ConnectAddress(adastra::kStageZeroSocketSuffix, stagezero_port),
      absl::GetFlag(FLAGS_capcom_log_file), log_level,
      absl::GetFlag(FLAGS_test_mode), /*notify_fd=*/-1,
      absl::GetFlag(FLAGS_log_process_output));

  auto flight = std::make_unique<adastra::flight::FlightDirector>(
      scheduler,
      ListenAddress(adastra::kFlightSocketSuffix,
                    absl::GetFlag(FLAGS_flight_port)),
      ConnectAddress(adastra::kCapcomSocketSuffix, capcom_port), root_dir,
      log_level,
      log_to_output, absl::GetFlag(FLAGS_notify_fd));
  adastra::StartupMark("construct");

  scheduler.SetCompletionCallback([&](co::Coroutine *c) {
    stagezero->CoroutineFinished(c);
    capcom->CoroutineFinished(c);
    flight->CoroutineFinished(c);
  });

  if (absl::Status status = stagezero->Start(); !status.ok()) {
    std::cerr << "Failed to start StageZero: " << status.ToString()
              << std::endl;
    exit(1);
  }
  adastra::StartupMark("stagezero");
  if (absl::Status status = capcom->Start(); !status.ok()) {
    std::cerr << "Failed to start Capcom: " << status.ToString() << std::endl;
    exit(1);
  }
  adastra::StartupMark("capcom");

  // Start early boot before Flight Director so that its processes are
  // launched first.  The coroutines do not run until the scheduler does,
  // but scheduling them first also keeps them ahead of Flight Director's
  // autostarted subsystems.  Processes shared with Flight Director must
  // be daemons in both configs; whichever starts first then wins and the
  // other reuses the running process.
  std::unique_ptr<adastra::early_boot::EarlyBoot> early_boot;
  if (std::string config = absl::GetFlag(FLAGS_early_boot_config);
      !config.empty()) {
    early_boot = std::make_unique<adastra::early_boot::EarlyBoot>(
        scheduler,
        ConnectAddress(adastra::kStageZeroSocketSuffix, stagezero_port),
        config, "early_boot", log_level,
        absl::GetFlag(FLAGS_early_boot_max_restart_delay_secs),
        [] { g_scheduler->Stop(); });
    if (absl::Status status = early_boot->Start(); !status.ok()) {
      std::cerr << "Failed to start early boot: " << status.ToString()
                << std::endl;
      exit(1);
    }
    g_early_boot = early_boot.get();
  }
  adastra::StartupMark("early_boot");

  if (absl::Status status = flight->Start(); !status.ok()) {
    std::cerr << "Failed to start Flight Director: " << status.ToString()
              << std::endl;
    exit(1);
  }
  adastra::StartupMark("flight_start");

  scheduler.Run();

  capcom->Shutdown();
  stagezero->Shutdown();
  flight->Shutdown();

  if (const absl::Status &status = flight->StartupStatus(); !status.ok()) {
    std::cerr << "Failed to run Flight Director: " << status.ToString()
              << std::endl;
    exit(1);
  }
}
