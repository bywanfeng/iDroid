// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Darwin arm64 interface layouts from public XNU f6217f89, bsd/skywalk/
// channel/os_channel_private.h, nexus/os_nexus{,_private}.h and
// packet/os_packet_private.h. Only one pair of kernel-pipe rings, no packet pool.
// Offsets stay on the host. Never use a guest-provided pointer, stride or slot index.
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace idroid::bt {
struct Spec {
  uint32_t capacity, tx, rx;
  bool valid() const {
    return capacity >= 64 && capacity <= 4096 && !(capacity & (capacity - 1)) &&
           tx >= 2 && tx <= 512 && rx >= 2 && rx <= 512;
  }
};
static_assert(sizeof(Spec) == 12);

struct Rings {
  static constexpr uint32_t kInfo = 384, kStride = 192, kSchema = 19;
  static constexpr uint64_t kCookie = 0x4944524f49444254ull;
  struct Side { uint32_t ring, slots, meta, bytes, count, cursor; };
  Spec spec;
  Side tx{}, rx{};
  uint32_t size = 0;
  uint8_t* mem = nullptr;

  explicit Rings(Spec s) : spec(s) {
    if (!s.valid()) return;
    uint32_t pos = 1024;
    auto make = [&](uint32_t ring, uint32_t count) {
      uint32_t slots = pos;
      uint32_t meta = ((slots + count * 8 + 63) & ~63u) + 48; // aligned packet after 16-byte preamble
      uint32_t bytes = meta + count * kStride + 16;
      pos = bytes + count * spec.capacity;
      return Side{ring, slots, meta, bytes, count, 0};
    };
    tx = make(512, s.tx);
    rx = make(768, s.rx);
    size = (pos + 16383) & ~16383u;
  }

  static void put(void* dst, unsigned at, uint64_t v, unsigned len = 4) {
    std::memcpy(static_cast<uint8_t*>(dst) + at, &v, len);
  }

  void info(uint8_t* dst, const uint8_t* uuid, const uint8_t* init, uint64_t guest) const {
    std::memset(dst, 0, kInfo);
    std::memcpy(dst, uuid, 16);
    std::memcpy(dst + 16, init + 4, 8);
    // nxprov_params is 64-byte aligned, kernel pipe, single-fragment raw packets.
    auto* p = dst + 64;
    std::memcpy(p, "bluetooth", 9);
    put(p, 64, 9);
    put(p, 68, 1);
    put(p, 72, 2);
    put(p, 76, 2);
    put(p, 80, 2);
    put(p, 88, 1);
    put(p, 92, 1);
    put(p, 96, spec.tx);
    put(p, 100, spec.rx);
    put(p, 104, spec.capacity);
    put(p, 108, kStride);
    put(p, 148, 1);
    std::memcpy(dst + 256, uuid, 16);
    std::memcpy(dst + 272, init + 12, 2);
    put(dst, 276, spec.tx + spec.rx);
    put(dst, 280, size, 8);
    put(dst, 288, guest, 8);
    std::memcpy(dst + 320, init + 48, 16);
  }

  uint32_t load(uint32_t pos) const {
    return __atomic_load_n(reinterpret_cast<uint32_t*>(mem + pos), __ATOMIC_ACQUIRE);
  }
  void publish(uint32_t pos, uint32_t n) {
    __atomic_store_n(reinterpret_cast<uint32_t*>(mem + pos), n, __ATOMIC_RELEASE);
  }
  void init(uint8_t* base) {
    mem = base;
    std::memset(base, 0, size);
    put(base, 0, kSchema);
    put(base, 296, 1);
    put(base, 300, 1);
    put(base, 328, kCookie, 8);
    put(base, 336, 2);
    put(base, 340, 2);
    for (auto* s : {&tx, &rx}) {
      unsigned at = s == &tx ? 368 : 384;
      put(base, at, s->ring, 8);
      put(base, at + 8, s->slots, 8);
      auto* r = base + s->ring;
      put(r, 4, s == &tx ? s->count - 1 : 0);
      put(r, 12, s->count);
      put(r, 16, spec.capacity);
      put(r, 24, kStride, 2);
      put(r, 30, s == &tx, 2);
      put(r, 32, s->bytes - s->ring, 8);
      put(r, 48, s->meta - s->ring, 8);
      put(r, 56, s->slots - s->ring, 8);
      for (uint32_t i = 0; i < s->count; ++i) {
        put(base, s->slots + 8 * i, i);
        put(base, s->slots + 8 * i + 4, 1, 2);
        auto* m = base + s->meta + i * kStride;
        put(m, 0, kCookie ^ (i * kStride + 16), 8);
        put(m, 8, i);
        put(m, 12, 2, 2);
        put(m, 14, 2, 2);
        auto* q = m + 16;
        put(q, 48, UINT32_MAX);
        put(q, 52, i);
        put(q, 56, UINT32_MAX);
        put(q, 60, spec.capacity);
        put(q, 152, 1, 2);
        put(q, 154, 1, 2);
      }
    }
    publish(4, 1u << 31);
  }

  // H4 is a byte stream. Packet boundaries need not coincide with slot boundaries.
  template <class Send> bool transmit(Send send) {
    uint32_t end = load(tx.ring);
    if (end >= tx.count) return false;
    while (tx.cursor != end) {
      uint32_t q = tx.meta + tx.cursor * kStride + 16;
      uint32_t len = load(q + 16), off = load(q + 64);
      if (off > spec.capacity || len > spec.capacity - off) return false;
      if (len && !send(mem + tx.bytes + tx.cursor * spec.capacity + off, len)) return false;
      tx.cursor = (tx.cursor + 1) % tx.count;
      publish(tx.ring + 8, tx.cursor);
      publish(tx.ring + 4, (tx.cursor + tx.count - 1) % tx.count);
    }
    return true;
  }

  bool room() const {
    uint32_t head = load(rx.ring);
    return head < rx.count && (rx.cursor + 1) % rx.count != head;
  }
  bool receive(const uint8_t* data, uint32_t len) {
    if (!room() || !len || len > spec.capacity) return false;
    uint32_t q = rx.meta + rx.cursor * kStride + 16;
    std::memcpy(mem + rx.bytes + rx.cursor * spec.capacity, data, len);
    put(mem, rx.slots + rx.cursor * 8 + 6, len, 2);
    put(mem, q + 16, len);
    put(mem, q + 64, 0);
    put(mem, q + 68, len);
    rx.cursor = (rx.cursor + 1) % rx.count;
    publish(rx.ring + 4, rx.cursor);
    return true;
  }
};
}  // namespace idroid::bt
