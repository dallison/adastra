// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "common/capability.h"
#include "common/cgroup.h"
#include "common/event.h"
#include "common/namespace.h"
#include "common/parameters.h"
#include "common/scheduler.h"
#include "common/stream.h"
#include "common/tcp_client.h"
#include "common/vars.h"
#include "co/coroutine.h"
#include "proto/config.pb.h"
#include "proto/control.pb.h"
#include "stagezero/telemetry/telemetry.h"
#include "toolbelt/sockets.h"

#include <variant>

namespace adastra::stagezero {

constexpr int32_t kDefaultStartupTimeout = 2;
constexpr int32_t kDefaultTelemetryShutdownTimeout = 2;
constexpr int32_t kDefaultSigIntShutdownTimeout = 2;
constexpr int32_t kDefaultSigTermShutdownTimeout = 4;

struct ProcessOptions {
  std::string description;
  std::vector<adastra::Variable> vars;
  std::vector<std::string> args;
  std::vector<adastra::Stream> streams;
  std::vector<parameters::Parameter> parameters;
  int32_t startup_timeout_secs = kDefaultStartupTimeout;
  int32_t telemetry_shutdown_timeout_secs = kDefaultTelemetryShutdownTimeout;
  int32_t sigint_shutdown_timeout_secs = kDefaultSigIntShutdownTimeout;
  int32_t sigterm_shutdown_timeout_secs = kDefaultSigTermShutdownTimeout;
  bool notify = false;
  bool telemetry = false;
  bool interactive = false;
  adastra::Terminal interactive_terminal;
  std::string user;
  std::string group;
  bool critical = false;
  std::string cgroup;
  bool detached = false;
  // See ProcessOptions.daemon in config.proto.
  bool daemon = false;
  std::optional<Namespace> ns;
  KernelSchedulerPolicy kernel_scheduler_policy;
  std::vector<int> cpus;
  CapabilitySet capabilities;
  // Zygotes only.  See virtual_process_user in config.proto.
  std::string virtual_process_user;
  std::string virtual_process_group;
};

class Client : public adastra::TCPClient<control::Request, control::Response,
                                         control::Event> {
public:
  Client(co::Coroutine *co = nullptr)
      : TCPClient<control::Request, control::Response, control::Event>(co) {}
  ~Client() = default;

  absl::Status Init(toolbelt::SocketAddress addr, const std::string &name,
                    int event_mask = adastra::kAllEvents,
                    const std::string &compute = "localhost",
                    co::Coroutine *co = nullptr);

  // Wait for an incoming event.
  absl::StatusOr<std::shared_ptr<control::Event>>
  WaitForEvent(co::Coroutine *c = nullptr) {
    return ReadEvent(c);
  }

  absl::StatusOr<std::shared_ptr<control::Event>>
  ReadEvent(co::Coroutine *c = nullptr) {
    absl::StatusOr<std::shared_ptr<control::Event>> event = ReadProtoEvent(c);
    if (!event.ok()) {
      if (event.status().code() == absl::StatusCode::kCancelled) {
        // On error or EOF, return a disconnect event.
        auto event = std::make_shared<control::Event>();
        event->mutable_disconnect()->set_compute(compute_);
        Close();
        return event;
      }
      return event.status();
    }
    return *event;
  }

  struct LaunchedProcess {
    std::string process_id; // Unique ID for the process.
    int pid = 0;
    // The launch named a daemon that was already running, so no start event
    // follows.  See LaunchResponse.already_running in control.proto.
    bool already_running = false;
  };

  absl::StatusOr<LaunchedProcess>
  LaunchStaticProcess(const std::string &name, const std::string &executable,
                      ProcessOptions opts = {}, co::Coroutine *co = nullptr) {
    return LaunchStaticProcessInternal(name, executable, std::move(opts), false,
                                       co);
  }

  absl::StatusOr<LaunchedProcess>
  LaunchZygote(const std::string &name, const std::string &executable,
               ProcessOptions opts = {}, co::Coroutine *co = nullptr) {
    // Zygotes always notify.
    opts.notify = true;

    // Zygotes use telemetry.
    opts.telemetry = true;
    return LaunchStaticProcessInternal(name, executable, std::move(opts), true,
                                       co);
  }

  // Launch a virtual process loaded from a shared library.
  absl::StatusOr<LaunchedProcess>
  LaunchVirtualProcess(const std::string &name, const std::string &zygote,
                       const std::string &dso, const std::string &main_func,
                       ProcessOptions opts = {}, co::Coroutine *co = nullptr);

  // Launch a virtual process that is linked with the zygote.
  absl::StatusOr<LaunchedProcess>
  LaunchVirtualProcess(const std::string &name, const std::string &zygote,
                       const std::string &main_func, ProcessOptions opts = {},
                       co::Coroutine *co = nullptr) {
    return LaunchVirtualProcess(name, zygote, "", main_func, opts, co);
  }

  absl::Status StopProcess(const std::string &process_id,
                           co::Coroutine *co = nullptr);

  absl::Status SendInput(const std::string &process_id, int fd,
                         const std::string &data, co::Coroutine *co = nullptr);

  absl::Status CloseProcessFileDescriptor(const std::string &process_id, int fd,
                                          co::Coroutine *co = nullptr);

  absl::Status SetGlobalVariable(std::string name, std::string value,
                                 bool exported, co::Coroutine *co = nullptr);
  absl::StatusOr<std::pair<std::string, bool>>
  GetGlobalVariable(std::string name, co::Coroutine *co = nullptr);

  absl::Status Abort(const std::string &reason, bool emergency,
                     co::Coroutine *co = nullptr);

  absl::Status RegisterCgroup(const Cgroup &cgroup,
                              co::Coroutine *co = nullptr);
  absl::Status RemoveCgroup(const std::string &cgroup,
                            co::Coroutine *co = nullptr);
  // Makes StageZero's cgroups match `cgroups`.  See SyncCgroupsRequest in
  // control.proto.
  absl::Status SyncCgroups(const std::vector<Cgroup> &cgroups,
                           co::Coroutine *co = nullptr);
  absl::Status FreezeCgroup(const std::string &cgroup,
                            co::Coroutine *co = nullptr);
  absl::Status ThawCgroup(const std::string &cgroup,
                          co::Coroutine *co = nullptr);
  absl::Status KillCgroup(const std::string &cgroup,
                          co::Coroutine *co = nullptr);
  absl::StatusOr<std::vector<Cgroup>> ListCgroups(co::Coroutine *co = nullptr);

  absl::Status SetParameter(const std::string &name, const parameters::Value &v,
                            co::Coroutine *c = nullptr);

  absl::Status DeleteParameters(const std::vector<std::string> &name,
                                co::Coroutine *c = nullptr);
  absl::Status
  UploadParameters(const std::vector<parameters::Parameter> &params,
                   co::Coroutine *c = nullptr);

  absl::Status SendTelemetryCommand(const std::string &process_id,
                                    const ::stagezero::TelemetryCommand &cmd,
                                    co::Coroutine *c = nullptr);
  absl::Status
  SendTelemetryCommand(const std::string &process_id,
                       const adastra::proto::telemetry::Command &cmd,
                       co::Coroutine *c = nullptr);

private:
  absl::StatusOr<LaunchedProcess> LaunchStaticProcessInternal(
      const std::string &name, const std::string &executable,
      ProcessOptions opts, bool zygote, co::Coroutine *co);

  void BuildProcessOptions(const std::string &name,
                           adastra::stagezero::config::ProcessOptions *options,
                           ProcessOptions opts) const;
  std::string compute_;
};
} // namespace adastra::stagezero
