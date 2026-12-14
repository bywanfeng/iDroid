// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

// Each valid kDisplayFrame packet has one outcome. Only a known buffer
// and a live layer qualify for the panel's original boot/activity count.
struct FrameCounts {
  int64_t submitted;    // ASurfaceTransaction_apply returned, not proof of presentation
  int64_t skipped;      // superseded by a newer frame while pacing
  int64_t unavailable;  // missing buffer or layer, regardless of pacing
};

static inline void count_frame(struct FrameCounts* counts, int available, int skip) {
  if (!available) ++counts->unavailable;
  else if (skip) ++counts->skipped;
  else ++counts->submitted;
}

static inline int64_t eligible_frames(const struct FrameCounts* counts) {
  return counts->submitted + counts->skipped;
}

static inline int64_t received_frames(const struct FrameCounts* counts) {
  return eligible_frames(counts) + counts->unavailable;
}
