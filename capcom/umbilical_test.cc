// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "capcom/umbilical.h"
#include "co/coroutine.h"
#include "common/event.h"
#include "stagezero/client/client.h"
#include "toolbelt/logging.h"
#include "toolbelt/sockets.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>

namespace adastra::capcom {
namespace {

// The last user can let go while another coroutine is still inside Connect(),
// waiting for StageZero to answer.  Closing the connection under that
// coroutine would leave it waiting on a closed fd, so Connect() must come back
// and leave the umbilical closed.
TEST(UmbilicalTest, DisconnectWhileConnectingClosesAfterConnect) {
  co::CoroutineScheduler scheduler;
  toolbelt::Logger logger("umbilical_test");

  toolbelt::TCPSocket listener;
  ASSERT_TRUE(listener.SetReuseAddr().ok());
  ASSERT_TRUE(listener.Bind(toolbelt::InetAddress("127.0.0.1", 0), true).ok());
  auto compute = std::make_shared<Compute>(
      Compute{.name = "compute1", .addr = listener.BoundAddress()});
  Umbilical umbilical("subsystem", logger, compute,
                      std::make_shared<stagezero::Client>());

  bool request_received = false;
  bool disconnected = false;
  std::optional<absl::Status> connect_status;

  // A StageZero that reads the init request but only hangs up once the user
  // has let go.
  co::Coroutine stagezero(scheduler, [&](co::Coroutine *c) {
    absl::StatusOr<toolbelt::TCPSocket> accepted = listener.Accept(c);
    ASSERT_TRUE(accepted.ok()) << accepted.status();
    ASSERT_TRUE(accepted->ReceiveVariableLengthMessage(c).ok());
    request_received = true;
    while (!disconnected) {
      c->Millisleep(1);
    }
  });

  co::Coroutine connector(scheduler, [&](co::Coroutine *c) {
    ASSERT_TRUE(umbilical.Precondition());
    connect_status = umbilical.Connect(kAllEvents, c);
  });

  co::Coroutine user(scheduler, [&](co::Coroutine *c) {
    while (!request_received) {
      c->Millisleep(1);
    }
    umbilical.Disconnect();
    disconnected = true;
  });

  // Stops the scheduler if the connecting coroutine never comes back.
  co::Coroutine watchdog(scheduler, [&](co::Coroutine *c) {
    for (int i = 0; i < 5000 && !connect_status.has_value(); i++) {
      c->Millisleep(1);
    }
    if (!connect_status.has_value()) {
      scheduler.Stop();
    }
  });

  scheduler.Run();
  ASSERT_TRUE(connect_status.has_value()) << "Connect() never returned";
  EXPECT_TRUE(connect_status->ok()) << *connect_status;
  EXPECT_FALSE(umbilical.IsConnected());
}

} // namespace
} // namespace adastra::capcom
