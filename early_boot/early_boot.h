// Copyright 2026 General Motors
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "co/coroutine.h"
#include "common/cgroup.h"
#include "common/parameters.h"
#include "common/vars.h"
#include "early_boot/early_boot.pb.h"
#include "stagezero/client/client.h"
#include "toolbelt/logging.h"
#include "toolbelt/pipe.h"
#include "toolbelt/sockets.h"
#include "toolbelt/triggerfd.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace adastra::early_boot {

// EarlyBoot launches a list of processes through StageZero, in the order
// they appear in a ProcessList config, and restarts any that stop (other
// than oneshots) with exponential backoff.
//
// It runs as coroutines on a scheduler owned by its host, normally the
// StageZero server itself, and talks to StageZero as an ordinary client.
// See README.md.
class EarlyBoot {
public:
  EarlyBoot(co::CoroutineScheduler &scheduler,
            toolbelt::SocketAddress stagezero_addr, std::string config_file,
            std::string client_name, const std::string &log_level,
            int max_restart_delay_secs,
            std::function<void()> on_shutdown_complete = nullptr);
  ~EarlyBoot() = default;

  EarlyBoot(const EarlyBoot &) = delete;
  EarlyBoot &operator=(const EarlyBoot &) = delete;

  // Loads the config and adds the coroutines to the scheduler.  They run,
  // and connect to StageZero, when the host runs the scheduler.
  absl::Status Start();

  // Triggering this, which is safe in a signal handler, stops all the
  // processes and then calls on_shutdown_complete.
  toolbelt::TriggerFd &ShutdownTrigger() { return shutdown_trigger_; }

private:
  struct Entry {
    enum class Kind {
      kStatic,
      kZygote,
      kVirtual,
    };

    enum class State {
      kPending,   // Not yet launched.
      kLaunching, // Launch sent, no start event yet.
      kRunning,   // Start event received.
      kStopped,   // Stop event received, waiting to be restarted.
      kStopping,  // Stopped by us, waiting for the stop event.
      kDone,      // Won't be launched again.
    };

    std::string name;
    Kind kind = Kind::kStatic;
    std::string executable; // kStatic and kZygote.
    std::string zygote;     // kVirtual.
    std::string dso;        // kVirtual.
    std::string main_func;  // kVirtual.
    stagezero::ProcessOptions options;
    bool oneshot = false;

    State state = State::kPending;
    std::string process_id;
    std::chrono::seconds restart_delay{1};
    // Set while a restart is waiting for its delay to pass.
    std::optional<std::chrono::steady_clock::time_point> restart_at;
  };

  // Requests for the launcher coroutine, which is the only user of the
  // StageZero command socket.
  struct Command {
    enum class Code {
      kLaunch,
      kStop,
      kSetGlobalVariable,
      kUploadParameters,
      kQuit, // Sent last, after all other commands.
    };
    Code code;
    size_t entry_index = 0;
    Variable var;
    std::vector<parameters::Parameter> parameters;
  };

  absl::Status LoadConfig();
  absl::Status BuildEntry(const proto::Process &process, Entry &entry);
  absl::Status AddStream(const proto::Stream &stream, int fd,
                         std::vector<Stream> &streams);

  void StartupCoroutine(co::Coroutine *c);
  void LauncherCoroutine(co::Coroutine *c);
  void EventCoroutine(co::Coroutine *c);
  void RestartCoroutine(co::Coroutine *c);
  void ShutdownCoroutine(co::Coroutine *c);

  absl::Status SendCommand(std::shared_ptr<Command> cmd, co::Coroutine *c);
  absl::Status LaunchEntry(size_t index, co::Coroutine *c);
  void ScheduleRestart(size_t index);
  // The index of the entry for a process id, or nullopt if it isn't ours.
  std::optional<size_t> FindEntry(const std::string &process_id,
                                  co::Coroutine *c);
  void HandleStopEvent(const stagezero::control::StopEvent &stop,
                       co::Coroutine *c);
  std::chrono::seconds ClampDelay(std::chrono::seconds delay) const;

  co::CoroutineScheduler &scheduler_;
  toolbelt::SocketAddress stagezero_addr_;
  std::string config_file_;
  std::string client_name_;
  int max_restart_delay_secs_;
  std::function<void()> on_shutdown_complete_;

  toolbelt::Logger logger_;
  stagezero::Client client_;

  std::vector<Entry> entries_;
  absl::flat_hash_map<std::string, size_t> process_id_to_index_;
  std::vector<Variable> global_variables_;
  std::vector<parameters::Parameter> global_parameters_;
  std::vector<Cgroup> cgroups_;

  bool shutting_down_ = false;
  // False until the client has connected.  Stays false if it fails to.
  bool client_ready_ = false;
  bool event_coroutine_done_ = false;

  toolbelt::SharedPtrPipe<Command> command_pipe_;
  // Fired when the client connection attempt finishes.
  toolbelt::TriggerFd client_ready_trigger_;
  // Fired when an entry starts, stops or gives up, for the startup coroutine.
  toolbelt::TriggerFd start_trigger_;
  toolbelt::TriggerFd shutdown_trigger_;
  // Fired when a restart is scheduled, and on shutdown.
  toolbelt::TriggerFd restart_trigger_;
  // Fired when the launcher has handled kQuit.
  toolbelt::TriggerFd launcher_done_trigger_;
  // A process's events can arrive before its launch response, so the event
  // coroutine waits on this for the launch to finish when it sees events for
  // a process it doesn't know.
  bool launch_in_flight_ = false;
  toolbelt::TriggerFd launch_done_trigger_;
  // Fired during shutdown when an entry finishes stopping, and when the
  // event coroutine exits.
  toolbelt::TriggerFd stop_trigger_;

  std::vector<std::unique_ptr<co::Coroutine>> coroutines_;
};

} // namespace adastra::early_boot
