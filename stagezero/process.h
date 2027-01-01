// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "common/capability.h"
#include "common/namespace.h"
#include "common/parameters.h"
#include "common/scheduler.h"
#include "common/stream.h"
#include "co/coroutine.h"
#include "proto/config.pb.h"
#include "proto/control.pb.h"
#include "proto/message_util.h"
#include "proto/parameters.pb.h"
#include "proto/telemetry.pb.h"
#include "stagezero/symbols.h"
#include "toolbelt/fd.h"
#include "toolbelt/pipe.h"
#include "toolbelt/sockets.h"
#include "toolbelt/triggerfd.h"
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <signal.h>
#include <string>

#define HAVE_PIDFD 0
#if defined(__linux__)
#include <linux/version.h>
// DaveOS has pidfds but its linux/version.h reports a version without them.
// Without a pidfd we have to poll every process to see if it has exited.
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0) ||                           \
    defined(__DAVECC_DAVEOS__)
// We use pidfds for waiting but not for signal-sending, instead we signal via
// process group ids. Linux kernel versions >6.9 have the ability to kill
// process groups via pidfd, so we can revisit this in the future.
#undef HAVE_PIDFD
#define HAVE_PIDFD 1
#endif
#endif

namespace adastra::stagezero {

class ClientHandler;
class StageZero;

struct StreamInfo {
  proto::StreamControl::Direction direction;
  proto::StreamControl::Disposition disposition;
  toolbelt::Pipe pipe;
  int fd; // Process fd to map to.
  std::string term_name;
  bool tty;
  std::string filename; // Filename for read/write.
};

class VirtualProcess;

// Ownership of processes is complex due to the fact that the
// process will run coroutines.  We store shared_ptrs to the
// Processes in the StageZero object and also capture the
// shared_ptrs in the coroutines.  Thus the Process instance
// will be deleted when the Process has been removed from the
// StageZero map and all coroutines have finished running.
class Process : public std::enable_shared_from_this<Process> {
public:
  Process(co::CoroutineScheduler &scheduler, StageZero &stagezero,
          std::shared_ptr<ClientHandler> client, std::string name);
  virtual ~Process() {}

  virtual absl::Status Start(co::Coroutine *c) = 0;
  virtual absl::Status Stop(co::Coroutine *c);
  void KillNow();

  virtual bool IsZygote() const { return false; }
  virtual bool IsVirtual() const { return false; }
  absl::Status SendInput(int fd, const std::string &data, co::Coroutine *c);
  absl::Status
  SendTelemetryCommand(const adastra::proto::telemetry::Command &cmd,
                       co::Coroutine *c);

  absl::Status CloseFileDescriptor(int fd);

  const std::string &GetId() const { return process_id_; }

  const std::string &Name() const { return name_; }

  int WaitLoop(co::Coroutine *c, std::optional<std::chrono::seconds> timeout);

  bool IsStopping() const { return stopping_; }
  bool IsRunning() const { return running_; }
  int GetPid() const { return pid_; }
  virtual int GetProcessGroupId() const { return pid_; }
#ifdef __linux__
  toolbelt::FileDescriptor &GetPidFd() { return pid_fd_; }
  void SetPidFd(toolbelt::FileDescriptor pidfd) { pid_fd_ = std::move(pidfd); }
#endif
  void SetPid(int pid) { pid_ = pid; }
  void SetProcessId();
  virtual bool WillNotify() const = 0;
  virtual bool UseTelemetry() const = 0;
  virtual int StartupTimeoutSecs() const = 0;
  bool IsCritical() const { return critical_; }
  void SetDetached(bool detached) { detached_ = detached; }
  void SetDaemon(bool daemon) { daemon_ = daemon; }

  virtual void Notify(int64_t status) {}

  const std::shared_ptr<StreamInfo> FindNotifyStream() const;
  const std::shared_ptr<StreamInfo> FindParametersStream(bool read) const;
  const std::shared_ptr<StreamInfo> FindTelemetryStream() const;

  const std::vector<std::shared_ptr<StreamInfo>> &GetStreams() const {
    return streams_;
  }

  void SetSignalTimeouts(int sigint, int sigterm, int telemetry) {
    sigint_timeout_secs_ = sigint;
    sigterm_timeout_secs_ = sigterm;
    telemetry_shutdown_secs_ = telemetry;
  }

  int SigIntTimeoutSecs() const { return sigint_timeout_secs_; }
  int SigTermTimeoutSecs() const { return sigterm_timeout_secs_; }
  int TelemetryShutdownTimeoutSecs() const { return telemetry_shutdown_secs_; }

  void SetUserAndGroup(const std::string &user, const std::string &group) {
    user_ = user;
    group_ = group;
  }

  void SetCgroup(const std::string &cgroup) { cgroup_ = cgroup; }

  absl::Status AddToCgroup(int pid);

  bool IsDetached() const { return detached_; }

  // A daemon survives its client disconnecting and is shared by name between
  // clients.  See ProcessOptions.daemon in config.proto.
  bool IsDaemon() const { return daemon_; }

  // Detached processes and daemons report their start and stop events to
  // every client, not just the one that launched them.
  bool SendsEventsToAllClients() const { return detached_ || daemon_; }

  StageZero &GetStageZero() { return stagezero_; }

  void SetNamespace(Namespace ns) { ns_ = std::move(ns); }

  void RunParameterServer();
  void RunTelemetryServer();

  absl::Status SendTelemetryShutdown(int exit_code, int timeout_secs,
                                     co::Coroutine *c);

  parameters::ParameterServer &Parameters() { return local_parameters_; }

  void SetWantsParameterEvents(bool wants) { wants_parameter_events_ = wants; }

  void SendParameterUpdateEvent(const std::string &name,
                                const parameters::Value &value,
                                co::Coroutine *c);
  void SendParameterDeleteEvent(const std::string &name, co::Coroutine *c);

  void SetKernelSchedulerPolicy(KernelSchedulerPolicy scheduler) {
    kernel_scheduler_policy_ = scheduler;
  }

  KernelSchedulerPolicy GetKernelSchedulerPolicy() const {
    return kernel_scheduler_policy_;
  }

  void SetCpus(const std::vector<int> &cpus) { cpus_ = cpus; }

  const std::vector<int> &GetCpus() const { return cpus_; }

protected:
  virtual int Wait() = 0;
  absl::Status BuildStreams(
      const adastra::RepeatedMessages<proto::StreamControl> &streams,
      bool notify, bool telemetry);

  static int SafeKill(int pid, int sig) {
    if (pid != -1) {
      return kill(pid, sig);
    }
    return -1;
  }
  void
  SendParameterEvent(const adastra::proto::parameters::ParameterEvent &event,
                     co::Coroutine *c);

                     #if defined(__linux__)
  absl::Status BuildLinuxParameters();
  #endif

  co::CoroutineScheduler &scheduler_;
  StageZero &stagezero_;
  std::shared_ptr<ClientHandler> client_;
  std::string name_;
  int pid_ = 0;
#ifdef __linux__
  toolbelt::FileDescriptor pid_fd_;
#endif
  bool running_ = true;
  bool stopping_ = false;
  bool critical_ = false;
  std::string process_id_;
  std::vector<std::shared_ptr<StreamInfo>> streams_;
  SymbolTable local_symbols_;
  parameters::ParameterServer local_parameters_;
  int telemetry_shutdown_secs_ = 0;
  int sigint_timeout_secs_ = 0;
  int sigterm_timeout_secs_ = 0;
  std::string user_;
  std::string group_;
  bool interactive_ = false;
  Terminal interactive_terminal_;
  toolbelt::FileDescriptor interactive_this_end_;
  toolbelt::FileDescriptor interactive_proc_end_;
  std::string cgroup_;
  bool detached_ = false; // Process is detached from a client.
  bool daemon_ = false;
  std::optional<Namespace> ns_;
  bool wants_parameter_events_ = false;
  toolbelt::FileDescriptor parameters_event_read_fd_;
  toolbelt::FileDescriptor parameters_event_write_fd_;
  std::vector<int> cpus_;
  KernelSchedulerPolicy kernel_scheduler_policy_;
  CapabilitySet capabilities_;
};

class StaticProcess : public Process {
public:
  StaticProcess(co::CoroutineScheduler &scheduler, StageZero &stagezero,
                std::shared_ptr<ClientHandler> client,
                const stagezero::control::LaunchStaticProcessRequest &&req);

  absl::Status Start(co::Coroutine *c) override;
  bool WillNotify() const override { return req_.opts().notify(); }
  bool UseTelemetry() const override { return req_.opts().telemetry(); }

  int StartupTimeoutSecs() const override {
    return req_.opts().startup_timeout_secs();
  }

protected:
  int GetProcessGroupId() const override {
    if (interactive_) {
      // No process group for interactive processes.
      return pid_;
    }
    return -pid_;
  }
  absl::Status StartInternal(const std::vector<std::string> extra_env_vars,
                             bool send_start_event);
  absl::Status ForkAndExec(const std::vector<std::string> extra_env_vars);
  int Wait() override;
  stagezero::control::LaunchStaticProcessRequest req_;
};

class Zygote : public StaticProcess {
public:
  Zygote(co::CoroutineScheduler &scheduler, StageZero &stagezero,
         std::shared_ptr<ClientHandler> client,
         const stagezero::control::LaunchStaticProcessRequest &&req)
      : StaticProcess(scheduler, stagezero, client, std::move(req)) {}

  absl::Status Start(co::Coroutine *c) override;

  // Pid and pidfd of a spawned virtual process.  The pidfd is only valid on
  // linux.
  using SpawnResult = absl::StatusOr<std::pair<int, toolbelt::FileDescriptor>>;

  // Asks the zygote to fork the process and suspends the coroutine until the
  // zygote replies, so concurrent spawns are pipelined to the zygote rather
  // than blocking the scheduler.  The process is registered under its pid
  // before the coroutine resumes so that an exit notification for it is never
  // dropped.
  SpawnResult Spawn(std::shared_ptr<VirtualProcess> process,
                    const stagezero::control::LaunchVirtualProcessRequest &req,
                    const std::vector<std::shared_ptr<StreamInfo>> &streams,
                    co::Coroutine *c);

  bool IsZygote() const override { return true; }

  // True once the zygote has connected back and can spawn virtual processes.
  bool IsReadyToSpawn() const { return control_channel_open_; }

  // Takes the socket the zygote connected on and starts the coroutines that
  // send spawn requests and receive their responses over it.
  absl::Status OpenControlChannel(toolbelt::UnixSocket s);

  // Delivers an exit the zygote reported for a pid.  An exit for a pid that
  // isn't registered yet is held until the spawn response carrying that pid
  // is processed.
  void HandleExitNotification(int pid, int64_t status);

  // Called when the zygote's notification pipe reaches EOF, meaning the zygote
  // has exited.
  void HandleNotificationsClosed();

  void AddVirtualProcess(std::shared_ptr<VirtualProcess> p) {
    virtual_processes_.insert(p);
  }

  void RemoveVirtualProcess(std::shared_ptr<VirtualProcess> p) {
    virtual_processes_.erase(p);
  }

  void ForeachVirtualProcess(
      std::function<void(std::shared_ptr<VirtualProcess>)> fn) {
    for (auto &v : virtual_processes_) {
      fn(v);
    }
  }

private:
  struct SpawnReply;

  struct OutgoingSpawn {
    // Starts with 4 bytes reserved for the length written by SendMessage.
    std::vector<char> buffer;
    std::vector<toolbelt::FileDescriptor> fds;
  };

  std::pair<std::string, int> BuildZygoteSocketName();

  void SendSpawnRequests(co::Coroutine *c);
  void ReceiveSpawnResponses(co::Coroutine *c);
  SpawnResult CompleteSpawn(const control::SpawnResponse &response,
                            std::vector<toolbelt::FileDescriptor> fds,
                            const std::shared_ptr<VirtualProcess> &process);

  // Fails every outstanding spawn and makes both channel coroutines exit.
  void CloseControlChannel(const std::string &reason);

  // Responses are read from control_socket_ and requests are written to a dup
  // of it.  The scheduler adds an fd to epoll once, using the events of its
  // first waiter, so a reader and a writer can't wait on the same fd.
  toolbelt::UnixSocket control_socket_;
  toolbelt::UnixSocket control_write_socket_;
  bool control_channel_open_ = false;

  // The zygote answers requests in the order it receives them, so replies are
  // matched in order.
  std::deque<OutgoingSpawn> outgoing_spawns_;
  toolbelt::TriggerFd outgoing_spawns_trigger_;
  std::deque<std::shared_ptr<SpawnReply>> pending_spawn_replies_;

  // Exits reported while a spawn response was still being read, keyed by pid.
  absl::flat_hash_map<int, int64_t> early_exits_;
  bool notifications_closed_ = false;

  absl::flat_hash_set<std::shared_ptr<VirtualProcess>> virtual_processes_;
};

class VirtualProcess : public Process {
public:
  VirtualProcess(co::CoroutineScheduler &scheduler, StageZero &stagezero,
                 std::shared_ptr<ClientHandler> client,
                 const stagezero::control::LaunchVirtualProcessRequest &&req);

  absl::Status Start(co::Coroutine *c) override;
  bool WillNotify() const override { return req_.opts().notify(); }
  bool UseTelemetry() const override { return req_.opts().telemetry(); }
  int StartupTimeoutSecs() const override {
    return req_.opts().startup_timeout_secs();
  }

  void CloseNotifyPipe() { notify_pipe_.WriteFd().Reset(); }

  void Notify(int64_t status) override {
    (void)write(notify_pipe_.WriteFd().Fd(), &status, 8);
  }

  bool IsVirtual() const override { return true; }

private:
  int Wait() override;
  // Returns true if the process notified us that it is ready.
  bool WaitForReadiness(co::Coroutine *c);
  int WaitForZygoteNotification(co::Coroutine *c);

  stagezero::control::LaunchVirtualProcessRequest req_;
  toolbelt::Pipe notify_pipe_;
  std::shared_ptr<Zygote> zygote_;
};

} // namespace adastra::stagezero
