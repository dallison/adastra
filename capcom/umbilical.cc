// Portions of this file are contributed by General Motors.

#include "capcom/capcom.h"

namespace adastra::capcom {

bool Umbilical::Precondition() {
  dynamicRefs_++;
  close_after_init_ = false;
  if (IsConnected() || state_ == UmbilicalState::kConnecting) {
    // Already connected, or another coroutine is connecting it.
    return false;
  }
  // Closed, or marked connected but the client has lost its connection
  // (e.g. StageZero restarted).  The caller must connect it.
  state_ = UmbilicalState::kConnecting;
  return true;
}

absl::Status Umbilical::Connect(int event_mask, co::Coroutine *c) {
  if (state_ != UmbilicalState::kConnecting) {
    return absl::InternalError(
        absl::StrFormat("Umbilical %s has not been preconditioned", name_));
  }
  logger_.Log(toolbelt::LogLevel::kInfo, "Umbilical %s connecting to %s (%s)",
              name_.c_str(), compute_->name.c_str(), compute_->addr.ToString().c_str());
  client_->Reset();
  initializing_ = true;
  absl::Status status =
      client_->Init(compute_->addr, name_, event_mask, compute_->name, c);
  initializing_ = false;
  if (close_after_init_) {
    // Nobody wants the connection any more, so whether Init worked does not
    // matter.
    close_after_init_ = false;
    client_->Close();
    client_->Reset();
    state_ = UmbilicalState::kClosed;
    logger_.Log(toolbelt::LogLevel::kInfo,
                "Umbilical %s disconnected from %s while connecting",
                name_.c_str(), compute_->name.c_str());
    return absl::OkStatus();
  }
  if (!status.ok()) {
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
  if (initializing_) {
    close_after_init_ = true;
    return;
  }
  client_->Close();
  client_->Reset();
  state_ = UmbilicalState::kClosed;
}

} // namespace adastra::capcom
