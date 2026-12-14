// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <vector>

#include "gpu_link.h"

namespace idroid::gpulink {

struct SwapEvent {
  uint64_t name;  // the event port's name
  uint64_t value;
};

// A swap has at most five signals. The request already has room for them.
// No extension when an earlier frame still has releases due in the kernel.
inline Request present_request(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                               const std::vector<SwapEvent>* signals) {
  Request rq{};
  rq.magic = kMagic;
  rq.op = kPresent;
  rq.in[0] = surface;
  rq.in[1] = since_ns;
  rq.in[2] = period_ns;
  rq.scalars_in = 3;
  if (surface && signals && !signals->empty() && signals->size() <= (kScalars - 3) / 2) {
    rq.scalars_out = 2;
    for (const auto& event : *signals) {
      rq.in[rq.scalars_in++] = event.name;
      rq.in[rq.scalars_in++] = event.value;
    }
  }
  return rq;
}

// Only after the display confirms this particular copy, outside the present
// lock. Stop at the first failure so the guest can finish the suffix in order.
template <typename Signal>
void release_copied(const Request& rq, Reply& rp, Signal signal) {
  if (rq.op != kPresent || !rq.in[0] || rq.scalars_out != 2 || rq.scalars_in < 5 ||
      rq.scalars_in > kScalars || rq.scalars_in % 2 == 0 || rp.result || rp.out[0] != 1) return;
  rp.scalars_out = 2;
  rp.out[1] = 0;
  for (uint32_t i = 3; i < rq.scalars_in; i += 2) {
    if (!signal(rq.in[i], rq.in[i + 1])) break;
    ++rp.out[1];
  }
}

// An old host returns only the copied flag. Keep all signals in that case.
inline void consume_releases(const Request& rq, const Reply& rp, std::vector<SwapEvent>& signals) {
  if (rq.op == kPresent && rq.scalars_out == 2 && rq.scalars_in == 3 + 2 * signals.size() &&
      rp.scalars_out == 2 && !rp.result && rp.out[0] == 1 && rp.out[1] <= signals.size())
    signals.erase(signals.begin(), signals.begin() + rp.out[1]);
}

}  // namespace idroid::gpulink
