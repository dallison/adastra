// Copyright 2026 General Motors
// All Rights Reserved
// See LICENSE file for licensing information.

#include "early_boot/early_boot.h"

#include "absl/strings/str_format.h"
#include "common/event.h"
#include "proto/text_format.h"
#include "toolbelt/fd.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <unistd.h>

namespace adastra::early_boot {

namespace {

constexpr std::chrono::seconds kInitialRestartDelay{1};
constexpr int kDefaultMaxRestartDelaySecs = 32;

const char *KindName(int kind) {
  switch (kind) {
  case proto::STATIC:
    return "static process";
  case proto::ZYGOTE:
    return "zygote";
  case proto::VIRTUAL:
    return "virtual process";
  default:
    return "process";
  }
}

} // namespace

EarlyBoot::EarlyBoot(co::CoroutineScheduler &scheduler,
                     toolbelt::SocketAddress stagezero_addr,
                     std::string config_file, std::string client_name,
                     const std::string &log_level, int max_restart_delay_secs,
                     std::function<void()> on_shutdown_complete)
    : scheduler_(scheduler), stagezero_addr_(std::move(stagezero_addr)),
      config_file_(std::move(config_file)),
      client_name_(std::move(client_name)),
      max_restart_delay_secs_(max_restart_delay_secs > 0
                                  ? max_restart_delay_secs
                                  : kDefaultMaxRestartDelaySecs),
      on_shutdown_complete_(std::move(on_shutdown_complete)),
      logger_("early_boot") {
  logger_.SetLogLevel(log_level);
}

std::chrono::seconds EarlyBoot::ClampDelay(std::chrono::seconds delay) const {
  return std::clamp(delay, kInitialRestartDelay,
                    std::chrono::seconds(max_restart_delay_secs_));
}

absl::Status EarlyBoot::AddStream(const proto::Stream &s, int fd,
                                  std::vector<Stream> &streams) {
  Stream stream;
  switch (s.where()) {
  case proto::Stream::LOGGER:
    stream.disposition = Stream::Disposition::kLog;
    break;
  case proto::Stream::STAGEZERO:
    stream.disposition = Stream::Disposition::kStageZero;
    break;
  case proto::Stream::FILE:
    if (s.filename().empty()) {
      return absl::InvalidArgumentError("FILE stream has no filename");
    }
    stream.disposition = Stream::Disposition::kFile;
    stream.data = std::string(s.filename());
    break;
  case proto::Stream::CLOSE:
    stream.disposition = Stream::Disposition::kClose;
    break;
  case proto::Stream::CLIENT:
    stream.disposition = Stream::Disposition::kClient;
    break;
  default:
    return absl::InvalidArgumentError(
        absl::StrFormat("Unknown stream disposition %d", s.where()));
  }
  // LOGGER is the default and makes no sense for stdin, so an unset stdin is
  // left alone.
  if (fd == STDIN_FILENO && stream.disposition == Stream::Disposition::kLog) {
    return absl::OkStatus();
  }
  stream.direction = fd == STDIN_FILENO ? Stream::Direction::kInput
                                        : Stream::Direction::kOutput;
  stream.tty = s.tty();
  stream.stream_fd = fd;
  streams.push_back(std::move(stream));
  return absl::OkStatus();
}

absl::Status EarlyBoot::BuildEntry(const proto::Process &p, Entry &entry) {
  if (p.name().empty()) {
    return absl::InvalidArgumentError("Process has no name");
  }
  const char *kind = KindName(p.kind());
  switch (p.kind()) {
  case proto::STATIC:
  case proto::ZYGOTE:
    entry.kind =
        p.kind() == proto::STATIC ? Entry::Kind::kStatic : Entry::Kind::kZygote;
    if (p.executable().empty()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("%s %s has no executable", kind, p.name()));
    }
    if (p.has_virtual_process()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "%s %s must not have virtual_process", kind, p.name()));
    }
    if (p.kind() == proto::ZYGOTE && p.oneshot()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("zygote %s cannot be oneshot", p.name()));
    }
    entry.executable = p.executable();
    break;
  case proto::VIRTUAL:
    entry.kind = Entry::Kind::kVirtual;
    if (!p.executable().empty()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("%s %s must not have an executable", kind, p.name()));
    }
    if (p.virtual_process().zygote().empty()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("%s %s has no zygote", kind, p.name()));
    }
    if (p.virtual_process().dso().empty() &&
        p.virtual_process().main_func().empty()) {
      return absl::InvalidArgumentError(
          absl::StrFormat("%s %s needs a dso or main_func", kind, p.name()));
    }
    entry.zygote = p.virtual_process().zygote();
    entry.dso = p.virtual_process().dso();
    entry.main_func = p.virtual_process().main_func();
    break;
  default:
    return absl::InvalidArgumentError(
        absl::StrFormat("Process %s has unknown kind %d", p.name(), p.kind()));
  }
  entry.name = p.name();
  entry.oneshot = p.oneshot();

  stagezero::ProcessOptions &opts = entry.options;
  const proto::ProcessOptions &po = p.options();
  opts.description = std::string(po.description());
  for (const auto &var : po.vars()) {
    opts.vars.push_back({.name = std::string(var.name()),
                         .value = std::string(var.value()),
                         .exported = var.exported()});
  }
  for (const auto &arg : po.args()) {
    opts.args.emplace_back(arg);
  }
  for (const auto &param : po.parameters()) {
    parameters::Parameter parameter;
    parameter.FromProto(param);
    opts.parameters.push_back(std::move(parameter));
  }
  opts.startup_timeout_secs = po.has_startup_timeout_secs()
                                  ? po.startup_timeout_secs()
                                  : stagezero::kDefaultStartupTimeout;
  opts.sigint_shutdown_timeout_secs =
      po.has_sigint_shutdown_timeout_secs()
          ? po.sigint_shutdown_timeout_secs()
          : stagezero::kDefaultSigIntShutdownTimeout;
  opts.sigterm_shutdown_timeout_secs =
      po.has_sigterm_shutdown_timeout_secs()
          ? po.sigterm_shutdown_timeout_secs()
          : stagezero::kDefaultSigTermShutdownTimeout;
  opts.telemetry = po.has_telemetry_shutdown() ? po.telemetry_shutdown() : true;
  opts.telemetry_shutdown_timeout_secs =
      po.has_telemetry_shutdown_timeout_secs()
          ? po.telemetry_shutdown_timeout_secs()
          : stagezero::kDefaultTelemetryShutdownTimeout;
  opts.notify = po.notify();
  opts.interactive = p.interactive();
  opts.user = po.user();
  opts.group = po.group();
  opts.cgroup = po.cgroup();
  opts.daemon = po.daemon();
  if (po.has_ns()) {
    Namespace ns;
    ns.FromProto(po.ns());
    opts.ns = ns;
  }
  if (po.has_kernel_scheduler_policy()) {
    opts.kernel_scheduler_policy.FromProto(po.kernel_scheduler_policy());
  }
  for (int cpu : po.cpus()) {
    opts.cpus.push_back(cpu);
  }
  if (po.has_capabilities()) {
    opts.capabilities.FromProto(po.capabilities());
  }
  opts.virtual_process_user = po.virtual_process_user();
  opts.virtual_process_group = po.virtual_process_group();

  if (p.interactive()) {
    if (p.has_stdin() || p.has_stdout() || p.has_stderr()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "%s %s is interactive so cannot have stdin, stdout or stderr", kind,
          p.name()));
    }
    return absl::OkStatus();
  }
  if (absl::Status status = AddStream(p.stdin(), STDIN_FILENO, opts.streams);
      !status.ok()) {
    return status;
  }
  if (absl::Status status = AddStream(p.stdout(), STDOUT_FILENO, opts.streams);
      !status.ok()) {
    return status;
  }
  return AddStream(p.stderr(), STDERR_FILENO, opts.streams);
}

absl::Status EarlyBoot::LoadConfig() {
  std::ifstream ifs(config_file_);
  if (!ifs.is_open()) {
    return absl::InternalError(absl::StrFormat("Failed to open %s: %s",
                                               config_file_, strerror(errno)));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  proto::ProcessList list;
  if (absl::Status status = adastra::ParseTextFormat(ss.str(), &list);
      !status.ok()) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Failed to parse %s: %s", config_file_,
                        status.message()));
  }

  for (const auto &var : list.global_variables()) {
    global_variables_.push_back({.name = std::string(var.name()),
                                 .value = std::string(var.value()),
                                 .exported = var.exported()});
  }
  for (const auto &param : list.global_parameters()) {
    parameters::Parameter parameter;
    parameter.FromProto(param);
    global_parameters_.push_back(std::move(parameter));
  }

  for (const auto &process : list.processes()) {
    if (process.disabled()) {
      logger_.Log(toolbelt::LogLevel::kInfo, "Skipping disabled process %s",
                  std::string(process.name()).c_str());
      continue;
    }
    if (std::any_of(entries_.begin(), entries_.end(),
                    [&](const Entry &e) { return e.name == process.name(); })) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Duplicate process %s", process.name()));
    }
    Entry entry;
    if (absl::Status status = BuildEntry(process, entry); !status.ok()) {
      return status;
    }
    entries_.push_back(std::move(entry));
  }
  if (entries_.empty()) {
    logger_.Log(toolbelt::LogLevel::kWarning, "%s has no enabled processes",
                config_file_.c_str());
  }

  auto find_cgroup = [this](const std::string &name) {
    return std::find_if(cgroups_.begin(), cgroups_.end(),
                        [&](const Cgroup &cg) { return cg.name == name; });
  };
  for (const auto &cgroup : list.cgroups()) {
    // A root cgroup with nothing set does nothing.
    if (cgroup.name().empty() &&
        cgroup.type() == stagezero::config::Cgroup::CG_DOMAIN &&
        !cgroup.has_cpuset() && !cgroup.has_cpu() && !cgroup.has_memory() &&
        !cgroup.has_io() && !cgroup.has_pid() && !cgroup.has_rdma()) {
      continue;
    }
    if (find_cgroup(std::string(cgroup.name())) != cgroups_.end()) {
      continue;
    }
    Cgroup cg;
    cg.FromProto(cgroup);
    cgroups_.push_back(std::move(cg));
  }
  for (auto &entry : entries_) {
    const std::string &cgroup = entry.options.cgroup;
    if (!cgroup.empty() && find_cgroup(cgroup) == cgroups_.end()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Process %s uses cgroup %s, which is not in the cgroups list",
          entry.name, cgroup));
    }
  }
  return absl::OkStatus();
}

absl::Status EarlyBoot::SendCommand(std::shared_ptr<Command> cmd,
                                    co::Coroutine *c) {
  return command_pipe_.Write(std::move(cmd), c);
}

absl::Status EarlyBoot::LaunchEntry(size_t index, co::Coroutine *c) {
  Entry &entry = entries_[index];
  entry.state = Entry::State::kLaunching;
  absl::StatusOr<stagezero::Client::LaunchedProcess> launched;
  switch (entry.kind) {
  case Entry::Kind::kStatic:
    logger_.Log(toolbelt::LogLevel::kInfo, "Launching process %s (%s)",
                entry.name.c_str(), entry.executable.c_str());
    launched = client_.LaunchStaticProcess(entry.name, entry.executable,
                                           entry.options, c);
    break;
  case Entry::Kind::kZygote:
    logger_.Log(toolbelt::LogLevel::kInfo, "Launching zygote %s (%s)",
                entry.name.c_str(), entry.executable.c_str());
    launched =
        client_.LaunchZygote(entry.name, entry.executable, entry.options, c);
    break;
  case Entry::Kind::kVirtual:
    logger_.Log(toolbelt::LogLevel::kInfo,
                "Launching virtual process %s (zygote %s, dso '%s', "
                "main_func '%s')",
                entry.name.c_str(), entry.zygote.c_str(), entry.dso.c_str(),
                entry.main_func.c_str());
    launched = client_.LaunchVirtualProcess(entry.name, entry.zygote, entry.dso,
                                            entry.main_func, entry.options, c);
    break;
  }
  if (!launched.ok()) {
    return launched.status();
  }
  entry.process_id = launched->process_id;
  process_id_to_index_[entry.process_id] = index;
  logger_.Log(toolbelt::LogLevel::kDebug, "Launched %s: pid %d, process id %s",
              entry.name.c_str(), launched->pid, entry.process_id.c_str());
  if (launched->already_running) {
    // No start event is sent for a daemon that is already running.
    logger_.Log(toolbelt::LogLevel::kInfo, "Daemon %s is already running",
                entry.name.c_str());
    entry.state = Entry::State::kRunning;
    start_trigger_.Trigger();
  }
  return absl::OkStatus();
}

void EarlyBoot::ScheduleRestart(size_t index) {
  Entry &entry = entries_[index];
  if (shutting_down_) {
    entry.state = Entry::State::kDone;
    stop_trigger_.Trigger();
    return;
  }
  entry.state = Entry::State::kStopped;
  logger_.Log(toolbelt::LogLevel::kInfo, "Restarting %s in %d seconds",
              entry.name.c_str(),
              static_cast<int>(entry.restart_delay.count()));
  entry.restart_at = std::chrono::steady_clock::now() + entry.restart_delay;
  entry.restart_delay = ClampDelay(entry.restart_delay * 2);
  restart_trigger_.Trigger();
}

void EarlyBoot::LauncherCoroutine(co::Coroutine *c) {
  for (;;) {
    absl::StatusOr<std::shared_ptr<Command>> cmd = command_pipe_.Read(c);
    if (!cmd.ok()) {
      logger_.Log(toolbelt::LogLevel::kError, "Command pipe read failed: %s",
                  cmd.status().ToString().c_str());
      break;
    }
    switch ((*cmd)->code) {
    case Command::Code::kQuit:
      launcher_done_trigger_.Trigger();
      return;

    case Command::Code::kSetGlobalVariable: {
      const Variable &var = (*cmd)->var;
      if (absl::Status status =
              client_.SetGlobalVariable(var.name, var.value, var.exported, c);
          !status.ok()) {
        logger_.Log(toolbelt::LogLevel::kError,
                    "Failed to set global variable %s: %s", var.name.c_str(),
                    status.ToString().c_str());
        shutdown_trigger_.Trigger();
      }
      break;
    }

    case Command::Code::kUploadParameters:
      if (absl::Status status = client_.UploadParameters((*cmd)->parameters, c);
          !status.ok()) {
        logger_.Log(toolbelt::LogLevel::kError,
                    "Failed to upload parameters: %s",
                    status.ToString().c_str());
        shutdown_trigger_.Trigger();
      }
      break;

    case Command::Code::kLaunch: {
      size_t index = (*cmd)->entry_index;
      Entry &entry = entries_[index];
      if (shutting_down_ || entry.state == Entry::State::kDone ||
          entry.state == Entry::State::kRunning ||
          entry.state == Entry::State::kLaunching) {
        break;
      }
      launch_in_flight_ = true;
      absl::Status status = LaunchEntry(index, c);
      launch_in_flight_ = false;
      launch_done_trigger_.Trigger();
      if (!status.ok()) {
        logger_.Log(toolbelt::LogLevel::kError, "Failed to launch %s: %s",
                    entry.name.c_str(), status.ToString().c_str());
        if (entry.oneshot) {
          entry.state = Entry::State::kDone;
        } else {
          ScheduleRestart(index);
        }
        start_trigger_.Trigger();
      }
      break;
    }

    case Command::Code::kStop: {
      Entry &entry = entries_[(*cmd)->entry_index];
      if (entry.process_id.empty()) {
        // Nothing is running so no stop event will come.
        entry.state = Entry::State::kDone;
        stop_trigger_.Trigger();
        break;
      }
      if (absl::Status status = client_.StopProcess(entry.process_id, c);
          !status.ok()) {
        logger_.Log(toolbelt::LogLevel::kWarning, "Failed to stop %s: %s",
                    entry.name.c_str(), status.ToString().c_str());
        entry.state = Entry::State::kDone;
        stop_trigger_.Trigger();
        break;
      }
      entry.state = Entry::State::kStopping;
      logger_.Log(toolbelt::LogLevel::kInfo, "Stopping %s", entry.name.c_str());
      break;
    }
    }
  }
  launcher_done_trigger_.Trigger();
}

void EarlyBoot::RestartCoroutine(co::Coroutine *c) {
  while (!shutting_down_) {
    auto now = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> next;
    for (size_t i = 0; i < entries_.size(); i++) {
      Entry &entry = entries_[i];
      if (!entry.restart_at.has_value()) {
        continue;
      }
      if (*entry.restart_at > now) {
        next = next.has_value() ? std::min(*next, *entry.restart_at)
                                : *entry.restart_at;
        continue;
      }
      entry.restart_at.reset();
      auto cmd = std::make_shared<Command>();
      cmd->code = Command::Code::kLaunch;
      cmd->entry_index = i;
      if (absl::Status status = SendCommand(std::move(cmd), c); !status.ok()) {
        logger_.Log(toolbelt::LogLevel::kError,
                    "Failed to queue restart of %s: %s", entry.name.c_str(),
                    status.ToString().c_str());
      }
    }
    // A timeout of 0 waits until triggered.
    uint64_t timeout_ns = 0;
    if (next.has_value()) {
      timeout_ns = std::max<uint64_t>(
          1, std::chrono::duration_cast<std::chrono::nanoseconds>(
                 *next - std::chrono::steady_clock::now())
                 .count());
    }
    c->Wait(restart_trigger_.GetPollFd().Fd(), POLLIN, timeout_ns);
    restart_trigger_.Clear();
  }
}

void EarlyBoot::StartupCoroutine(co::Coroutine *c) {
  // Connecting from a coroutine lets the StageZero listener, on the same
  // scheduler, accept the connection.
  logger_.Log(toolbelt::LogLevel::kInfo, "Connecting to StageZero at %s",
              stagezero_addr_.ToString().c_str());
  if (absl::Status status = client_.Init(stagezero_addr_, client_name_,
                                         kOutputEvents, "localhost", c);
      !status.ok()) {
    logger_.Log(toolbelt::LogLevel::kError,
                "Failed to connect to StageZero: %s",
                status.ToString().c_str());
    client_ready_trigger_.Trigger();
    shutdown_trigger_.Trigger();
    return;
  }
  client_ready_ = true;
  client_ready_trigger_.Trigger();

  // The launcher has nothing to do yet so this can use the command socket.
  if (!cgroups_.empty()) {
    if (absl::Status status = client_.SyncCgroups(cgroups_, c); !status.ok()) {
      logger_.Log(toolbelt::LogLevel::kError, "Failed to set up cgroups: %s",
                  status.ToString().c_str());
      shutdown_trigger_.Trigger();
      return;
    }
  }

  // The launcher handles commands in order, so these are done before any
  // process is launched.
  for (auto &var : global_variables_) {
    auto cmd = std::make_shared<Command>();
    cmd->code = Command::Code::kSetGlobalVariable;
    cmd->var = var;
    if (absl::Status status = SendCommand(std::move(cmd), c); !status.ok()) {
      logger_.Log(toolbelt::LogLevel::kError,
                  "Failed to queue global variable %s: %s", var.name.c_str(),
                  status.ToString().c_str());
      shutdown_trigger_.Trigger();
      return;
    }
  }
  if (!global_parameters_.empty()) {
    auto cmd = std::make_shared<Command>();
    cmd->code = Command::Code::kUploadParameters;
    cmd->parameters = global_parameters_;
    if (absl::Status status = SendCommand(std::move(cmd), c); !status.ok()) {
      logger_.Log(toolbelt::LogLevel::kError,
                  "Failed to queue parameter upload: %s",
                  status.ToString().c_str());
      shutdown_trigger_.Trigger();
      return;
    }
  }

  for (size_t i = 0; i < entries_.size() && !shutting_down_; i++) {
    Entry &entry = entries_[i];
    auto cmd = std::make_shared<Command>();
    cmd->code = Command::Code::kLaunch;
    cmd->entry_index = i;
    if (absl::Status status = SendCommand(std::move(cmd), c); !status.ok()) {
      logger_.Log(toolbelt::LogLevel::kError,
                  "Failed to queue launch of %s: %s", entry.name.c_str(),
                  status.ToString().c_str());
      shutdown_trigger_.Trigger();
      return;
    }
    while (!shutting_down_ && entry.state != Entry::State::kRunning &&
           entry.state != Entry::State::kDone) {
      c->Wait(start_trigger_.GetPollFd().Fd(), POLLIN);
      start_trigger_.Clear();
    }
  }
  if (!shutting_down_) {
    logger_.Log(toolbelt::LogLevel::kInfo, "All %zu processes started",
                entries_.size());
  }
}

std::optional<size_t> EarlyBoot::FindEntry(const std::string &process_id,
                                           co::Coroutine *c) {
  for (;;) {
    if (auto it = process_id_to_index_.find(process_id);
        it != process_id_to_index_.end()) {
      return it->second;
    }
    if (!launch_in_flight_) {
      // Daemons' events go to every client, so this might be someone else's.
      return std::nullopt;
    }
    c->Wait(launch_done_trigger_.GetPollFd().Fd(), POLLIN);
    launch_done_trigger_.Clear();
  }
}

void EarlyBoot::HandleStopEvent(const stagezero::control::StopEvent &stop,
                                co::Coroutine *c) {
  const std::string process_id(stop.process_id());
  std::optional<size_t> index = FindEntry(process_id, c);
  if (!index.has_value()) {
    return;
  }
  Entry &entry = entries_[*index];
  process_id_to_index_.erase(process_id);
  entry.process_id.clear();
  logger_.Log(toolbelt::LogLevel::kInfo, "Process %s %s %d", entry.name.c_str(),
              stop.reason() == stagezero::control::StopEvent::SIGNAL
                  ? "received signal"
                  : "exited with status",
              stop.sig_or_status());
  if (shutting_down_ || entry.oneshot ||
      entry.state == Entry::State::kStopping) {
    entry.state = Entry::State::kDone;
    stop_trigger_.Trigger();
  } else {
    ScheduleRestart(*index);
  }
  start_trigger_.Trigger();
}

void EarlyBoot::EventCoroutine(co::Coroutine *c) {
  if (!client_ready_) {
    c->Wait(client_ready_trigger_.GetPollFd().Fd(), POLLIN);
    client_ready_trigger_.Clear();
    if (!client_ready_) {
      event_coroutine_done_ = true;
      stop_trigger_.Trigger();
      return;
    }
  }

  // This keeps going during shutdown as the stop events are needed then.
  for (;;) {
    absl::StatusOr<std::shared_ptr<stagezero::control::Event>> event =
        client_.WaitForEvent(c);
    if (!event.ok()) {
      logger_.Log(toolbelt::LogLevel::kError, "Failed to read event: %s",
                  event.status().ToString().c_str());
      break;
    }
    switch ((*event)->event_case()) {
    case stagezero::control::Event::kStart: {
      std::optional<size_t> index =
          FindEntry(std::string((*event)->start().process_id()), c);
      if (!index.has_value()) {
        break;
      }
      Entry &entry = entries_[*index];
      // If a stop has already been sent, keep waiting for its stop event.
      if (entry.state != Entry::State::kStopping) {
        entry.state = Entry::State::kRunning;
        entry.restart_delay = kInitialRestartDelay;
      }
      logger_.Log(toolbelt::LogLevel::kInfo, "Process %s started",
                  entry.name.c_str());
      start_trigger_.Trigger();
      break;
    }
    case stagezero::control::Event::kStop:
      HandleStopEvent((*event)->stop(), c);
      break;
    case stagezero::control::Event::kOutput: {
      const std::string_view data = (*event)->output().data();
      size_t written = 0;
      while (written < data.size()) {
        ssize_t n = ::write(STDOUT_FILENO, data.data() + written,
                            data.size() - written);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          logger_.Log(toolbelt::LogLevel::kWarning,
                      "Failed to write process output: %s", strerror(errno));
          break;
        }
        written += n;
      }
      break;
    }
    case stagezero::control::Event::kDisconnect:
      logger_.Log(toolbelt::LogLevel::kError, "Disconnected from StageZero");
      event_coroutine_done_ = true;
      shutdown_trigger_.Trigger();
      stop_trigger_.Trigger();
      return;
    default:
      break;
    }
  }
  event_coroutine_done_ = true;
  shutdown_trigger_.Trigger();
  stop_trigger_.Trigger();
}

void EarlyBoot::ShutdownCoroutine(co::Coroutine *c) {
  c->Wait(shutdown_trigger_.GetPollFd().Fd(), POLLIN);
  shutdown_trigger_.Clear();
  shutting_down_ = true;
  logger_.Log(toolbelt::LogLevel::kInfo, "Shutting down");
  start_trigger_.Trigger();
  restart_trigger_.Trigger();

  // The stops go after any launch already queued, so a process that is
  // being launched is stopped once it has been.
  for (size_t i = 0; i < entries_.size(); i++) {
    Entry &entry = entries_[i];
    entry.restart_at.reset();
    if (entry.state != Entry::State::kRunning &&
        entry.state != Entry::State::kLaunching) {
      continue;
    }
    auto cmd = std::make_shared<Command>();
    cmd->code = Command::Code::kStop;
    cmd->entry_index = i;
    if (absl::Status status = SendCommand(std::move(cmd), c); !status.ok()) {
      logger_.Log(toolbelt::LogLevel::kWarning,
                  "Failed to queue stop of %s: %s", entry.name.c_str(),
                  status.ToString().c_str());
    }
  }
  auto quit = std::make_shared<Command>();
  quit->code = Command::Code::kQuit;
  if (absl::Status status = SendCommand(std::move(quit), c); status.ok()) {
    c->Wait(launcher_done_trigger_.GetPollFd().Fd(), POLLIN);
    launcher_done_trigger_.Clear();
  } else {
    logger_.Log(toolbelt::LogLevel::kWarning, "Failed to stop launcher: %s",
                status.ToString().c_str());
  }

  for (;;) {
    size_t stopping =
        std::count_if(entries_.begin(), entries_.end(), [](const Entry &entry) {
          return entry.state == Entry::State::kStopping;
        });
    if (stopping == 0) {
      break;
    }
    if (event_coroutine_done_) {
      logger_.Log(toolbelt::LogLevel::kWarning,
                  "Lost StageZero events with %zu processes still stopping",
                  stopping);
      break;
    }
    logger_.Log(toolbelt::LogLevel::kInfo, "Waiting for %zu processes to stop",
                stopping);
    c->Wait(stop_trigger_.GetPollFd().Fd(), POLLIN);
    stop_trigger_.Clear();
  }

  logger_.Log(toolbelt::LogLevel::kInfo, "All processes stopped");
  if (on_shutdown_complete_) {
    on_shutdown_complete_();
  }
}

absl::Status EarlyBoot::Start() {
  for (toolbelt::TriggerFd *trigger :
       {&client_ready_trigger_, &start_trigger_, &shutdown_trigger_,
        &restart_trigger_, &launcher_done_trigger_, &launch_done_trigger_,
        &stop_trigger_}) {
    if (absl::Status status = trigger->Open(); !status.ok()) {
      return status;
    }
  }
  absl::StatusOr<toolbelt::SharedPtrPipe<Command>> pipe =
      toolbelt::SharedPtrPipe<Command>::Create();
  if (!pipe.ok()) {
    return pipe.status();
  }
  command_pipe_ = std::move(*pipe);

  if (absl::Status status = LoadConfig(); !status.ok()) {
    return status;
  }

  coroutines_.push_back(std::make_unique<co::Coroutine>(
      scheduler_, [this](co::Coroutine *c) { StartupCoroutine(c); },
      "early_boot startup"));
  coroutines_.push_back(std::make_unique<co::Coroutine>(
      scheduler_, [this](co::Coroutine *c) { LauncherCoroutine(c); },
      "early_boot launcher"));
  coroutines_.push_back(std::make_unique<co::Coroutine>(
      scheduler_, [this](co::Coroutine *c) { EventCoroutine(c); },
      "early_boot events"));
  coroutines_.push_back(std::make_unique<co::Coroutine>(
      scheduler_, [this](co::Coroutine *c) { RestartCoroutine(c); },
      "early_boot restarts"));
  coroutines_.push_back(std::make_unique<co::Coroutine>(
      scheduler_, [this](co::Coroutine *c) { ShutdownCoroutine(c); },
      "early_boot shutdown"));
  return absl::OkStatus();
}

} // namespace adastra::early_boot
