// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/strings/str_format.h"
#include "common/cgroup.h"
#include "common/stream_socket.h"
#include "common/parameters.h"
#include "stagezero/process.h"
#include "stagezero/symbols.h"
#include "toolbelt/logging.h"
#include "toolbelt/sockets.h"

#include <memory>
#include <string>

namespace adastra::stagezero {

constexpr int64_t kReady = 1;
constexpr int64_t kStopped = 2;

class ClientHandler;

class StageZero {
public:
  StageZero(co::CoroutineScheduler &scheduler, toolbelt::SocketAddress addr,
            bool log_to_output, const std::string &logdir,
            const std::string &log_level = "debug",
            const std::string &runfiles_dir = "", int notify_fd = -1,
            const std::string &cgroup_root_dir = "/sys/fs/cgroup");
  ~StageZero();

  // Start, run the scheduler until stopped, then Shutdown.
  absl::Status Run();
  void Stop();

  // For sharing the scheduler with other servers: Start adds StageZero's
  // coroutines to the scheduler without running it, the scheduler's completion
  // callback must pass every finished coroutine to CoroutineFinished, and
  // Shutdown is called after the scheduler stops.
  absl::Status Start();
  void Shutdown();
  void CoroutineFinished(co::Coroutine *c) { coroutines_.erase(c); }

  void ShowCoroutines() { co_scheduler_.Show(); }

private:
  friend class ClientHandler;
  friend class Zygote;
  friend class VirtualProcess;
  friend class Process;
  friend class StaticProcess;
  friend class Zygote;

  absl::Status HandleIncomingConnection(StreamSocket &listen_socket,
                                        co::Coroutine *c);

  void AddCoroutine(std::unique_ptr<co::Coroutine> c) {
    coroutines_.insert(std::move(c));
  }

  void CloseHandler(std::shared_ptr<ClientHandler> handler);
  void ListenerCoroutine(StreamSocket &listen_socket, co::Coroutine *c);

  absl::Status AddProcess(std::string id, std::shared_ptr<Process> process) {
    auto [it, inserted] =
        processes_.emplace(std::make_pair(std::move(id), std::move(process)));
    if (!inserted) {
      return absl::AlreadyExistsError(absl::StrFormat(
          "Process id '%s' is already registered to '%s' (pid %d)", it->first,
          it->second->Name(), it->second->GetPid()));
    }
    return absl::OkStatus();
  }

  bool AddProcessByName(std::string name, std::shared_ptr<Process> process) {
    auto [it, inserted] = processes_by_name_.emplace(
        std::make_pair(std::move(name), std::move(process)));
    return inserted;
  }

  absl::Status AddZygote(std::string name, std::string id,
                         std::shared_ptr<Zygote> zygote) {
    const int forked_pid = zygote->GetPid();
    if (absl::Status status = AddProcess(id, zygote); !status.ok()) {
      return status;
    }

    auto [it, z_inserted] = zygotes_.emplace(name, zygote);
    if (!z_inserted) {
      return absl::AlreadyExistsError(absl::StrFormat(
          "Zygote '%s' is already registered to process '%s' (pid %d); this "
          "launch forked pid %d",
          it->first, it->second->GetId(), it->second->GetPid(), forked_pid));
    }
    return absl::OkStatus();
  }

  bool AddVirtualProcess(int pid, std::shared_ptr<Process> proc) {
    auto [it, inserted] = virtual_processes_.emplace(pid, proc);
    return inserted;
  }

  absl::Status RemoveProcess(Process *proc) {
    if (proc->IsZygote()) {
      auto it = zygotes_.find(proc->Name());
      if (it == zygotes_.end()) {
        return absl::InternalError(
            absl::StrFormat("No such zygote %s", proc->Name()));
      }
      zygotes_.erase(it);
    }

    const std::string &id = proc->GetId();
    auto it = processes_.find(id);
    if (it == processes_.end()) {
      return absl::InternalError(absl::StrFormat("No such process %s", id));
    }
    RemoveProcessByName(proc);
    processes_.erase(it);

    return absl::OkStatus();
  }

  // Only daemons are in processes_by_name_, and a process that isn't one may
  // share a daemon's name, so only remove the entry if it is this process.
  void RemoveProcessByName(const Process *proc) {
    auto it = processes_by_name_.find(proc->Name());
    if (it != processes_by_name_.end() && it->second.get() == proc) {
      processes_by_name_.erase(it);
    }
  }

  void TryRemoveProcess(std::shared_ptr<Process> proc) {
    if (proc->IsZygote()) {
      auto it = zygotes_.find(proc->Name());
      if (it != zygotes_.end()) {
        zygotes_.erase(it);
      }
    } else if (proc->IsVirtual()) {
      auto it = virtual_processes_.find(proc->GetPid());
      if (it != virtual_processes_.end()) {
        virtual_processes_.erase(it);
      }
    }

    const std::string &id = proc->GetId();
    auto it = processes_.find(id);
    if (it != processes_.end()) {
      RemoveProcessByName(proc.get());
      processes_.erase(it);
    }
  }

  std::shared_ptr<Process> FindProcess(const std::string &id) {
    auto it = processes_.find(id);
    if (it == processes_.end()) {
      return nullptr;
    }
    return it->second;
  }

  std::shared_ptr<Process> FindProcessByName(const std::string &name) {
    auto it = processes_by_name_.find(name);
    if (it == processes_by_name_.end()) {
      return nullptr;
    }
    return it->second;
  }

  std::shared_ptr<Process> FindVirtualProcess(int pid) {
    auto it = virtual_processes_.find(pid);
    if (it == virtual_processes_.end()) {
      return nullptr;
    }
    return it->second;
  }

  absl::Status RemoveVirtualProcess(int pid) {
    auto it = virtual_processes_.find(pid);
    if (it == virtual_processes_.end()) {
      return absl::InternalError(absl::StrFormat("No such zygote %d", pid));
    }
    virtual_processes_.erase(it);
    return absl::OkStatus();
  }

  std::shared_ptr<Zygote> FindZygote(const std::string &name) {
    auto it = zygotes_.find(name);
    if (it == zygotes_.end()) {
      return nullptr;
    }
    return it->second;
  }

  bool AddCgroup(std::string name, Cgroup cgroup) {
    auto [it, inserted] =
        cgroups_.emplace(std::make_pair(std::move(name), std::move(cgroup)));
    return inserted;
  }

  absl::Status RemoveCgroup(const std::string &cgroup) {
    auto it = cgroups_.find(cgroup);
    if (it == cgroups_.end()) {
      return absl::InternalError(absl::StrFormat("No such cgroup %s", cgroup));
    }
    cgroups_.erase(it);
    return absl::OkStatus();
  }

  Cgroup *FindCgroup(const std::string &name) {
    auto it = cgroups_.find(name);
    if (it == cgroups_.end()) {
      return nullptr;
    }
    return &it->second;
  }

  void ListCgroups(std::function<void(const Cgroup &)> fn) {
    for (auto &[name, cgroup] : cgroups_) {
      fn(cgroup);
    }
  }

  void KillAllProcesses();
  void KillAllProcesses(bool emergency, co::Coroutine *c);

  absl::Status RegisterCgroup(const Cgroup &cgroup, co::Coroutine *c);
  absl::Status UnregisterCgroup(const std::string &cgroup);

  absl::Status SendProcessStartEvent(const std::string &process_id);
  absl::Status SendProcessStopEvent(const std::string &process_id, bool exited,
                                    int exit_status, int term_signal);
  std::vector<std::shared_ptr<Process>> ProcessesSnapshot() const;
  void SendParameterUpdateEventToProcesses(const std::string &name,
                                           const parameters::Value &value,
                                           co::Coroutine *c);
  void SendParameterDeleteEventToProcesses(const std::string &name,
                                           co::Coroutine *c);

  absl::Status SetParameter(const std::string &name,
                            const parameters::Value &value, co::Coroutine *c);
  absl::Status DeleteParameters(const std::vector<std::string> &names,
                                co::Coroutine *c);
  absl::Status
  UploadParameters(const std::vector<parameters::Parameter> &params,
                   co::Coroutine *c);

  void
  HandleParameterServerRequest(std::shared_ptr<Process> proc,
                               const adastra::proto::parameters::Request &req,
                               adastra::proto::parameters::Response &resp,
                               std::shared_ptr<ClientHandler> client,
                               co::Coroutine *c);

  void HandleTelemetryServerStatus(std::shared_ptr<Process> proc,
                                   const adastra::proto::telemetry::Status &s,
                                   std::shared_ptr<ClientHandler> client,
                                   co::Coroutine *c);

  absl::Status
  SendTelemetryCommand(const std::string &process_id,
                       const adastra::proto::telemetry::Command &cmd,
                       co::Coroutine *c);

  co::CoroutineScheduler &co_scheduler_;
  toolbelt::SocketAddress addr_;
  StreamSocket listen_socket_;
  std::string runfiles_dir_;
  toolbelt::FileDescriptor notify_fd_;
  std::string compute_;

  // All coroutines are owned by this set.
  absl::flat_hash_set<std::unique_ptr<co::Coroutine>> coroutines_;

  std::vector<std::shared_ptr<ClientHandler>> client_handlers_;
  bool running_ = false;
  absl::flat_hash_map<std::string, std::shared_ptr<Process>> processes_;
  absl::flat_hash_map<std::string, std::shared_ptr<Process>> processes_by_name_;

  absl::flat_hash_map<std::string, std::shared_ptr<Zygote>> zygotes_;
  absl::flat_hash_map<int, std::shared_ptr<Process>> virtual_processes_;
  toolbelt::Logger logger_;

  absl::flat_hash_map<std::string, Cgroup> cgroups_;

  SymbolTable global_symbols_;

  parameters::ParameterServer parameters_;
  std::string cgroup_root_dir_;

}; // namespace adastra::stagezero

} // namespace adastra::stagezero
