// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>

#include "../../app/jni/frame_counts.h"

int main(void) {
  struct FrameCounts counts = {0};
  assert(received_frames(&counts) == 0);
  assert(eligible_frames(&counts) == 0);

  // No layer or no matching buffer. A pacing skip must not count this twice.
  count_frame(&counts, 0, 0);
  count_frame(&counts, 0, 1);
  assert(received_frames(&counts) == 2);
  assert(counts.unavailable == 2 && counts.skipped == 0 && counts.submitted == 0);
  assert(eligible_frames(&counts) == 0);

  // The legacy boot counter includes a superseded frame even though no
  // transaction was applied for it.
  count_frame(&counts, 1, 1);
  assert(received_frames(&counts) == 3);
  assert(counts.skipped == 1 && counts.submitted == 0);
  assert(eligible_frames(&counts) == 1);
  count_frame(&counts, 1, 0);
  assert(received_frames(&counts) == 4);
  assert(counts.skipped == 1 && counts.submitted == 1);
  assert(eligible_frames(&counts) == 2);

  counts.submitted = UINT32_MAX;
  count_frame(&counts, 1, 0);
  assert(counts.submitted == INT64_C(4294967296));
  assert(received_frames(&counts) == counts.submitted + counts.skipped + counts.unavailable);
  return 0;
}
