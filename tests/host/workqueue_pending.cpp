// SPDX-License-Identifier: GPL-3.0-or-later

// Portable worker identity and admission order tests. Pass --bench to compare
// the two data structures in isolation, excluding scheduling and guest work.
#include "../../kernel/workqueue.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>

namespace {

using namespace idroid::threads;
constexpr unsigned kCapacity = PendingRequests::kCapacity;
constexpr unsigned kIterations = 100000;

void check(bool ok) {
  if (!ok) std::abort();
}

// Reference model from threads.cpp at 772a0e1.
struct Linear {
  Request pending[kCapacity];
  unsigned count = 0;

  bool push(const Request& rq) {
    if (count == kCapacity) return false;
    pending[count++] = rq;
    return true;
  }

  bool pop(bool allow_constrained, Request& out) {
    for (unsigned i = 0; i < count; ++i) {
      bool constrained = !(pending[i].upcall_flags & (0x00010000 | 0x00080000 | 0x00400000 | 0x00100000));
      if (constrained && !allow_constrained) continue;
      out = pending[i];
      for (unsigned k = i + 1; k < count; ++k) pending[k - 1] = pending[k];
      --count;
      return true;
    }
    return false;
  }

  void clear() { count = 0; }
};

void test_worker() {
  Worker old;
  old.port = 7;
  Worker::bind(&old);
  check(Worker::current(7) == &old);
  check(!Worker::current(8));
  std::thread sibling([] {
    check(!Worker::current(7));
    Worker other;
    other.port = 8;
    Worker::bind(&other);
    check(Worker::current(8) == &other);
    Worker::reset_pool();
    check(!Worker::current(8));
  });
  sibling.join();
  check(!Worker::current(7));  // the old worker pre-dates the pool reset
  Worker fresh;
  fresh.port = 7;
  Worker::bind(&fresh);
  check(Worker::current(7) == &fresh);
  Worker::bind(nullptr);
  check(!Worker::current(7));
  puts("workqueue: worker identity isolated across threads and pool resets");
}

void test_pending() {
  Linear old;
  PendingRequests queue;
  auto push = [&](Request rq) {
    bool expected = old.push(rq);
    check(queue.push(rq) == expected);
  };
  auto pop = [&](bool allow) {
    Request a{}, b{};
    bool expected = old.pop(allow, a);
    check(queue.pop(allow, b) == expected);
    check(a.upcall_flags == b.upcall_flags && a.wl_id == b.wl_id);
  };
  // Full backlog, forced bypass of waiting regular requests, shared limit
  // and repeated reuse of the same ring slots, including across clear().
  for (uint32_t flags : {0u, kFlagKevent, kFlagManager, kFlagWorkloop, kFlagOvercommit}) {
    for (unsigned i = 0; i < kCapacity; ++i) push({flags, i});
    push({kFlagWorkloop, 10001});
    pop(false);
    pop(true);
    push({kFlagManager, 10002});
    for (unsigned i = 0; i < kCapacity; ++i) pop(true);
    pop(false);
  }

  std::mt19937 rng(0x7711);
  constexpr uint32_t flags[] = {0, 0, 0, 0x01000000, kFlagOvercommit, kFlagManager | kFlagKevent,
                                kFlagWorkloop | kFlagKevent, kFlagKevent};
  for (unsigned i = 1; i <= 500000; ++i) {
    if (i % 49999 == 0) {
      old.clear();
      queue.clear();
    }
    if (rng() & 1) push({flags[rng() % 8] | (i % 6), i});
    else pop((rng() & 1) != 0);
  }
  while (old.count) pop(true);
  pop(true);
  puts("workqueue: admission matches linear FIFO");
}

// Keep the operation opaque to the driver so a compiler cannot fold the
// push/pop of a known request class into one constant result.
template <class Queue>
__attribute__((noinline)) uint64_t cycle(Queue& q, Request rq, bool allow_constrained) {
  Request got;
  check(q.push(rq) && q.pop(allow_constrained, got));
  return got.wl_id;
}

template <class Queue>
double bench(unsigned depth, bool bypass) {
  Queue q;
  for (unsigned i = 1; i < depth; ++i) q.push({0, i});
  uint64_t sum = 0;
  auto start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < kIterations; ++i)
    sum += cycle(q, {bypass ? kFlagKevent : 0, depth + i}, !bypass);
  auto elapsed = std::chrono::steady_clock::now() - start;
  uint64_t first = bypass ? depth : 1;
  check(sum == kIterations * (first * 2 + kIterations - 1) / 2);
  return std::chrono::duration<double, std::nano>(elapsed).count() / kIterations;
}

// Model the old successful, uncontended Lock path and a hit at the last
// slot. The old lookup took a separate lock even when the worker never parks.
template <bool linear>
__attribute__((noinline)) Worker* find_worker(Worker** slots, unsigned depth, uint32_t port,
                                               std::atomic<int>& lock) {
  if (!linear) return Worker::current(port);
  Worker* found = nullptr;
  int expected = 0;
  check(lock.compare_exchange_strong(expected, 1, std::memory_order_acquire));
  for (unsigned j = 0; j < depth; ++j) {
    if (slots[j]->port == port) {
      found = slots[j];
      break;
    }
  }
  check(lock.exchange(0, std::memory_order_release) == 1);
  return found;
}

template <bool linear>
double lookup(unsigned depth) {
  Worker workers[512];
  Worker* slots[512];
  for (unsigned i = 0; i < depth; ++i) {
    workers[i].port = i + 1;
    slots[i] = &workers[i];
  }
  Worker::bind(slots[depth - 1]);
  std::atomic<int> lock{0};
  auto start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < kIterations; ++i)
    check(find_worker<linear>(slots, depth, depth, lock) == slots[depth - 1]);
  auto elapsed = std::chrono::steady_clock::now() - start;
  Worker::bind(nullptr);
  return std::chrono::duration<double, std::nano>(elapsed).count() / kIterations;
}

template <class Before, class After>
void compare(const char* name, unsigned depth, Before before, After after) {
  for (unsigned trial = 0; trial < 6; ++trial) {
    double a, b;
    if (trial % 2 == 0) {
      a = before();
      b = after();
    } else {
      b = after();
      a = before();
    }
    printf("%s,%u,%.2f,%.2f\n", name, depth, a, b);
  }
}

}  // namespace

int main(int argc, char** argv) {
  test_worker();
  test_pending();
  if (argc != 2 || std::strcmp(argv[1], "--bench") != 0) return 0;
  puts("mode,depth,before_ns,after_ns");
  for (unsigned depth : {1u, 4u, 64u, 256u, 512u})
    compare("lookup", depth, [=] { return lookup<true>(depth); }, [=] { return lookup<false>(depth); });
  for (bool bypass : {false, true}) {
    for (unsigned depth : {1u, 4u, 64u, 256u, kCapacity})
      compare(bypass ? "bypass" : "FIFO", depth, [=] { return bench<Linear>(depth, bypass); },
              [=] { return bench<PendingRequests>(depth, bypass); });
  }
}
