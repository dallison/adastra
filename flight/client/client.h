// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "common/alarm.h"
#include "common/event.h"
#include "common/states.h"
#include "common/stream.h"
#include "common/log.h"
#include "common/subsystem_status.h"
#include "common/tcp_client.h"
#include "common/vars.h"
#include "co/coroutine.h"
#include "proto/capcom.pb.h"
#include "proto/config.pb.h"
#include "proto/flight.pb.h"
#include "toolbelt/sockets.h"
#include <variant>

namespace adastra::flight::client {

enum class ClientMode {
  kBlocking,
  kNonBlocking,
};

enum class RunMode {
  kNonInteractive,
  kInteractive,
};

class Client : public TCPClient<flight::proto::Request, flight::proto::Response,
                                adastra::proto::Event> {
public:
  Client(ClientMode mode = ClientMode::kBlocking, co::Coroutine *co = nullptr)
      : TCPClient<flight::proto::Request, flight::proto::Response,
                  adastra::proto::Event>(co),
        mode_(mode) {}
  ~Client() = default;

  absl::Status Init(toolbelt::SocketAddress addr, const std::string &name,
  int event_mask = kAllEvents,
                    co::Coroutine *c = nullptr);

  // Wait for an incoming event.
  absl::StatusOr<std::shared_ptr<Event>>
  WaitForEvent(co::Coroutine *c = nullptr) {
    return ReadEvent(c);
  }
  absl::StatusOr<std::shared_ptr<Event>> ReadEvent(co::Coroutine *c = nullptr);

  absl::Status LoadGraph(const std::string &filename,
                         co::Coroutine *c = nullptr);

  absl::Status StartSubsystem(const std::string &name,
                              RunMode mode = RunMode::kNonInteractive,
                              Terminal* terminal = nullptr,
                              co::Coroutine *c = nullptr);
  absl::Status StopSubsystem(const std::string &name,
                             co::Coroutine *c = nullptr);

  absl::Status Abort(const std::string &reason, bool emergency = false, co::Coroutine *c = nullptr);
  absl::StatusOr<std::vector<SubsystemStatus>>
  GetSubsystems(co::Coroutine *c = nullptr);

  absl::StatusOr<std::vector<Alarm>> GetAlarms(co::Coroutine *c = nullptr);

  absl::Status SendInput(const std::string &subsystem, int fd,
                         const std::string &data, co::Coroutine *c = nullptr);

  absl::Status AddGlobalVariable(const Variable &var,
                                 co::Coroutine *c = nullptr);

  absl::Status CloseFd(const std::string &subsystem, int fd,
                       co::Coroutine *c = nullptr);

  absl::Status WaitForSubsystemState(const std::string &subsystem,
                                     AdminState admin_state,
                                     OperState oper_state,
                                     co::Coroutine *c = nullptr);
private:
  ClientMode mode_;
};

} // namespace adastra::flight::client
