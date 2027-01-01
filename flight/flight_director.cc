// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "flight/flight_director.h"
#include "common/startup_profile.h"
#include "flight/yaml_parser.h"
#include "toolbelt/hexdump.h"
#include <cassert>
#include <fcntl.h>
#include <fstream>
#include "proto/text_format.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"

#include <iostream>

namespace adastra::flight {

FlightDirector::FlightDirector(co::CoroutineScheduler &scheduler,
                               toolbelt::SocketAddress addr,
                               toolbelt::SocketAddress capcom_addr,
                               const std::string &root_dir,
                               const std::string &log_level, bool log_to_output,
                               int notify_fd)
    : co_scheduler_(scheduler), addr_(std::move(addr)),
      capcom_addr_(capcom_addr), root_dir_(root_dir),
      log_to_output_(log_to_output), notify_fd_(notify_fd),
      capcom_client_(adastra::capcom::client::ClientMode::kNonBlocking),
      logger_("flight", log_to_output) {
  logger_.SetLogLevel(log_level);
}

FlightDirector::~FlightDirector() {
  // Clear this before other data members get destroyed.
  client_handlers_.clear();
}

void FlightDirector::Stop() { co_scheduler_.Stop(); }

void FlightDirector::CloseHandler(std::shared_ptr<ClientHandler> handler) {
  for (auto it = client_handlers_.begin(); it != client_handlers_.end(); it++) {
    if (*it == handler) {
      client_handlers_.erase(it);
      break;
    }
  }
}

absl::Status
FlightDirector::HandleIncomingConnection(StreamSocket &listen_socket,
                                         co::Coroutine *c) {
  absl::StatusOr<StreamSocket> s = listen_socket.Accept(c);
  if (!s.ok()) {
    return s.status();
  }

  std::shared_ptr<ClientHandler> handler =
      std::make_shared<ClientHandler>(*this, std::move(*s));
  client_handlers_.push_back(handler);

  coroutines_.insert(std::make_unique<co::Coroutine>(
      co_scheduler_,
      [this, handler](co::Coroutine *c) {
        handler->Run(c);
        logger_.Log(toolbelt::LogLevel::kDebug, "client %s closed",
                    handler->GetClientName().c_str());
        CloseHandler(handler);
      },
      "Client handler"));

  return absl::OkStatus();
}

// This coroutine listens for incoming client connections on the given
// socket and spawns a handler coroutine to handle the communication with
// the client.
void FlightDirector::ListenerCoroutine(StreamSocket &listen_socket,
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

absl::Status FlightDirector::Run() {
  if (absl::Status status = Start(); !status.ok()) {
    return status;
  }
  co_scheduler_.SetCompletionCallback(
      [this](co::Coroutine *c) { CoroutineFinished(c); });

  co_scheduler_.Run();

  Shutdown();
  return startup_status_;
}

void FlightDirector::Shutdown() {
  listen_socket_.Unlink();
  // Notify that we are stopped.
  if (notify_fd_.Valid()) {
    int64_t val = kStopped;
    (void)::write(notify_fd_.Fd(), &val, 8);
  }
}

absl::Status FlightDirector::ConnectToCapcom(co::Coroutine *c) {
  return capcom_client_.Init(capcom_addr_, "FlightDirector", kAllEvents, c);
}

absl::Status FlightDirector::Start() {
  absl::StatusOr<StreamSocket> listen_socket = StreamSocket::Listen(addr_);
  if (!listen_socket.ok()) {
    return listen_socket.status();
  }
  listen_socket_ = std::move(*listen_socket);
  StartupMark("flight_bind");

  if (absl::Status status =
          LoadAllSubsystemGraphs(std::filesystem::path(root_dir_));
      !status.ok()) {
    return status;
  }
  StartupMark("load_graphs");

  if (absl::Status status = CheckForSubsystemLoops(); !status.ok()) {
    return status;
  }
  StartupMark("check_loops");

  // Capcom may be running on this scheduler, so connect to it from a
  // coroutine and only start serving clients once connected.
  coroutines_.insert(
      std::make_unique<co::Coroutine>(co_scheduler_, [this](co::Coroutine *c) {
        if (absl::Status status = ConnectToCapcom(c); !status.ok()) {
          logger_.Log(toolbelt::LogLevel::kError,
                      "Failed to connect to Capcom at %s: %s",
                      capcom_addr_.ToString().c_str(),
                      status.ToString().c_str());
          startup_status_ = status;
          co_scheduler_.Stop();
          return;
        }
        StartupMark("capcom_connect");

        // Notify first so profile log I/O is not charged to readiness.
        StartupMark("ready");
        if (notify_fd_.Valid()) {
          int64_t val = kReady;
          (void)::write(notify_fd_.Fd(), &val, 8);
        }
        StartupFlushMarks();
        if (notify_fd_.Valid() && StartupProfileEnabled()) {
          int64_t val = kReady;
          (void)::write(notify_fd_.Fd(), &val, 8);
        }

        // Start the listener coroutine.
        AddCoroutine(std::make_unique<co::Coroutine>(
            co_scheduler_,
            [this](co::Coroutine *c2) { ListenerCoroutine(listen_socket_, c2); },
            "Listener Socket"));

        // The Event Monitor coroutine takes incoming events from Capcom and
        // forwards them to all clients.
        AddCoroutine(std::make_unique<co::Coroutine>(
            co_scheduler_,
            [this](co::Coroutine *c2) { EventMonitorCoroutine(c2); },
            "Event Monitor"));

        // Add all subsystems and computes to capcom.
        for (auto & [ name, compute ] : computes_) {
          if (absl::Status status = RegisterCompute(compute, c); !status.ok()) {
            std::cerr << "Failed to register compute " << name << ": "
                      << status.ToString() << std::endl;
          }
        }
        for (auto &var : global_variables_) {
          if (absl::Status status = RegisterGlobalVariable(var, c);
              !status.ok()) {
            std::cerr << "Failed to register global variable " << var.name
                      << ": " << status.ToString() << std::endl;
          }
        }

        // We flatten the subsystem graph so that all dependencies are
        // registered before the subsystems that depend on them.
        std::vector<Subsystem *> flattened_graph;
        absl::flat_hash_set<Subsystem *> visited;
        for (auto & [ name, subsystem ] : interfaces_) {
          FlattenSubsystemGraph(visited, subsystem, flattened_graph);
        }

        for (auto subsystem : flattened_graph) {
          if (absl::Status status = RegisterSubsystem(subsystem, c);
              !status.ok()) {
            std::cerr << "Failed to register interface " << subsystem->name
                      << ": " << status.ToString() << std::endl;
          }
        }
        for (auto & [ name, subsystem ] : autostarts_) {
          if (absl::Status status = AutostartSubsystem(subsystem, c);
              !status.ok()) {
            std::cerr << "Failed to autostart subsystem " << name << ": "
                      << status.ToString() << std::endl;
          }
        }
      },
      "Startup"));
  return absl::OkStatus();
}

absl::Status
FlightDirector::LoadAllSubsystemGraphs(const std::filesystem::path &dir) {
  std::vector<std::unique_ptr<proto::SubsystemGraph>> graphs;
  if (absl::Status status = LoadAllSubsystemGraphsFromDir(dir, graphs);
      !status.ok()) {
    return status;
  }

  for (auto &graph : graphs) {
    if (absl::Status status = LoadSubsystemGraph(std::move(graph));
        !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

absl::Status FlightDirector::LoadAllSubsystemGraphsFromDir(
    const std::filesystem::path &dir,
    std::vector<std::unique_ptr<proto::SubsystemGraph>> &graphs) {
  for (auto &file : std::filesystem::directory_iterator(dir)) {
    if (std::filesystem::is_directory(file)) {
      if (absl::Status status = LoadAllSubsystemGraphsFromDir(file, graphs);
          !status.ok()) {
        return status;
      }
    } else {
      absl::StatusOr<std::unique_ptr<proto::SubsystemGraph>> graph =
          PreloadSubsystemGraph(file);
      if (!graph.ok()) {
        return graph.status();
      }
      graphs.push_back(std::move(*graph));
    }
  }

  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<proto::SubsystemGraph>>
FlightDirector::PreloadSubsystemGraph(const std::filesystem::path &file) {
  auto graph = std::make_unique<flight::proto::SubsystemGraph>();
  std::string ext = absl::AsciiStrToLower(file.extension().string());
  if (ext == ".yaml" || ext == ".yml") {
    std::ifstream ifs(file);
    if (!ifs.is_open()) {
      return absl::InternalError(
          absl::StrFormat("Failed to open file %s: %s", file, strerror(errno)));
    }
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    if (absl::Status status = ParseYamlToProto(content, graph.get());
        !status.ok()) {
      return absl::InternalError(absl::StrFormat(
          "Failed to parse YAML subsystem graph from %s: %s", file,
          status.message()));
    }
  } else {
    std::ifstream ifs(file);
    if (!ifs.is_open()) {
      return absl::InternalError(
          absl::StrFormat("Failed to open file %s: %s", file, strerror(errno)));
    }
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    if (absl::Status status = adastra::ParseTextFormat(content, graph.get());
        !status.ok()) {
      return absl::InternalError(absl::StrFormat(
          "Failed to parse subsystem graph from %s: %s", file,
          status.message()));
    }
  }

  for (const auto &subsystem : graph->subsystem()) {
    const std::string name(subsystem.name());
    if (subsystems_.find(name) != subsystems_.end()) {
      return absl::InternalError(
          absl::StrFormat("Duplicate subsystem %s", subsystem.name()));
    }
    auto s = std::make_unique<Subsystem>();
    s->name = name;
    subsystems_.emplace(name, std::move(s));
  }
  return graph;
}

static void ParseProcessOptions(Process *process,
                                const proto::ProcessOptions &options) {
  for (const auto &var : options.vars()) {
    process->vars.push_back({.name = std::string(var.name()),
                             .value = std::string(var.value()),
                             .exported = var.exported()});
  }
  for (const auto &arg : options.args()) {
    process->args.emplace_back(arg);
  }
  process->startup_timeout_secs = options.has_startup_timeout_secs()
                                      ? options.startup_timeout_secs()
                                      : kDefaultStartupTimeout;
  process->sigint_shutdown_timeout_secs =
      options.has_sigint_shutdown_timeout_secs()
          ? options.sigint_shutdown_timeout_secs()
          : kDefaultSigIntTimeout;
  process->sigterm_shutdown_timeout_secs =
      options.has_sigterm_shutdown_timeout_secs()
          ? options.sigterm_shutdown_timeout_secs()
          : kDefaultSigTermTimeout;
  process->startup_timeout_secs = options.has_startup_timeout_secs()
                                      ? options.startup_timeout_secs()
                                      : kDefaultStartupTimeout;
  process->notify = options.has_notify() ? options.notify() : true;
  process->user = std::string(options.user());
  process->group = std::string(options.group());
  process->cgroup = std::string(options.cgroup());
  process->daemon = options.daemon();
}

static void ParseModuleOptions(Process *process,
                               const proto::ModuleOptions &options) {
  for (const auto &var : options.vars()) {
    process->vars.push_back({.name = std::string(var.name()),
                             .value = std::string(var.value()),
                             .exported = var.exported()});
  }
  for (const auto &arg : options.args()) {
    process->args.emplace_back(arg);
  }
  process->startup_timeout_secs = options.has_startup_timeout_secs()
                                      ? options.startup_timeout_secs()
                                      : kDefaultStartupTimeout;
  process->sigint_shutdown_timeout_secs =
      options.has_sigint_shutdown_timeout_secs()
          ? options.sigint_shutdown_timeout_secs()
          : kDefaultSigIntTimeout;
  process->sigterm_shutdown_timeout_secs =
      options.has_sigterm_shutdown_timeout_secs()
          ? options.sigterm_shutdown_timeout_secs()
          : kDefaultSigTermTimeout;
  process->startup_timeout_secs = options.has_startup_timeout_secs()
                                      ? options.startup_timeout_secs()
                                      : kDefaultStartupTimeout;
  process->user = std::string(options.user());
  process->group = std::string(options.group());
  process->cgroup = std::string(options.cgroup());
  process->daemon = options.daemon();
}

static bool CheckProcessUniqueness(const Subsystem &subsystem,
                                   const std::string &name) {
  for (auto &proc : subsystem.processes) {
    if (proc->name == name) {
      return false;
    }
  }
  return true;
}

static void ParseStream(const std::string &process_name,
                        const adastra::flight::proto::Stream &stream, int fd,
                        std::vector<Stream> *vec) {
  Stream s;

  switch (stream.where()) {
  case flight::proto::Stream::STAGEZERO:
    s.disposition = Stream::Disposition::kStageZero;
    break;
  case flight::proto::Stream::LOGGER:
    s.disposition = Stream::Disposition::kLog;
    break;
  case flight::proto::Stream::FILE: {
    std::string filename(stream.filename());
    s.disposition = Stream::Disposition::kFile;
    s.data = filename;
    break;
  }
  case flight::proto::Stream::CLOSE:
    s.disposition = Stream::Disposition::kClose;
    break;
  case flight::proto::Stream::SYSLOG:
    s.disposition = Stream::Disposition::kSyslog;
    break;
  default:
    return;
  }
  // If the stdin is missing, omit it from the output vector.  There's
  // no meaning to redirecting stdin from the logger or syslog, but
  // omitting it will select the default value, which is kLog.
  if (fd == STDIN_FILENO && (s.disposition == Stream::Disposition::kLog ||
                             s.disposition == Stream::Disposition::kSyslog)) {
    return;
  }
  if (fd == STDIN_FILENO) {
    s.direction = Stream::Direction::kInput;
  } else {
    s.direction = Stream::Direction::kOutput;
  }
  s.tty = stream.tty();
  s.stream_fd = fd;
  vec->push_back(s);
}

absl::Status FlightDirector::LoadSubsystemGraph(
    std::unique_ptr<proto::SubsystemGraph> graph) {
  // Load the computes.
  for (const auto &c : graph->compute()) {
    if (c.disabled()) {
      continue;
    }
    const std::string cname(c.name());
    const Compute *c2 = FindCompute(cname);
    if (c2 != nullptr) {
      return absl::InternalError(
          absl::StrFormat("Duplicate compute %s", c.name()));
    }
    std::vector<Cgroup> cgroups;
    for (const auto &cg : c.cgroups()) {
      Cgroup cgroup;
      cgroup.FromProto(cg);
      cgroups.push_back(std::move(cgroup));
    }
    if (!c.unix_socket().empty() && (!c.ip_addr().empty() || c.port() != 0)) {
      return absl::InternalError(absl::StrFormat(
          "Compute %s has both a unix_socket and an ip_addr or port",
          c.name()));
    }
    toolbelt::SocketAddress addr;
    if (!c.unix_socket().empty()) {
      addr = std::string(c.unix_socket());
    } else {
      addr = toolbelt::InetAddress(std::string(c.ip_addr()), c.port());
    }
    Compute compute = {cname, std::move(addr), std::move(cgroups)};
    AddCompute(cname, std::move(compute));
  }

  // Global variables.
  for (const auto &v : graph->var()) {
    if (v.disabled()) {
      continue;
    }
    Variable var = {.name = std::string(v.name()),
                    .value = std::string(v.value()),
                    .exported = v.exported()};

    AddGlobalVariable(std::move(var));
  }

  for (const auto &s : graph->subsystem()) {
    int num_interactive_procs = 0;
    Subsystem *subsystem = FindSubsystem(std::string(s.name()));
    assert(subsystem != nullptr);

    // Link all the dependency subsystems.
    for (const auto &name : s.dep()) {
      Subsystem *dep = FindSubsystem(std::string(name));
      if (dep == nullptr) {
        return absl::InternalError(absl::StrFormat(
            "No such subsystem %s (dep of %s)", name, s.name()));
      }
      // Check that dep is unique.
      for (auto &sd : subsystem->deps) {
        if (sd->name == name) {
          return absl::InternalError(absl::StrFormat(
              "Subsystem %s is already a dep of %s", name, s.name()));
        }
      }
      subsystem->deps.push_back(dep);
    }

    // If we have any modules, add a dependency to subspace, if it's not already
    // there.  And only if there's a subsystem called "subspace".
    if (!s.module().empty()) {
      Subsystem *subspace = FindSubsystem("subspace");
      if (subspace != nullptr) {
        if (std::find(subsystem->deps.begin(), subsystem->deps.end(),
                      subspace) == subsystem->deps.end()) {
          subsystem->deps.push_back(subspace);
        }
      }
    }

    for (const auto &arg : s.arg()) {
      subsystem->args.emplace_back(arg);
    }
    for (const auto &var : s.var()) {
      if (var.disabled()) {
        continue;
      }
      subsystem->vars.push_back({.name = std::string(var.name()),
                                 .value = std::string(var.value()),
                                 .exported = var.exported()});
    }

    subsystem->max_restarts = capcom::client::kDefaultMaxRestarts;
    if (s.has_max_restarts()) {
      subsystem->max_restarts = s.max_restarts();
    }
    subsystem->critical = s.critical();

    // Load all the processes in the subsystem.
    // First static processes.
    for (const auto &proc : s.static_process()) {
      if (proc.disabled()) {
        continue;
      }
      if (!CheckProcessUniqueness(*subsystem, std::string(proc.name()))) {
        return absl::InternalError(
            absl::StrFormat("Process %s already exists in subsystem %s",
                            proc.name(), s.name()));
      }
      auto process = std::make_unique<StaticProcess>();
      process->name = std::string(proc.name());
      process->executable = std::string(proc.executable());
      process->compute = std::string(proc.compute());
      process->oneshot = proc.oneshot();

      auto &options = proc.options();
      ParseProcessOptions(process.get(), options);
      if (proc.interactive()) {
        if (proc.has_stdin() || proc.has_stdout() || proc.has_stderr()) {
          return absl::InternalError(
              absl::StrFormat("Process %s is marked interactive so you can't "
                              "set its standard streams too",
                              proc.name()));
        }
        num_interactive_procs++;
        process->interactive = true;
      } else {
        ParseStream(process->name, proc.stdin(), STDIN_FILENO,
                    &process->streams);
        ParseStream(process->name, proc.stdout(), STDOUT_FILENO,
                    &process->streams);
        ParseStream(process->name, proc.stderr(), STDERR_FILENO,
                    &process->streams);
      }
      subsystem->processes.push_back(std::move(process));
    }

    // Now zygotes.
    for (const auto &z : s.zygote()) {
      if (z.disabled()) {
        continue;
      }
      if (!CheckProcessUniqueness(*subsystem, std::string(z.name()))) {
        return absl::InternalError(absl::StrFormat(
            "Zygote %s already exists in subsystem %s", z.name(), s.name()));
      }
      if (z.interactive()) {
        return absl::InternalError(
            absl::StrFormat("Zygote %s cannot be interactive", z.name()));
      }
      auto zygote = std::make_unique<Zygote>();
      zygote->name = std::string(z.name());
      zygote->executable = std::string(z.executable());
      zygote->compute = std::string(z.compute());

      auto &options = z.options();
      ParseProcessOptions(zygote.get(), options);
      zygote->virtual_process_user = std::string(options.virtual_process_user());
      zygote->virtual_process_group =
          std::string(options.virtual_process_group());
      ParseStream(zygote->name, z.stdin(), STDIN_FILENO, &zygote->streams);
      ParseStream(zygote->name, z.stdout(), STDOUT_FILENO, &zygote->streams);
      ParseStream(zygote->name, z.stderr(), STDERR_FILENO, &zygote->streams);
      subsystem->processes.push_back(std::move(zygote));
    }

    // And modules.
    for (const auto &mod : s.module()) {
      if (mod.disabled()) {
        continue;
      }
      if (!CheckProcessUniqueness(*subsystem, std::string(mod.name()))) {
        return absl::InternalError(absl::StrFormat(
            "Module %s already exists in subsystem %s", mod.name(), s.name()));
      }
      Subsystem *zygote = FindSubsystem(std::string(mod.zygote()));
      if (zygote == nullptr) {
        return absl::InternalError(
            absl::StrFormat("Module %s refers to nonexistent zygote %s",
                            mod.name(), mod.zygote()));
      }
      auto module = std::make_unique<Module>();
      module->name = std::string(mod.name());
      module->zygote = std::string(mod.zygote());
      module->dso = std::string(mod.dso());
      module->compute = std::string(mod.compute());
      module->main_func = mod.main_func().empty()
                              ? "ModuleMain"
                              : std::string(mod.main_func());

      ParseStream(module->name, mod.stdin(), STDIN_FILENO, &module->streams);
      ParseStream(module->name, mod.stdout(), STDOUT_FILENO, &module->streams);
      ParseStream(module->name, mod.stderr(), STDERR_FILENO, &module->streams);

      // Automatically add a dep to the zygote unless it's already there.
      bool present = false;
      for (auto *dep : subsystem->deps) {
        if (dep->name == module->zygote) {
          present = true;
          break;
        }
      }
      if (!present) {
        subsystem->deps.push_back(zygote);
      }
      auto &options = mod.options();
      ParseModuleOptions(module.get(), options);
      subsystem->processes.push_back(std::move(module));
    }
    if (num_interactive_procs > 1) {
      return absl::InternalError(absl::StrFormat(
          "Too may interactive processes in subsystem %s; %d specified",
          subsystem->name, num_interactive_procs));
    }
  }

  // Interfaces.
  for (const auto &iface : graph->interface()) {
    const std::string iface_name(iface);
    Subsystem *subsystem = FindSubsystem(iface_name);
    if (subsystem == nullptr) {
      return absl::InternalError(
          absl::StrFormat("No such subsystem %s used as interface", iface));
    }
    if (interfaces_.find(iface_name) != interfaces_.end()) {
      return absl::InternalError(
          absl::StrFormat("Subsystem %s is already an interface", iface));
    }
    interfaces_.emplace(iface_name, subsystem);
  }

  // Autostarts;
  for (const auto &name : graph->autostart()) {
    const std::string auto_name(name);
    Subsystem *subsystem = FindSubsystem(auto_name);
    if (subsystem == nullptr) {
      return absl::InternalError(
          absl::StrFormat("No such subsystem %s specified as autostart", name));
    }
    if (autostarts_.find(auto_name) != autostarts_.end()) {
      return absl::InternalError(
          absl::StrFormat("Subsystem %s is already autostarted", name));
    }
    autostarts_.emplace(auto_name, subsystem);
  }

  return absl::OkStatus();
}

absl::Status FlightDirector::CheckForSubsystemLoopsRecurse(
    absl::flat_hash_set<Subsystem *> &visited, Subsystem *root,
    Subsystem *subsystem, std::string path) {
  if (subsystem == nullptr) {
    // First time in, check deps of root.
    for (auto *dep : root->deps) {
      if (absl::Status status =
              CheckForSubsystemLoopsRecurse(visited, root, dep, path);
          !status.ok()) {
        return status;
      }
    }
    return absl::OkStatus();
  }
  // Recursive call, check that we haven't reached the root and if not
  // check deps.
  if (visited.contains(subsystem)) {
    return absl::OkStatus();
  }
  visited.insert(subsystem);
  if (path.empty()) {
    path = subsystem->name;
  } else {
    absl::StrAppend(&path, "->", subsystem->name);
  }
  if (subsystem == root) {
    return absl::InternalError(
        absl::StrFormat("Dependency loop in subsystem graph: %s", path));
  }
  for (auto *dep : subsystem->deps) {
    if (absl::Status status =
            CheckForSubsystemLoopsRecurse(visited, root, dep, path);
        !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

absl::Status FlightDirector::CheckForSubsystemLoops() {
  for (auto & [ name, subsystem ] : subsystems_) {
    absl::flat_hash_set<Subsystem *> visited;
    if (absl::Status status = CheckForSubsystemLoopsRecurse(
            visited, subsystem.get(), nullptr, name);
        !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

void FlightDirector::FlattenSubsystemGraph(
    absl::flat_hash_set<Subsystem *> &visited, Subsystem *subsystem,
    std::vector<Subsystem *> &vec) {
  if (visited.contains(subsystem)) {
    return;
  }
  visited.insert(subsystem);
  for (auto &dep : subsystem->deps) {
    FlattenSubsystemGraph(visited, dep, vec);
  }
  vec.push_back(subsystem);
}

absl::Status FlightDirector::RegisterCompute(const Compute &compute,
                                             co::Coroutine *c) {
  return capcom_client_.AddCompute(
      compute.name, compute.addr,
      adastra::capcom::client::ComputeConnectionPolicy::kDynamic,
      compute.cgroups, c);
}

absl::Status FlightDirector::RegisterGlobalVariable(const Variable &var,
                                                    co::Coroutine *c) {
  return capcom_client_.AddGlobalVariable(var, c);
}

absl::Status FlightDirector::RegisterSubsystem(Subsystem *subsystem,
                                               co::Coroutine *c) {
  if (subsystem->disabled) {
    return absl::OkStatus();
  }
  capcom::client::SubsystemOptions options;
  for (auto &proc : subsystem->processes) {
    switch (proc->Type()) {
    case ProcessType::kStatic: {
      StaticProcess *src = static_cast<StaticProcess *>(proc.get());
      options.static_processes.push_back({
          .name = src->name,
          .description = src->description,
          .executable = src->executable,
          .compute = src->compute,
          .vars = src->vars,
          .args = src->args,
          .startup_timeout_secs = src->startup_timeout_secs,
          .sigint_shutdown_timeout_secs = src->sigint_shutdown_timeout_secs,
          .sigterm_shutdown_timeout_secs = src->sigterm_shutdown_timeout_secs,
          .notify = src->notify,
          .streams = src->streams,
          .user = src->user,
          .group = src->group,
          .interactive = src->interactive,
          .oneshot = src->oneshot,
          .cgroup = src->cgroup,
          .daemon = src->daemon,
      });
      break;
    }
    case ProcessType::kZygote: {
      Zygote *src = static_cast<Zygote *>(proc.get());
      options.zygotes.push_back({
          .name = src->name,
          .description = src->description,
          .executable = src->executable,
          .compute = src->compute,
          .vars = src->vars,
          .args = src->args,
          .startup_timeout_secs = src->startup_timeout_secs,
          .sigint_shutdown_timeout_secs = src->sigint_shutdown_timeout_secs,
          .sigterm_shutdown_timeout_secs = src->sigterm_shutdown_timeout_secs,
          .streams = src->streams,
          .user = src->user,
          .group = src->group,
          .cgroup = src->cgroup,
          .daemon = src->daemon,
          .virtual_process_user = src->virtual_process_user,
          .virtual_process_group = src->virtual_process_group,
      });
      break;
    }
    case ProcessType::kModule: {
      Module *src = static_cast<Module *>(proc.get());
      options.virtual_processes.push_back({
          .name = src->name,
          .description = src->description,
          .zygote = src->zygote,
          .dso = src->dso,
          .main_func = src->main_func,
          .compute = src->compute,
          .vars = src->vars,
          .startup_timeout_secs = src->startup_timeout_secs,
          .sigint_shutdown_timeout_secs = src->sigint_shutdown_timeout_secs,
          .sigterm_shutdown_timeout_secs = src->sigterm_shutdown_timeout_secs,
          .streams = src->streams,
          .user = src->user,
          .group = src->group,
          .cgroup = src->cgroup,
          .daemon = src->daemon,
      });
      break;
    }
    }
  }

  // Add deps as children.
  for (auto &dep : subsystem->deps) {
    options.children.push_back(dep->name);
  }

  // Add subsytem vars and args.
  for (auto &arg : subsystem->args) {
    options.args.push_back(arg);
  }
  for (auto &var : subsystem->vars) {
    options.vars.push_back(var);
  }

  options.max_restarts = subsystem->max_restarts;
  options.critical = subsystem->critical;

  absl::Status status =
      capcom_client_.AddSubsystem(subsystem->name, std::move(options), c);
  if (!status.ok()) {
    return status;
  }

  return absl::OkStatus();
}

absl::Status FlightDirector::AutostartSubsystem(Subsystem *subsystem,
                                                co::Coroutine *c) {
  if (subsystem->disabled) {
    return absl::OkStatus();
  }
  return capcom_client_.StartSubsystem(
      subsystem->name, adastra::capcom::client::RunMode::kNoninteractive,
      nullptr, c);
}

void FlightDirector::EventMonitorCoroutine(co::Coroutine *c) {
  for (;;) {
    absl::StatusOr<std::shared_ptr<adastra::Event>> event =
        capcom_client_.WaitForEvent(c);
    if (!event.ok()) {
      logger_.Log(toolbelt::LogLevel::kDebug, "Failed to read capcom event: %s",
                  event.status().ToString().c_str());
      // TODO: what do we do here?
      for (auto &handler : client_handlers_) {
        handler->Stop();
      }

      return;
    }
    bool send_event_to_client = false;
    for (auto &handler : client_handlers_) {
      if (handler->WantsEvent(*event)) {
        send_event_to_client = true;
        break;
      }
    }
    if (send_event_to_client) {
      auto proto_event = std::make_shared<adastra::proto::Event>();
      (*event)->ToProto(proto_event.get());
      for (auto &handler : client_handlers_) {
        if (absl::Status status = handler->QueueEvent(proto_event);
            !status.ok()) {
          logger_.Log(toolbelt::LogLevel::kError, "Failed to queue event: %s",
                      status.ToString().c_str());
        }
      }
    }
    // We can ignore most events if the client doesn't want them
    // but we will want to report log events to the logger.  Capcom will
    // probably have written to a file, but we will want to see them
    // on the screen.
    if ((*event)->type == EventType::kLog && log_to_output_) {
      LogMessage log = std::get<3>((*event)->event);
      logger_.Log(log.level, log.timestamp, log.source, log.text);
    }

    if ((*event)->type == EventType::kAlarm) {
      // Check for a critical system alarm and if so, shut us down.
      Alarm alarm = std::get<1>((*event)->event);
      if (alarm.type == Alarm::Type::kSystem &&
          alarm.severity == Alarm::Severity::kCritical &&
          alarm.reason == Alarm::Reason::kEmergencyAbort) {
        // We need to shut down, but if we do that immediately, the alarm will
        // not be propagated to the clients that want it.  So we spawn a
        // coroutine that delays for a second to allow for the propatation.
        AddCoroutine(std::make_unique<co::Coroutine>(
            co_scheduler_, [this, alarm](co::Coroutine *c2) {
              c2->Sleep(1);
              logger_.Log(
                  toolbelt::LogLevel::kFatal,
                  "Flight Director is shutting down due to emergency abort: %s",
                  alarm.details.c_str());
            }));
      }
    }

    // Add the event to the cache for new clients to see.
    CacheEvent(std::move(*event));
  }
}

void FlightDirector::CacheEvent(std::shared_ptr<adastra::Event> event) {
  if (num_cached_events_ == kMaxEvents) {
    event_cache_.pop_front();
    --num_cached_events_;
  }
  event_cache_.push_back(std::move(event));
  ++num_cached_events_;
}

void FlightDirector::DumpEventCache(ClientHandler *handler) {
  for (auto &event : event_cache_) {
    (void)handler->SendEvent(event);
  }
}

Process *FlightDirector::FindInteractiveProcess(Subsystem *subsystem) const {
  for (auto &proc : subsystem->processes) {
    if (proc->interactive) {
      return proc.get();
    }
  }
  return nullptr;
}

} // namespace adastra::flight
