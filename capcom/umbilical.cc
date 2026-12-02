// Portions of this file are contributed by General Motors.

#include "capcom/capcom.h"

namespace adastra::capcom {

bool Umbilical::Precondition() {
  dynamicRefs_++;
  if (IsConnected() || state_ == UmbilicalState::kConnecting) {
    // Already connected, or another coroutine is connecting it.
    return false;
  }
  // Closed, or marked connected but the client has lost its connection
  // (e.g. StageZero restarted).  The caller must connect it.
  state_ = UmbilicalState::kConnecting;
  return true;
}

absl::Status Umbilical::Connect(
    int event_mask, co::Coroutine *c,
    std::function<absl::Status(std::shared_ptr<stagezero::Client>)> setup) {
  if (state_ != UmbilicalState::kConnecting) {
    return absl::InternalError(
        absl::StrFormat("Umbilical %s has not been preconditioned", name_));
  }
  // Our owner may let go of us while we wait.
  std::shared_ptr<Umbilical> self = weak_from_this().lock();

  logger_.Log(toolbelt::LogLevel::kInfo, "Umbilical %s connecting to %s (%s)",
              name_.c_str(), compute_->name.c_str(),
              compute_->addr.ToString().c_str());
  auto client = std::make_shared<stagezero::Client>();
  client_ = client;
  absl::Status status =
      client->Init(compute_->addr, name_, event_mask, compute_->name, c);
  if (status.ok() && setup != nullptr && client_ == client) {
    status = setup(client);
  }
  if (client_ != client) {
    // Disconnect let go of the client while we were connecting it, so nobody
    // wants the connection any more and whether it worked doesn't matter.
    logger_.Log(toolbelt::LogLevel::kInfo,
                "Umbilical %s disconnected from %s while connecting",
                name_.c_str(), compute_->name.c_str());
    return absl::OkStatus();
  }
  if (!status.ok()) {
    client_ = std::make_shared<stagezero::Client>();
    return absl::InternalError(
        absl::StrFormat("Failed to connect umbilical %s to %s: %s", name_,
                        compute_->name, status.ToString()));
  }
  state_ = UmbilicalState::kConnected;
  logger_.Log(toolbelt::LogLevel::kInfo, "Umbilical %s connected to %s",
              name_.c_str(), compute_->name.c_str());
  return absl::OkStatus();
}

void Umbilical::Disconnect(bool dynamic_only) {
  dynamicRefs_--;
  if (dynamic_only && is_static_) {
    return;
  }
  if (dynamicRefs_ > 0) {
    return;
  }
  DropClient();
}

} // namespace adastra::capcom
