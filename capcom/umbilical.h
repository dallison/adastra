// Portions of this file are contributed by General Motors.

#pragma once

#include "stagezero/client/client.h"
#include "toolbelt/logging.h"
#include <functional>
#include <memory>

namespace adastra::capcom {

struct Compute {
  std::string name;
  toolbelt::SocketAddress addr;

  // The set of cgroups that are assigned to this compute.  This is an ordered
  // map that owns the cgroups.  The ordering is necessary for topological
  // sorting of the cgroups.
  std::map<std::string, std::shared_ptr<Cgroup>> cgroups;

  friend bool operator==(const Compute &lhs, const Compute &rhs) {
    return (lhs.name == rhs.name) && (lhs.addr == rhs.addr);
  }
  friend bool operator!=(const Compute &lhs, const Compute &rhs) {
    return !(lhs == rhs);
  }

  absl::Status AddCgroup(std::shared_ptr<Cgroup> cgroup) {
    auto it = cgroups.find(cgroup->name);
    if (it != cgroups.end()) {
      return absl::InternalError(absl::StrFormat(
          "Cgroup %s already exists on compute %s", cgroup->name, name));
    }
    cgroups.emplace(cgroup->name, cgroup);
    return absl::OkStatus();
  }

  absl::Status RemoveCgroup(const std::string &cgroup) {
    auto it = cgroups.find(cgroup);
    if (it != cgroups.end()) {
      cgroups.erase(it);
      return absl::OkStatus();
    }
    return absl::InternalError(absl::StrFormat(
        "Cgroup %s does not exist on compute %s", cgroup, name));
  }

  std::shared_ptr<Cgroup> FindCgroup(const std::string &cgroup) const {
    auto it = cgroups.find(cgroup);
    if (it != cgroups.end()) {
      return it->second;
    }
    return nullptr;
  }
};

// An umbilical connects capcom to StageZero via a client connection.
enum class UmbilicalState {
  kClosed,
  kConnecting,
  kConnected,
};

// Umbilicals are owned through shared_ptrs, and a coroutine using one across a
// wait must hold one too, so that it lives until the coroutine is done even if
// its owner lets go.
class Umbilical : public std::enable_shared_from_this<Umbilical> {
public:
  Umbilical(std::string name, toolbelt::Logger &logger,
            std::shared_ptr<Compute> compute,
            std::shared_ptr<stagezero::Client> client, bool is_static = false)
      : name_(name), logger_(logger), compute_(compute), client_(client),
        is_static_(is_static) {}

  // The umbilical must be preconditioned before it can be connected.  This is
  // done to prevent races where coroutines are doing the connections.  Returns
  // true if the caller is responsible for connecting the umbilical.
  bool Precondition();

  void Fail() { state_ = UmbilicalState::kClosed; }
  void Close() {}

  // Connect the umbilical with a new client.  It must have been
  // preconditioned first.  If the last reference was given back by Disconnect
  // while connecting, the connection is closed again and this returns OK with
  // the umbilical closed, so callers check IsConnected().  If given, setup is
  // called with the new client once it has connected and the umbilical stays
  // connecting until setup has finished.  If Init or setup fail, the umbilical
  // stays connecting so that Connect can be retried.
  absl::Status
  Connect(int event_mask, co::Coroutine *c,
          std::function<absl::Status(std::shared_ptr<stagezero::Client>)>
              setup = nullptr);
  void Disconnect(bool dynamic_only = false);

  int IncStaticRefs(int inc) { return staticRefs_ += inc; }
  bool HasStaticRefs() const { return staticRefs_ > 0; }

  std::shared_ptr<Compute> GetCompute() const { return compute_; }
  std::shared_ptr<stagezero::Client> GetClient() const { return client_; }

  bool IsConnected() const {
    return client_ != nullptr && client_->IsConnected() &&
           state_ == UmbilicalState::kConnected;
  }

  bool IsConnecting() const { return state_ == UmbilicalState::kConnecting; }

  bool IsStatic() const { return is_static_; }

private:
  // Closing the client's sockets under a coroutine waiting on them leaves it
  // waiting on a closed fd, and the coroutine scheduler may still be polling
  // that fd number when it is reused, so whatever coroutine waits on the new
  // fd can stall.  So rather than closing the client, the umbilical lets go of
  // it, and the sockets close once the last coroutine using it lets go too.
  void DropClient() {
    client_ = std::make_shared<stagezero::Client>();
    state_ = UmbilicalState::kClosed;
  }

  std::string name_;
  toolbelt::Logger &logger_;

  std::shared_ptr<Compute> compute_ = nullptr;
  std::shared_ptr<stagezero::Client> client_{};
  UmbilicalState state_ = UmbilicalState::kClosed;
  int staticRefs_ = 0;
  int dynamicRefs_ = 0;
  bool is_static_ = false;
};

} // namespace adastra::capcom
