// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++17 -O2 -pthread tests/host/presentsignaltest.cpp -o build/presentsignaltest
// Run without arguments for correctness, or with --bench for synchronous packet timings.
// Three ABBA cycles per event count after warmup. Only packet counts and
// signal order are asserted; the timings depend on the host and its load.

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "../../kernel/gpu_present.h"

namespace {
using namespace idroid::gpulink;

void test_releases() {
  std::vector<SwapEvent> events;
  for (uint64_t i = 1; i <= 5; ++i) events.push_back({(1ull << 40) + i, (1ull << 46) + i});
  const auto rq = present_request(7, 123, 456, &events);
  assert(rq.in[0] == 7 && rq.in[1] == 123 && rq.in[2] == 456);
  assert(rq.scalars_in == 13 && rq.scalars_out == 2);
  Reply rp{};
  rp.scalars_out = 1;
  rp.out[0] = 1;
  rp.out[1] = events.size();  // old host, no count regardless of trailing data
  consume_releases(rq, rp, events);
  assert(events.size() == 5);

  const auto reject = [&](const Request& request, Reply reply) {
    release_copied(request, reply, [](uint64_t, uint64_t) { assert(false); return false; });
    assert(reply.scalars_out == 1);
    consume_releases(request, reply, events);
    assert(events.size() == 5);
  };
  auto unconfirmed = rp;
  unconfirmed.out[0] = 0;
  reject(rq, unconfirmed);  // timeout or no copy
  auto refused = rp;
  refused.result = -1;
  reject(rq, refused);
  auto legacy = present_request(7, 123, 456, nullptr);  // old guest or earlier swap pending
  assert(legacy.scalars_in == 3 && legacy.scalars_out == 0);
  reject(legacy, rp);
  reject(present_request(0, 123, 456, &events), rp);
  std::vector<SwapEvent> list;
  reject(present_request(7, 123, 456, &list), rp);
  list.resize(kScalars);
  reject(present_request(7, 123, 456, &list), rp);
  for (unsigned count : {3u, 4u, 6u, kScalars + 1}) {
    auto bad = rq;
    bad.scalars_in = count;
    reject(bad, rp);
  }

  // A spurious count alone is insufficient to consume any releases.
  for (auto reply : {unconfirmed, refused}) {
    reply.scalars_out = 2;
    consume_releases(rq, reply, events);
    assert(events.size() == 5);
  }
  auto invalid_ack = rp;
  invalid_ack.scalars_out = 2;
  invalid_ack.out[1] = events.size() + 1;
  consume_releases(rq, invalid_ack, events);
  assert(events.size() == 5);
  for (unsigned success = 0; success <= events.size(); ++success) {
    auto pending = events;
    auto reply = rp;
    unsigned calls = 0;
    release_copied(rq, reply, [&](uint64_t name, uint64_t value) {
      assert(calls < events.size());
      assert(name == events[calls].name && value == events[calls].value);
      return calls++ < success;
    });
    assert(calls == std::min<unsigned>(success + 1, events.size()));
    assert(reply.scalars_out == 2 && reply.out[1] == success);
    consume_releases(rq, reply, pending);
    assert(pending.size() == events.size() - success);
    for (unsigned i = 0; i < pending.size(); ++i)
      assert(pending[i].name == events[i + success].name && pending[i].value == events[i + success].value);
  }
}

// A real packet round trip for each wait, present and remaining release.
// No GPU work or display delay. Keep reply sizes and event work identical.
template <typename T>
void send_packet(int fd, const T& packet) {
  const auto n = send(fd, &packet, sizeof packet, 0);
  assert(n == sizeof packet);
}

template <typename T>
void receive_packet(int fd, T& packet) {
  const auto n = recv(fd, &packet, sizeof packet, 0);
  assert(n == sizeof packet);
}

void serve(int fd, unsigned releases) {
  uint64_t frame = 0, signalled = 0;
  auto signal = [&](uint64_t name, uint64_t value) {
    assert(name == signalled + 1 && value == frame);
    ++signalled;
    return true;
  };
  for (;;) {
    Request rq{};
    receive_packet(fd, rq);
    assert(!rq.op || rq.magic == kMagic);
    Reply rp{};
    if (rq.op == kEventWait) {
      assert(!frame || signalled == releases);
      signalled = 0;
      frame = rq.in[1];
    } else if (rq.op == kPresent) {
      rp.scalars_out = 1;
      rp.out[0] = 1;
      release_copied(rq, rp, signal);
    } else if (rq.op == kEventSignal) {
      signal(rq.in[0], rq.in[1]);
    } else {
      assert(!rq.op && signalled == releases);
      return;
    }
    send_packet(fd, rp);
  }
}

void benchmark(unsigned releases) {
  int pair[2];
#ifdef __APPLE__
  // Darwin has no AF_UNIX SOCK_SEQPACKET. DGRAM preserves message boundaries.
  const int kind = SOCK_DGRAM;
#else
  const int kind = SOCK_SEQPACKET;
#endif
  if (socketpair(AF_UNIX, kind, 0, pair)) std::abort();
  std::thread host(serve, pair[1], releases);
  std::vector<SwapEvent> pending;
  pending.reserve(releases);
  unsigned packets = 0;
  auto call = [&](const Request& rq) {
    send_packet(pair[0], rq);
    Reply rp{};
    receive_packet(pair[0], rp);
    ++packets;
    return rp;
  };
  auto frame = [&](uint64_t number, bool fused) {
    pending.clear();
    for (unsigned i = 1; i <= releases; ++i) pending.push_back({i, number});
    Request rq{};
    rq.magic = kMagic;
    rq.op = kEventWait;
    rq.in[0] = 1;
    rq.in[1] = number;
    rq.scalars_in = 3;
    call(rq);
    const auto present = present_request(7, 123, 456, fused ? &pending : nullptr);
    consume_releases(present, call(present), pending);
    rq.op = kEventSignal;
    rq.scalars_in = 2;
    for (auto event : pending) {
      rq.in[0] = event.name;
      rq.in[1] = event.value;
      call(rq);
    }
  };
  for (unsigned i = 1; i <= 200; ++i) frame(i, i % 2);
  using Clock = std::chrono::steady_clock;
  constexpr unsigned frames = 1000;
  for (unsigned run = 0; run < 12; ++run) {
    const bool fused = run % 4 == 1 || run % 4 == 2;
    double times[frames];
    packets = 0;
    for (unsigned i = 0; i < frames; ++i) {
      const auto start = Clock::now();
      frame(i + 1, fused);
      times[i] = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    }
    assert(packets == frames * (2 + (fused ? 0 : releases)));
    std::sort(times, times + frames);
    std::printf("%u,%s,%u,%u,%u,%.3f,%.3f\n", releases, fused ? "fused" : "baseline", run,
                frames, packets, times[frames / 2], times[frames * 99 / 100 - 1]);
  }
  send_packet(pair[0], Request{});
  host.join();
  close(pair[0]);
  close(pair[1]);
}
}  // namespace

int main(int argc, char** argv) {
  test_releases();
  if (argc == 2 && !std::strcmp(argv[1], "--bench")) {
    std::puts("releases,variant,run,frames,roundtrips,p50_us,p99_us");
    benchmark(1);
    benchmark(5);
  }
}
