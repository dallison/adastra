// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "stagezero/client_handler.h"
#include "absl/strings/str_format.h"
#include "stagezero/cgroup.h"
#include "stagezero/stagezero.h"
#include "toolbelt/clock.h"
#include "toolbelt/hexdump.h"

#include <algorithm>
#include <iostream>

namespace adastra::stagezero {

  ClientHandler::ClientHandler(StageZero &stagezero, StreamSocket socket)
      : TCPClientHandler(stagezero.logger_, std::move(socket)), stagezero_(stagezero) {}

SymbolTable *ClientHandler::GetGlobalSymbols() const {
  return &stagezero_.global_symbols_;
}

co::CoroutineScheduler &ClientHandler::GetScheduler() const {
  return stagezero_.co_scheduler_;
}

std::shared_ptr<Zygote>
ClientHandler::FindZygote(const std::string &name) const {
  return stagezero_.FindZygote(name);
}

void ClientHandler::AddCoroutine(std::unique_ptr<co::Coroutine> c) {
  stagezero_.AddCoroutine(std::move(c));
}

const std::string &ClientHandler::GetCompute() const {
  return stagezero_.compute_;
}

void ClientHandler::StopAllCoroutines() {
  // Called in a forked child that is about to exec.  The child is running on
  // the stack of one of these coroutines, so they must not be destroyed;
  // abandon them instead.
  (void)new auto(std::move(stagezero_.coroutines_));
}

absl::Status ClientHandler::HandleMessage(const control::Request &req,
                                          control::Response &resp,
                                          co::Coroutine *c) {
  switch (req.request_case()) {
  case control::Request::kInit:
    HandleInit(req.init(), resp.mutable_init(), c);
    break;

  case control::Request::kLaunchStaticProcess:
    HandleLaunchStaticProcess(
        adastra::CloneMessage(req.launch_static_process()),
                              resp.mutable_launch(), c);
    break;

  case control::Request::kLaunchZygote:
    HandleLaunchZygote(adastra::CloneMessage(req.launch_zygote()),
                       resp.mutable_launch(), c);
    break;

  case control::Request::kLaunchVirtualProcess:
    HandleLaunchVirtualProcess(
        adastra::CloneMessage(req.launch_virtual_process()),
                               resp.mutable_launch(), c);
    break;

  case control::Request::kStop:
    HandleStopProcess(req.stop(), resp.mutable_stop(), c);
    break;

  case control::Request::kInputData:
    HandleInputData(req.input_data(), resp.mutable_input_data(), c);
    break;

  case control::Request::kCloseProcessFileDescriptor:
    HandleCloseProcessFileDescriptor(
        req.close_process_file_descriptor(),
        resp.mutable_close_process_file_descriptor(), c);
    break;

  case control::Request::kSetGlobalVariable:
    HandleSetGlobalVariable(req.set_global_variable(),
                            resp.mutable_set_global_variable(), c);
    break;
  case control::Request::kGetGlobalVariable:
    HandleGetGlobalVariable(req.get_global_variable(),
                            resp.mutable_get_global_variable(), c);
    break;

  case control::Request::kAbort:
    HandleAbort(req.abort(), resp.mutable_abort(), c);
    break;

  case control::Request::kAddCgroup:
    HandleAddCgroup(req.add_cgroup(), resp.mutable_add_cgroup(), c);
    break;

  case control::Request::kRemoveCgroup:
    HandleRemoveCgroup(req.remove_cgroup(), resp.mutable_remove_cgroup(), c);
    break;

  case control::Request::kFreezeCgroup:
    HandleFreezeCgroup(req.freeze_cgroup(), resp.mutable_freeze_cgroup(), c);
    break;

  case control::Request::kThawCgroup:
    HandleThawCgroup(req.thaw_cgroup(), resp.mutable_thaw_cgroup(), c);
    break;

  case control::Request::kKillCgroup:
    HandleKillCgroup(req.kill_cgroup(), resp.mutable_kill_cgroup(), c);
    break;

  case control::Request::kListCgroups:
    ListCgroups(req.list_cgroups(), resp.mutable_list_cgroups(), c);
    break;

  case control::Request::kSyncCgroups:
    HandleSyncCgroups(req.sync_cgroups(), resp.mutable_sync_cgroups(), c);
    break;

  case control::Request::kSetParameter:
    HandleSetParameter(req.set_parameter(), resp.mutable_set_parameter(), c);
    break;

  case control::Request::kDeleteParameters:
    HandleDeleteParameters(req.delete_parameters(),
                          resp.mutable_delete_parameters(), c);
    break;

  case control::Request::kUploadParameters:
    HandleUploadParameters(req.upload_parameters(),
                           resp.mutable_upload_parameters(), c);
    break;

  case control::Request::kSendTelemetryCommand:
    HandleSendTelemetryCommand(req.send_telemetry_command(),
                               resp.mutable_send_telemetry_command(), c);
    break;

  case control::Request::REQUEST_NOT_SET:
    return absl::InternalError("Protocol error: unknown request");
  }
  return absl::OkStatus();
}

void ClientHandler::HandleInit(const control::InitRequest &req,
                               control::InitResponse *response,
                               co::Coroutine *c) {
  absl::StatusOr<toolbelt::SocketAddress> s =
      Init(std::string(req.client_name()), req.event_mask(),
           [this]() -> absl::Status { return SendConnectEvent(); }, c);
  if (!s.ok()) {
    response->set_error(s.status().ToString());
    return;
  }
  stagezero_.compute_ = std::string(req.compute());
  SetEventChannel(*s, response);
  // Add a "compute" global symbol.
  stagezero_.global_symbols_.AddSymbol("compute", std::string(req.compute()),
                                       false);
}

void ClientHandler::HandleLaunchStaticProcess(
    const control::LaunchStaticProcessRequest &&req,
    control::LaunchResponse *response, co::Coroutine *c) {
  auto proc = std::make_shared<StaticProcess>(
      GetScheduler(), stagezero_, this->shared_from_this(), std::move(req));
  if (auto existing =
          proc->IsDaemon() ? stagezero_.FindProcessByName(proc->Name())
                           : nullptr;
      existing != nullptr) {
    ReportAlreadyRunning(*existing, response);
    return;
  }
  absl::Status status = proc->Start(c);
  if (!status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  std::string process_id = proc->GetId();
  response->set_process_id(process_id);
  response->set_pid(proc->GetPid());

  if (absl::Status status = stagezero_.AddProcess(process_id, proc);
      !status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  // Only daemons are shared by name, and only with launches that are also
  // daemons.  Processes that aren't daemons may share a name, such as a
  // oneshot in each of two subsystems, and each is its own process.
  if (proc->IsDaemon()) {
    stagezero_.AddProcessByName(proc->Name(), proc);
  }
  AddProcess(process_id, proc);
}

void ClientHandler::ReportAlreadyRunning(const Process &existing,
                                         control::LaunchResponse *response) {
  // A start event would race with the caller recording the process id from
  // this response, so none is sent.  The caller marks the process as running
  // from already_running instead.  Later events for a daemon go to every
  // client.
  response->set_process_id(existing.GetId());
  response->set_pid(existing.GetPid());
  response->set_already_running(true);
}

void ClientHandler::HandleLaunchZygote(
    const control::LaunchStaticProcessRequest &&req,
    control::LaunchResponse *response, co::Coroutine *c) {
  auto zygote = std::make_shared<Zygote>(GetScheduler(), stagezero_,
                                         shared_from_this(), std::move(req));
  // Every zygote is registered by name, daemon or not, so a relaunch is
  // checked against the zygote map.  Forking beside a running zygote would
  // leave two answering to one name.
  if (std::shared_ptr<Zygote> existing = stagezero_.FindZygote(zygote->Name());
      existing != nullptr) {
    if (existing->IsDaemon() != zygote->IsDaemon()) {
      // Sharing would leave a daemon stopped by a client that thinks it
      // owns it, or the reverse.
      response->set_error(absl::StrFormat(
          "Zygote %s is already running %s a daemon", zygote->Name(),
          existing->IsDaemon() ? "as" : "but not as"));
      return;
    }
    if (!existing->IsDaemon() && !processes_.contains(existing->GetId())) {
      // Events for a zygote that isn't a daemon only go to the client that
      // launched it, so another client told it was running would never hear
      // it stop.
      response->set_error(absl::StrFormat(
          "Zygote %s was launched by another client", zygote->Name()));
      return;
    }
    if (!existing->IsReadyToSpawn()) {
      // The caller would mark it running and then fail to spawn anything in
      // it.  A retry will find it ready.
      response->set_error(absl::StrFormat(
          "Zygote %s has not finished starting", zygote->Name()));
      return;
    }
    ReportAlreadyRunning(*existing, response);
    return;
  }
  absl::Status status = zygote->Start(c);
  if (!status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  std::string process_id = zygote->GetId();
  response->set_process_id(process_id);
  response->set_pid(zygote->GetPid());
  if (absl::Status status =
          stagezero_.AddZygote(zygote->Name(), process_id, zygote);
      !status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  if (zygote->IsDaemon()) {
    stagezero_.AddProcessByName(zygote->Name(), zygote);
  }
  AddProcess(process_id, zygote);
}

void ClientHandler::HandleLaunchVirtualProcess(
    const control::LaunchVirtualProcessRequest &&req,
    control::LaunchResponse *response, co::Coroutine *c) {
  auto proc = std::make_shared<VirtualProcess>(
      GetScheduler(), stagezero_, shared_from_this(), std::move(req));
  if (auto existing =
          proc->IsDaemon() ? stagezero_.FindProcessByName(proc->Name())
                           : nullptr;
      existing != nullptr) {
    ReportAlreadyRunning(*existing, response);
    return;
  }
  absl::Status status = proc->Start(c);
  if (!status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  std::string process_id = proc->GetId();
  response->set_process_id(process_id);
  response->set_pid(proc->GetPid());
  if (absl::Status status = stagezero_.AddProcess(process_id, proc);
      !status.ok()) {
    response->set_error(status.ToString());
    return;
  }
  if (proc->IsDaemon()) {
    stagezero_.AddProcessByName(proc->Name(), proc);
  }
  AddProcess(process_id, proc);
}

void ClientHandler::HandleStopProcess(const control::StopProcessRequest &req,
                                      control::StopProcessResponse *response,
                                      co::Coroutine *c) {
  std::shared_ptr<Process> proc =
      stagezero_.FindProcess(std::string(req.process_id()));
  if (proc == nullptr) {
    response->set_error(
        absl::StrFormat("No such process %s", req.process_id()));
    return;
  }
  absl::Status status = proc->Stop(c);
  if (!status.ok()) {
    response->set_error(absl::StrFormat("Failed to stop process %s: %s",
                                        req.process_id(), status.ToString()));
  }
}

void ClientHandler::HandleInputData(const control::InputDataRequest &req,
                                    control::InputDataResponse *response,
                                    co::Coroutine *c) {
  std::shared_ptr<Process> proc =
      stagezero_.FindProcess(std::string(req.process_id()));
  if (proc == nullptr) {
    response->set_error(
        absl::StrFormat("No such process %s", req.process_id()));
    return;
  }
  if (absl::Status status =
          proc->SendInput(req.fd(), std::string(req.data()), c);
      !status.ok()) {
    response->set_error(
        absl::StrFormat("Unable to send input data to process %s: %s",
                        req.process_id(), status.ToString()));
  }
}

void ClientHandler::HandleCloseProcessFileDescriptor(
    const control::CloseProcessFileDescriptorRequest &req,
    control::CloseProcessFileDescriptorResponse *response, co::Coroutine *c) {
  std::shared_ptr<Process> proc =
      stagezero_.FindProcess(std::string(req.process_id()));
  if (proc == nullptr) {
    response->set_error(
        absl::StrFormat("No such process %s", req.process_id()));
    return;
  }
  if (absl::Status status = proc->CloseFileDescriptor(req.fd()); !status.ok()) {
    response->set_error(status.ToString());
  }
}

absl::Status
ClientHandler::SendProcessStartEvent(const std::string &process_id) {
  auto event = std::make_shared<control::Event>();
  auto start = event->mutable_start();
  start->set_process_id(process_id);
  return QueueEvent(std::move(event));
}

absl::Status ClientHandler::SendConnectEvent() {
  auto event = std::make_shared<control::Event>();
  (void)event->mutable_connect();
  return QueueEvent(std::move(event));
}

absl::Status ClientHandler::SendProcessStopEvent(const std::string &process_id,
                                                 bool exited, int exit_status,
                                                 int term_signal) {
  auto event = std::make_shared<control::Event>();
  auto stop = event->mutable_stop();
  stop->set_process_id(process_id);
  if (exited) {
    stop->set_reason(control::StopEvent::EXIT);
    stop->set_sig_or_status(exit_status);
  } else {
    stop->set_reason(control::StopEvent::SIGNAL);
    stop->set_sig_or_status(term_signal);
  }

  return QueueEvent(std::move(event));
}

absl::Status ClientHandler::SendOutputEvent(const std::string& name,
  const std::string &process_id,
                                            int fd, const char *data,
                                            size_t len) {
  if ((event_mask_ & kOutputEvents) == 0) {
    return absl::OkStatus();
  }
  auto event = std::make_shared<control::Event>();
  auto output = event->mutable_output();
  output->set_process_id(process_id);
#if defined(ADASTRA_USE_PHASER)
  output->set_data(std::string_view(data, len));
#else
  output->set_data(data, len);
#endif
  output->set_fd(fd);
  output->set_name(name);
  return QueueEvent(std::move(event));
}

absl::Status
ClientHandler::SendParameterUpdateEvent(const std::string &name,
                                        const parameters::Value &value) {
  if ((event_mask_ & kParameterEvents) == 0) {
    return absl::OkStatus();
  }
  auto event = std::make_shared<control::Event>();
  auto p = event->mutable_parameter();
  auto u = p->mutable_update();
  u->set_name(name);
  value.ToProto(u->mutable_value());
  return QueueEvent(std::move(event));
}

absl::Status ClientHandler::SendParameterDeleteEvent(const std::string &name) {
  if ((event_mask_ & kParameterEvents) == 0) {
    return absl::OkStatus();
  }
  auto event = std::make_shared<control::Event>();
  auto p = event->mutable_parameter();
#if defined(ADASTRA_USE_PHASER)
  p->set_delete(name);
#else
  p->set_delete_(name);
#endif
  return QueueEvent(std::move(event));
}

absl::Status ClientHandler::SendTelemetryStatusEvent(
  const std::string& process_id, const std::string& compute,
    const adastra::proto::telemetry::Status &status) {
  if ((event_mask_ & kTelemetryEvents) == 0) {
    return absl::OkStatus();
  }
  auto event = std::make_shared<control::Event>();
  auto t = event->mutable_telemetry();
  t->set_process_id(process_id);
  t->set_compute(compute);
  t->set_timestamp(toolbelt::Now());
  adastra::CopyMessage(status, t->mutable_telemetry());
  return QueueEvent(std::move(event));
}

void ClientHandler::KillAllProcesses() {
  // Copy all processes out of the processes_ map as we will
  // be removing them as they are killed.  Detached processes and daemons
  // outlive the client that launched them.
  std::vector<std::shared_ptr<Process>> procs;

  for (auto & [ id, proc ] : processes_) {
    if (!proc->IsDetached() && !proc->IsDaemon()) {
      procs.push_back(proc);
    }
  }
  for (auto &proc : procs) {
    proc->KillNow();
  }
}

absl::Status ClientHandler::RemoveProcess(Process *proc) {
  std::string id = proc->GetId();
  auto it = processes_.find(id);
  if (it == processes_.end()) {
    return absl::InternalError(absl::StrFormat("No such process %s", id));
  }
  processes_.erase(it);

  return stagezero_.RemoveProcess(proc);
}

void ClientHandler::TryRemoveProcess(std::shared_ptr<Process> proc) {
  std::string id = proc->GetId();
  auto it = processes_.find(id);
  if (it != processes_.end()) {
    processes_.erase(it);
  }

  stagezero_.TryRemoveProcess(proc);
}

void ClientHandler::HandleSetGlobalVariable(
    const control::SetGlobalVariableRequest &req,
    control::SetGlobalVariableResponse *response, co::Coroutine *c) {
  stagezero_.global_symbols_.AddSymbol(
      std::string(req.name()), std::string(req.value()), req.exported());
}

void ClientHandler::HandleGetGlobalVariable(
    const control::GetGlobalVariableRequest &req,
    control::GetGlobalVariableResponse *response, co::Coroutine *c) {
  Symbol *sym = stagezero_.global_symbols_.FindSymbol(std::string(req.name()));
  if (sym == nullptr) {
    response->set_error(absl::StrFormat("No such variable %s", req.name()));
    return;
  }
  response->set_name(sym->Name());
  response->set_value(sym->Value());
  response->set_exported(sym->Exported());
}

void ClientHandler::HandleAbort(const control::AbortRequest &req,
                                control::AbortResponse *response,
                                co::Coroutine *c) {
  GetLogger().Log(toolbelt::LogLevel::kError, "Aborting all processes: %s",
                  std::string(req.reason()).c_str());
  stagezero_.KillAllProcesses(req.emergency(), c);
  GetLogger().Log(toolbelt::LogLevel::kError, "All processes aborted: %s",
                  std::string(req.reason()).c_str());
}

void ClientHandler::HandleAddCgroup(const control::AddCgroupRequest &req,
                                    control::AddCgroupResponse *response,
                                    co::Coroutine *c) {
  Cgroup cgroup;
  cgroup.FromProto(req.cgroup());

  // The early boot supervisor registers cgroups before capcom adds the same
  // ones, so adding a cgroup again with the same settings succeeds.
  const std::string cgroup_name(req.cgroup().name());
  if (Cgroup *existing = stagezero_.FindCgroup(cgroup_name);
      existing != nullptr && *existing == cgroup) {
    return;
  }
  if (!stagezero_.AddCgroup(cgroup_name, cgroup)) {
    response->set_error(absl::StrFormat(
        "Failed to add cgroup '%s' as it already exists", req.cgroup().name()));
    return;
  }
  if (absl::Status status = stagezero_.RegisterCgroup(cgroup, c); !status.ok()) {
    response->set_error(absl::StrFormat("Failed to register cgroup '%s': %s",
                                        req.cgroup().name(),
                                        status.ToString()));
  }
}

void ClientHandler::HandleRemoveCgroup(const control::RemoveCgroupRequest &req,
                                       control::RemoveCgroupResponse *response,
                                       co::Coroutine *c) {
  // A cgroup that still has processes in it, such as daemons started by the
  // early boot supervisor, stays in place and registered.
  const std::string cgroup_name(req.cgroup());
  absl::StatusOr<bool> occupied =
      CgroupHasOccupants(cgroup_name, stagezero_.cgroup_root_dir_);
  if (!occupied.ok()) {
    response->set_error(absl::StrFormat("Failed to inspect cgroup %s: %s",
                                        req.cgroup(),
                                        occupied.status().ToString()));
    return;
  }
  if (*occupied) {
    GetLogger().Log(toolbelt::LogLevel::kInfo,
                    "Keeping cgroup %s as processes or child cgroups are "
                    "still in it",
                    cgroup_name.c_str());
    return;
  }
  if (absl::Status status = stagezero_.RemoveCgroup(cgroup_name);
      !status.ok()) {
    response->set_error(absl::StrFormat("Failed to remove cgroup %s: %s",
                                        req.cgroup(), status.ToString()));
    return;
  }
  if (absl::Status status = stagezero_.UnregisterCgroup(cgroup_name);
      !status.ok()) {
    response->set_error(absl::StrFormat("Failed to unregister cgroup %s: %s",
                                        req.cgroup(), status.ToString()));
  }
}

void ClientHandler::HandleFreezeCgroup(const control::FreezeCgroupRequest &req,
                                       control::FreezeCgroupResponse *response,
                                       co::Coroutine *c) {
  if (absl::Status status = adastra::stagezero::FreezeCgroup(
          std::string(req.cgroup()), stagezero_.cgroup_root_dir_, GetLogger());
      !status.ok()) {
    response->set_error(absl::StrFormat("Failed to freeze cgroup %s: %s",
                                        req.cgroup(), status.ToString()));
  }
}

void ClientHandler::HandleThawCgroup(const control::ThawCgroupRequest &req,
                                     control::ThawCgroupResponse *response,
                                     co::Coroutine *c) {

  if (absl::Status status = adastra::stagezero::ThawCgroup(
          std::string(req.cgroup()), stagezero_.cgroup_root_dir_, GetLogger());
      !status.ok()) {
    response->set_error(absl::StrFormat("Failed to freeze cgroup %s: %s",
                                        req.cgroup(), status.ToString()));
  }
}

void ClientHandler::HandleKillCgroup(const control::KillCgroupRequest &req,
                                     control::KillCgroupResponse *response,
                                     co::Coroutine *c) {
  if (absl::Status status = adastra::stagezero::KillCgroup(
          std::string(req.cgroup()), stagezero_.cgroup_root_dir_, GetLogger());
      !status.ok()) {
    response->set_error(absl::StrFormat("Failed to freeze cgroup %s: %s",
                                        req.cgroup(), status.ToString()));
  }
}

void ClientHandler::ListCgroups(const control::ListCgroupsRequest &req,
                                control::ListCgroupsResponse *response,
                                co::Coroutine *c) {
  stagezero_.ListCgroups([response](const Cgroup &cgroup) {
    cgroup.ToProto(adastra::MessagePtr(response->add_cgroups()));
  });
}

void ClientHandler::HandleSyncCgroups(const control::SyncCgroupsRequest &req,
                                      control::SyncCgroupsResponse *response,
                                      co::Coroutine *c) {
  std::vector<Cgroup> desired;
  desired.reserve(req.cgroups_size());
  for (const auto &cg : req.cgroups()) {
    Cgroup cgroup;
    cgroup.FromProto(cg);
    desired.push_back(std::move(cgroup));
  }
  // Sorting by name puts parents before their children, which the kernel
  // needs as it doesn't create intermediate cgroup directories.
  std::stable_sort(
      desired.begin(), desired.end(),
      [](const Cgroup &a, const Cgroup &b) { return a.name < b.name; });
  desired.erase(std::unique(desired.begin(), desired.end(),
                            [](const Cgroup &a, const Cgroup &b) {
                              return a.name == b.name;
                            }),
                desired.end());

  std::vector<std::string> unwanted;
  stagezero_.ListCgroups([&desired, &unwanted](const Cgroup &cgroup) {
    if (std::none_of(desired.begin(), desired.end(), [&](const Cgroup &d) {
          return d.name == cgroup.name;
        })) {
      unwanted.push_back(cgroup.name);
    }
  });
  // Children go before their parents.  Removal is best effort so that a busy
  // cgroup doesn't stop the rest from being set up.
  std::sort(unwanted.rbegin(), unwanted.rend());
  for (auto &name : unwanted) {
    absl::StatusOr<bool> occupied =
        CgroupHasOccupants(name, stagezero_.cgroup_root_dir_);
    if (!occupied.ok() || *occupied) {
      GetLogger().Log(toolbelt::LogLevel::kInfo,
                      "SyncCgroups: keeping cgroup %s: %s", name.c_str(),
                      occupied.ok() ? "processes or child cgroups are in it"
                                    : occupied.status().ToString().c_str());
      continue;
    }
    if (absl::Status status = stagezero_.UnregisterCgroup(name); !status.ok()) {
      GetLogger().Log(toolbelt::LogLevel::kWarning,
                      "SyncCgroups: failed to remove cgroup %s: %s",
                      name.c_str(), status.ToString().c_str());
      continue;
    }
    (void)stagezero_.RemoveCgroup(name);
  }

  for (auto &cgroup : desired) {
    if (Cgroup *existing = stagezero_.FindCgroup(cgroup.name);
        existing != nullptr && *existing == cgroup) {
      continue;
    }
    if (absl::Status status = stagezero_.RegisterCgroup(cgroup, c);
        !status.ok()) {
      response->set_error(absl::StrFormat("Failed to register cgroup %s: %s",
                                          cgroup.name, status.ToString()));
      return;
    }
    // Registering can yield to other clients, which may change the map.
    if (Cgroup *existing = stagezero_.FindCgroup(cgroup.name);
        existing != nullptr) {
      *existing = cgroup;
    } else {
      stagezero_.AddCgroup(cgroup.name, cgroup);
    }
  }
}

void ClientHandler::HandleSetParameter(const control::SetParameterRequest &req,
                                       control::SetParameterResponse *response,
                                       co::Coroutine *c) {
  parameters::Value v;
  v.FromProto(req.value());
  if (absl::Status status =
          stagezero_.SetParameter(std::string(req.name()), v, c);
      !status.ok()) {
    response->set_error(status.ToString());
  }
}

void ClientHandler::HandleDeleteParameters(
    const control::DeleteParametersRequest &req,
    control::DeleteParametersResponse *response, co::Coroutine *c) {
  std::vector<std::string> names;
  for (const auto &n : req.names()) {
    names.emplace_back(n);
  }
  if (absl::Status status = stagezero_.DeleteParameters(names, c);
      !status.ok()) {
    response->set_error(status.ToString());
  }
}

void ClientHandler::HandleUploadParameters(
    const control::UploadParametersRequest &req,
    control::UploadParametersResponse *response, co::Coroutine *c) {
  std::vector<parameters::Parameter> params;

  for (const auto &p : req.parameters()) {
    parameters::Value v;
    v.FromProto(p.value());
    params.push_back({std::string(p.name()), std::move(v)});
  }

  if (absl::Status status = stagezero_.UploadParameters(params, c);
      !status.ok()) {
    response->set_error(status.ToString());
    return;
  }
}

void ClientHandler::HandleSendTelemetryCommand(
    const control::SendTelemetryCommandRequest &req,
    control::SendTelemetryCommandResponse *response, co::Coroutine *c) {
  if (absl::Status status = stagezero_.SendTelemetryCommand(
          std::string(req.process_id()), req.command(), c);
      !status.ok()) {
    response->set_error(status.ToString());
  }
}
} // namespace adastra::stagezero
