// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "stagezero/stagezero.h"
#include "absl/strings/str_format.h"
#include "proto/parameters.pb.h"
#include "stagezero/cgroup.h"
#include "stagezero/client_handler.h"
#include "toolbelt/sockets.h"
#include <fcntl.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
// For _NSGetExecutablePath
#include <mach-o/dyld.h>
#endif

namespace adastra::stagezero {

StageZero::StageZero(co::CoroutineScheduler &scheduler,
                     toolbelt::InetAddress addr, bool log_to_output,
                     const std::string &logdir, const std::string &log_level,
                     const std::string &runfiles_dir, int notify_fd, const std::string& cgroup_root_dir)
    : co_scheduler_(scheduler), addr_(addr), runfiles_dir_(runfiles_dir),
      notify_fd_(notify_fd), logger_("stagezero", log_to_output),
      cgroup_root_dir_(cgroup_root_dir) {
  logger_.SetLogLevel(log_level);
  // Add a global symbol for where we want log files.
  global_symbols_.AddSymbol("logdir", logdir, false);
}

StageZero::~StageZero() {
  // Clear this before other data members get destroyed.
  client_handlers_.clear();
}

void StageZero::Stop() {
  co_scheduler_.Stop();
}

void StageZero::CloseHandler(std::shared_ptr<ClientHandler> handler) {
  for (auto it = client_handlers_.begin(); it != client_handlers_.end(); it++) {
    if (*it == handler) {
      client_handlers_.erase(it);
      return;
    }
  }
}

absl::Status
StageZero::HandleIncomingConnection(toolbelt::TCPSocket &listen_socket,
                                    co::Coroutine *c) {
  absl::StatusOr<toolbelt::TCPSocket> s = listen_socket.Accept(c);
  if (!s.ok()) {
    return s.status();
  }

  if (absl::Status status = s->SetCloseOnExec(); !status.ok()) {
    return status;
  }

  std::shared_ptr<ClientHandler> handler =
      std::make_shared<ClientHandler>(*this, std::move(*s));
  client_handlers_.push_back(handler);

  coroutines_.insert(std::make_unique<co::Coroutine>(
      co_scheduler_, [ this, handler = std::move(handler) ](co::Coroutine * c) {

        handler->Run(c);
        handler->KillAllProcesses();
        CloseHandler(handler);
      },
      "Client handler"));

  return absl::OkStatus();
}

// This coroutine listens for incoming client connections on the given
// socket and spawns a handler coroutine to handle the communication with
// the client.
void StageZero::ListenerCoroutine(toolbelt::TCPSocket &listen_socket,
                                  co::Coroutine *c) {
  for (;;) {
    absl::Status status = HandleIncomingConnection(listen_socket, c);
    if (!status.ok()) {
      logger_.Log(toolbelt::LogLevel::kError,
                  "Unable to make incoming connection: %s",
                  status.ToString().c_str());
    }
  }
}

std::string GetRunfilesDir() {
  // Look for a directory with the suffix ".runfiles".
  char wd[PATH_MAX];
  char *p = getcwd(wd, sizeof(wd) - 1);
  if (p == nullptr) {
    return ".";
  }
  wd[sizeof(wd) - 1] = '\0';
  char *s = strstr(p, ".runfiles");
  if (s == nullptr) {
    // No .runfiles in current directory.  Let's use the executable
    // name and append .runfiles to see if that is a valid directory.
    char path[PATH_MAX];

#if defined(__APPLE__)
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) {
      return ".";
    }
#elif defined(__linux__)
    int n = readlink("/proc/self/exe", path, sizeof(path));
    if (n == -1) {
      return ".";
    }
    path[n] = '\0';
#else
#error "Unsupported OS"
#endif
    // Check for a valid directory.
    std::string dir = absl::StrFormat("%s.runfiles", path);
    struct stat st;
    if (stat(dir.c_str(), &st) == 0) {
      if (st.st_mode & S_IFDIR) {
        return dir;
      }
    }
    // No .runfiles at end of path, look for a .runfiles directory.
    s = strstr(path, ".runfiles");
    if (s == nullptr) {
      return ".";
    }
  }
  // Move forward to the next / or EOS.
  while (*s != '\0' && *s != '/') {
    s++;
  }
  // Overwrite terminating char with EOS.
  *s = '\0';
  return p;
}

absl::Status StageZero::Run() {
  if (absl::Status status = Start(); !status.ok()) {
    return status;
  }
  co_scheduler_.SetCompletionCallback(
      [this](co::Coroutine *c) { CoroutineFinished(c); });

  co_scheduler_.Run();

  Shutdown();
  return absl::OkStatus();
}

absl::Status StageZero::Start() {
  // Work out the runfiles directory and set a variable
  std::string runfiles_dir;
  char *runfiles = getenv("RUNFILES_DIR");
  if (!runfiles_dir_.empty()) {
    runfiles_dir = runfiles_dir_;
  } else if (runfiles == nullptr) {
    runfiles_dir = GetRunfilesDir();
  } else {
    runfiles_dir = runfiles;
  }
  global_symbols_.AddSymbol("runfiles_dir", runfiles_dir, false);

  logger_.Log(toolbelt::LogLevel::kInfo, "StageZero running on address %s",
              addr_.ToString().c_str());

  if (absl::Status status = listen_socket_.SetCloseOnExec(); !status.ok()) {
    return status;
  }

  if (absl::Status status = listen_socket_.SetReuseAddr(); !status.ok()) {
    return status;
  }

  if (absl::Status status = listen_socket_.SetReusePort(); !status.ok()) {
    return status;
  }

  if (absl::Status status = listen_socket_.Bind(addr_, true); !status.ok()) {
    return status;
  }

  // Notify listener that we are ready.
  if (notify_fd_.Valid()) {
    int64_t val = kReady;
    (void)::write(notify_fd_.Fd(), &val, 8);
  }

  // Start the listener coroutine.
  coroutines_.insert(std::make_unique<co::Coroutine>(
      co_scheduler_,
      [this](co::Coroutine *c) { ListenerCoroutine(listen_socket_, c); },
      "Listener Socket"));
  return absl::OkStatus();
}

void StageZero::Shutdown() {
  KillAllProcesses();

  // Notify that we are stopped.
  if (notify_fd_.Valid()) {
    int64_t val = kStopped;
    (void)::write(notify_fd_.Fd(), &val, 8);
  }
}

void StageZero::KillAllProcesses() {
  logger_.Log(toolbelt::LogLevel::kInfo,
              "Killing all processes on StageZero exit");
  // Copy all processes out of the processes_ map as we will
  // be removing them as they are killed.
  std::vector<std::shared_ptr<Process>> procs;

  for (auto & [ id, proc ] : processes_) {
    procs.push_back(proc);
  }
  for (auto &proc : procs) {
    proc->KillNow();
  }
}

void StageZero::KillAllProcesses(bool emergency, co::Coroutine *c) {
  // Copy all processes out of the processes_ map as we will
  // be removing them as they are killed.
  std::vector<std::shared_ptr<Process>> procs;

  for (auto & [ id, proc ] : processes_) {
    if (!emergency && proc->IsCritical()) {
      continue;
    }
    procs.push_back(proc);
  }
  for (auto &proc : procs) {
    proc->KillNow();
  }

  // Wait for all the processes to stop.
  for (;;) {
    bool all_dead = true;
    for (auto &proc : procs) {
      if (proc->IsRunning()) {
        all_dead = false;
        break;
      }
    }
    if (all_dead) {
      break;
    }
    c->Millisleep(100);
  }

  if (emergency) {
    AddCoroutine(std::make_unique<co::Coroutine>(
        co_scheduler_, [this](co::Coroutine *c2) {
          // An emergency abort also stops StageZero.
          c2->Sleep(1);
          logger_.Log(toolbelt::LogLevel::kFatal, "Emergency abort");
        }));
  }
}

absl::Status StageZero::RegisterCgroup(const Cgroup &cgroup, co::Coroutine *c) {
  return adastra::stagezero::CreateCgroup(cgroup, cgroup_root_dir_, logger_, c);
}

absl::Status StageZero::UnregisterCgroup(const std::string &cgroup) {
  return adastra::stagezero::RemoveCgroup(cgroup, cgroup_root_dir_, logger_);
}

absl::Status StageZero::SendProcessStartEvent(const std::string &process_id) {
  for (auto &client : client_handlers_) {
    (void)client->SendProcessStartEvent(process_id);
  }
  return absl::OkStatus();
}

absl::Status StageZero::SendProcessStopEvent(const std::string &process_id,
                                             bool exited, int exit_status,
                                             int term_signal) {
  for (auto &client : client_handlers_) {
    (void)client->SendProcessStopEvent(process_id, exited, exit_status,
                                       term_signal);
  }
  return absl::OkStatus();
}
absl::Status StageZero::SetParameter(const std::string &name,
                                     const parameters::Value &value,
                                     co::Coroutine *c) {
  if (absl::Status status = parameters_.SetParameter(name, value);
      !status.ok()) {
    return status;
  }
  return absl::OkStatus();
}

absl::Status
StageZero::DeleteParameters(const std::vector<std::string> &names,
                           co::Coroutine *c) {
  if (names.empty()) {
    parameters_.Clear();
    return absl::OkStatus();
  }
  for (auto &name : names) {
    if (absl::Status status = parameters_.DeleteParameter(name); !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

absl::Status
StageZero::UploadParameters(const std::vector<parameters::Parameter> &params,
                            co::Coroutine *c) {
  parameters_.Clear();
  for (auto &param : params) {
    if (absl::Status status = parameters_.SetParameter(param.name, param.value);
        !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

// Sending an event can wait, and a process can exit and be removed while it
// does, so these iterate over a copy of the processes.
std::vector<std::shared_ptr<Process>> StageZero::ProcessesSnapshot() const {
  std::vector<std::shared_ptr<Process>> procs;
  for (auto &[id, proc] : processes_) {
    procs.push_back(proc);
  }
  return procs;
}

void StageZero::SendParameterUpdateEventToProcesses(
    const std::string &name, const parameters::Value &value, co::Coroutine *c) {
  for (auto &proc : ProcessesSnapshot()) {
    proc->SendParameterUpdateEvent(name, value, c);
  }
}

void StageZero::SendParameterDeleteEventToProcesses(const std::string &name,
                                                    co::Coroutine *c) {
  for (auto &proc : ProcessesSnapshot()) {
    proc->SendParameterDeleteEvent(name, c);
  }
}

void StageZero::HandleParameterServerRequest(
    std::shared_ptr<Process> process,
    const adastra::proto::parameters::Request &req,
    adastra::proto::parameters::Response &resp,
    std::shared_ptr<ClientHandler> client, co::Coroutine *c) {
  switch (req.req_case()) {
  case adastra::proto::parameters::Request::kInit:
    process->SetWantsParameterEvents(req.init().events());
    break;

  case adastra::proto::parameters::Request::kSetParameter: {
    parameters::Value value;
    value.FromProto(req.set_parameter().parameter().value());
    if (req.set_parameter().parameter().name()[0] != '/') {
      // Local parameter
      if (absl::Status status = process->Parameters().SetParameter(
              req.set_parameter().parameter().name(), value);
          !status.ok()) {
        resp.mutable_set_parameter()->set_error(status.ToString());
      }
    } else {
      if (absl::Status status = parameters_.SetParameter(
              req.set_parameter().parameter().name(), value);
          !status.ok()) {
        resp.mutable_set_parameter()->set_error(status.ToString());
        break;
      }
      if (absl::Status status = client->SendParameterUpdateEvent(
              req.set_parameter().parameter().name(), value);
          !status.ok()) {
        resp.mutable_set_parameter()->set_error(status.ToString());
        break;
      }
    }
    if (req.set_parameter().parameter().name()[0] != '/') {
      // Locall parameter update.
      process->SendParameterUpdateEvent(req.set_parameter().parameter().name(),
                                        value, c);
    } else {
      SendParameterUpdateEventToProcesses(
          req.set_parameter().parameter().name(), value, c);
    }
    break;
  }
  case adastra::proto::parameters::Request::kDeleteParameter:
    if (req.delete_parameter().name()[0] != '/') {
      // Local parameter
      if (absl::Status status = process->Parameters().DeleteParameter(
              req.delete_parameter().name());
          !status.ok()) {
        resp.mutable_delete_parameter()->set_error(status.ToString());
        break;
      }
    } else {
      if (absl::Status status =
              parameters_.DeleteParameter(req.delete_parameter().name());
          !status.ok()) {
        resp.mutable_delete_parameter()->set_error(status.ToString());
        break;
      }
      if (absl::Status status =
              client->SendParameterDeleteEvent(req.delete_parameter().name());
          !status.ok()) {
        resp.mutable_delete_parameter()->set_error(status.ToString());
      }
    }
    if (req.delete_parameter().name()[0] != '/') {
      process->SendParameterDeleteEvent(req.delete_parameter().name(), c);
    } else {
      SendParameterDeleteEventToProcesses(req.delete_parameter().name(), c);
    }
    break;

  case adastra::proto::parameters::Request::kListParameters: {
    absl::StatusOr<std::vector<std::string>> local_para_names =
        process->Parameters().ListParameters();
    if (!local_para_names.ok()) {
      resp.mutable_list_parameters()->set_error(
          local_para_names.status().ToString());
      break;
    }
    for (auto &name : *local_para_names) {
      resp.mutable_list_parameters()->add_names(name);
    }
    absl::StatusOr<std::vector<std::string>> para_names =
        parameters_.ListParameters();
    if (!para_names.ok()) {
      resp.mutable_list_parameters()->set_error(para_names.status().ToString());
      break;
    }
    for (auto &name : *para_names) {
      resp.mutable_list_parameters()->add_names(name);
    }
    break;
  }

  case adastra::proto::parameters::Request::kGetAllParameters: {
    absl::StatusOr<std::vector<parameters::Parameter>> local_paras =
        process->Parameters().GetAllParameters();
    if (!local_paras.ok()) {
      resp.mutable_get_all_parameters()->set_error(
          local_paras.status().ToString());
      break;
    }
    for (auto &p : *local_paras) {
      p.ToProto(resp.mutable_get_all_parameters()->add_parameters());
    }
    absl::StatusOr<std::vector<parameters::Parameter>> paras =
        parameters_.GetAllParameters();
    if (!paras.ok()) {
      resp.mutable_get_all_parameters()->set_error(paras.status().ToString());
      break;
    }
    for (auto &p : *paras) {
      p.ToProto(resp.mutable_get_all_parameters()->add_parameters());
    }
    break;
  }
  case adastra::proto::parameters::Request::kGetParameter: {
    if (req.get_parameter().name()[0] != '/') {
      // Local parameter
      absl::StatusOr<parameters::Value> value =
          process->Parameters().GetParameter(req.get_parameter().name());
      if (!value.ok()) {
        resp.mutable_get_parameter()->set_error(value.status().ToString());
        break;
      }
      value->ToProto(resp.mutable_get_parameter()->mutable_value());
      break;
    }
    absl::StatusOr<parameters::Value> value =
        parameters_.GetParameter(req.get_parameter().name());
    if (!value.ok()) {
      resp.mutable_get_parameter()->set_error(value.status().ToString());
      break;
    }
    value->ToProto(resp.mutable_get_parameter()->mutable_value());
    break;
  }
  case adastra::proto::parameters::Request::kHasParameter:
    if (req.has_parameter().name()[0] != '/') {
      // Local parameter
      resp.mutable_has_parameter()->set_has(
          process->Parameters().HasParameter(req.has_parameter().name()));
      break;
    }

    resp.mutable_has_parameter()->set_has(
        parameters_.HasParameter(req.has_parameter().name()));
    break;

  default:
    resp.set_general_error("Unknown parameter request");
  }
}

void StageZero::HandleTelemetryServerStatus(
    std::shared_ptr<Process> proc, const adastra::proto::telemetry::Status &s,
    std::shared_ptr<ClientHandler> client, co::Coroutine *c) {
  absl::Status status =
      client->SendTelemetryStatusEvent(proc->GetId(), compute_, s);
  if (!status.ok()) {
    logger_.Log(toolbelt::LogLevel::kError,
                "Failed to send telemetry status event: %s",
                status.ToString().c_str());
  }
}

absl::Status
StageZero::SendTelemetryCommand(const std::string &process_id,
                                const adastra::proto::telemetry::Command &cmd,
                                co::Coroutine *c) {
  auto proc = FindProcess(process_id);
  if (proc == nullptr) {
    return absl::InternalError(absl::StrFormat(
        "Can't send telemetry command to %s: no such process", process_id));
  }
  return proc->SendTelemetryCommand(cmd, c);
}

} // namespace adastra::stagezero
