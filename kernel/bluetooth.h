// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>

namespace idroid::trap { struct Sys; }
namespace idroid::bt {
inline constexpr char kName[] = "com.apple.uart.sk.bluetooth";
inline constexpr uint32_t kControl = 0x49444254;
inline uint8_t address[6]{};
inline bool enabled = false;
inline bool owns(const char* path) { return enabled && !strcmp(path, "/usr/sbin/bluetoothd"); }
void configure(const char* name);
void closed(int fd);
bool call(int n, const uint64_t* args, trap::Sys* result);
}  // namespace idroid::bt
