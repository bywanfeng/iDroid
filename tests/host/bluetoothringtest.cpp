// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../kernel/bluetooth_ring.h"

#include <cassert>
#include <vector>

using namespace idroid::bt;

int main() {
  for (Spec s : {Spec{24, 2, 2}, Spec{65, 2, 2}, Spec{4096, 1, 2}, Spec{64, 2, 513}})
    assert(!Rings(s).size);
  Rings r({64, 2, 3});
  std::vector<uint64_t> storage(r.size / 8);
  auto* base = reinterpret_cast<uint8_t*>(storage.data());
  r.init(base);
  assert(r.load(0) == 19 && r.load(4) && r.load(368) == r.tx.ring && r.load(384) == r.rx.ring);
  assert(r.load(r.tx.ring + 4) == 1 && r.load(r.rx.ring + 4) == 0);
  uint8_t init[72]{}, uuid[16]{1}, info[Rings::kInfo]{};
  r.info(info, uuid, init, 0x12340000);
  uint64_t guest;
  memcpy(&guest, info + 288, 8);
  assert(guest == 0x12340000 && info[0] == 1 && info[256] == 1);

  const uint8_t reset[] = {1, 3, 12, 0};
  unsigned sent = 0;
  auto send = [&](const uint8_t* bytes, unsigned n) {
    assert(n == sizeof reset && !memcmp(bytes, reset, n));
    ++sent;
    return true;
  };
  for (unsigned i = 0; i < 8; ++i) {
    unsigned tx = i % 2, at = r.tx.meta + tx * Rings::kStride + 16;
    memcpy(base + r.tx.bytes + tx * 64 + 60, reset, sizeof reset);
    r.publish(at + 16, sizeof reset);
    r.publish(at + 64, 60);
    r.publish(r.tx.ring, 1 - tx);
    assert(r.transmit(send) && sent == i + 1 && r.load(r.tx.ring + 4) == tx);
  }
  r.publish(r.tx.ring, 2);
  assert(!r.transmit(send));
  r.publish(r.tx.ring, 1);
  for (unsigned bad : {61u, UINT32_MAX}) {
    r.publish(r.tx.meta + 80, bad);
    assert(!r.transmit(send) && sent == 8 && !r.tx.cursor);
  }
  r.publish(r.tx.meta + 80, 0);
  r.publish(r.tx.meta + 32, UINT32_MAX);
  assert(!r.transmit(send));
  const uint8_t reply[] = {4, 14, 4, 1, 3, 12, 0};
  assert(!r.receive(reply, 0) && !r.receive(reply, 65));
  for (unsigned i = 0; i < 10; ++i) {
    unsigned slot = r.rx.cursor;
    assert(r.receive(reply, sizeof reply));
    assert(r.load(r.rx.meta + slot * Rings::kStride + 32) == sizeof reply);
    assert(!memcmp(base + r.rx.bytes + slot * 64, reply, sizeof reply));
    assert(r.receive(reply, sizeof reply) && !r.room() && !r.receive(reply, sizeof reply));
    r.publish(r.rx.ring, r.rx.cursor);
  }
  r.publish(r.rx.ring, 3);
  assert(!r.room());
}
