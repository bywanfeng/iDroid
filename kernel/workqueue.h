// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdint>

namespace idroid::threads {

constexpr uint32_t kFlagWorkloop = 0x00400000;  // WQ_FLAG_THREAD_WORKLOOP
constexpr uint32_t kFlagKevent = 0x00080000;
constexpr uint32_t kFlagManager = 0x00100000;  // WQ_FLAG_THREAD_EVENT_MANAGER
constexpr uint32_t kFlagOvercommit = 0x00010000;

struct Request {
  uint32_t upcall_flags;  // priority and overcommit bits; KEVENT for event delivery
  uint64_t wl_id = 0;     // WORKLOOP: the workloop to serve

  bool constrained() const {
    return !(upcall_flags & (kFlagOvercommit | kFlagKevent | kFlagWorkloop | kFlagManager));
  }
};

struct Worker {
  uint64_t stack_base = 0;  // guard page at stack_base
  uint32_t port = 0;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool constrained = false;  // counted in g_constrained while it runs its request

  // A worker belongs to one host pthread for its lifetime. Guest upcalls
  // restore that thread's host TLS on entry to the kernel.
  static void bind(Worker* w) { current_ = w; }

  static Worker* current(uint32_t port) {
    Worker* w = current_;
    if (!w || w->port != port || w->generation_ != pool_generation_.load(std::memory_order_relaxed))
      return nullptr;
    return w;
  }

  static void reset_pool() {
    current_ = nullptr;
    // Reject late returns from siblings still running the old image after exec.
    pool_generation_.fetch_add(1, std::memory_order_relaxed);
  }

 private:
  inline static thread_local Worker* current_ = nullptr;
  inline static std::atomic<uint64_t> pool_generation_{0};
  const uint64_t generation_ = pool_generation_.load(std::memory_order_relaxed);
};

// Protected by g_wq_lock. Always dequeue the oldest eligible request, including
// when overcommit and event delivery must bypass a full constrained pool.
class PendingRequests {
 public:
  static constexpr uint32_t kCapacity = 1024;

  bool push(const Request& rq) {
    if (limited_.size() + ready_.size() == kCapacity) return false;
    if (rq.constrained()) {
      limited_.push(rq);
    } else {
      // Only the constrained requests already queued can precede this one.
      // Even across unsigned wrap the distance from limited_.head to this
      // fence stays <= kCapacity until this ready request is consumed.
      fence_[ready_.tail % kCapacity] = limited_.tail;
      ready_.push(rq);
    }
    return true;
  }

  bool pop(bool allow_constrained, Request& out) {
    if (ready_.size() && (!allow_constrained || limited_.head == fence_[ready_.head % kCapacity])) {
      out = ready_.pop();
    } else if (allow_constrained && limited_.size()) {
      out = limited_.pop();
    } else {
      return false;
    }
    return true;
  }

  void clear() {
    limited_.head = limited_.tail = ready_.head = ready_.tail = 0;
  }

 private:
  // A power of two keeps the slot index continuous when a counter wraps.
  static_assert((kCapacity & (kCapacity - 1)) == 0);
  struct Ring {
    uint32_t head = 0, tail = 0;
    Request entries[kCapacity];

    uint32_t size() const { return tail - head; }
    void push(const Request& rq) { entries[tail++ % kCapacity] = rq; }
    Request pop() { return entries[head++ % kCapacity]; }
  };
  Ring limited_, ready_;
  uint32_t fence_[kCapacity];
};

}  // namespace idroid::threads
