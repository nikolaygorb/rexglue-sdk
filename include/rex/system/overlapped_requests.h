#pragma once

#include <cstdint>
#include <optional>
#include <unordered_map>

namespace rex::system {

// The owning KernelState serializes this table and guest completion publication
// with its global critical region. A callback runs outside that region.
class OverlappedRequests {
 public:
  using Id = uint64_t;
  struct Request {
    Id id;
    uint32_t thread;
    bool running = false;
  };

  std::optional<Id> Add(uint32_t address, uint32_t thread) {
    auto it = requests_.find(address);
    if (it != requests_.end() && it->second.running) {
      return std::nullopt;
    }
    const Id id = ++next_id_;
    requests_.insert_or_assign(address, Request{id, thread});
    return id;
  }

  bool Claim(uint32_t address, Id id) {
    auto it = requests_.find(address);
    if (it == requests_.end() || it->second.id != id || it->second.running) {
      return false;
    }
    it->second.running = true;
    return true;
  }

  bool Finish(uint32_t address, Id id) {
    auto it = requests_.find(address);
    if (it == requests_.end() || it->second.id != id || !it->second.running) {
      return false;
    }
    requests_.erase(it);
    return true;
  }

  std::optional<uint32_t> Cancel(uint32_t address) {
    auto it = requests_.find(address);
    if (it == requests_.end() || it->second.running) {
      return std::nullopt;
    }
    const uint32_t thread = it->second.thread;
    requests_.erase(it);
    return thread;
  }

  void DiscardQueued() {
    std::erase_if(requests_, [](const auto& entry) { return !entry.second.running; });
  }

  std::optional<Id> RunningId(uint32_t address) const {
    auto it = requests_.find(address);
    if (it == requests_.end() || !it->second.running) return std::nullopt;
    return it->second.id;
  }

  bool IsRunning(uint32_t address) const { return RunningId(address).has_value(); }

 private:
  Id next_id_ = 0;
  std::unordered_map<uint32_t, Request> requests_;
};

}  // namespace rex::system
