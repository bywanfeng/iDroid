// SPDX-License-Identifier: GPL-3.0-or-later

// iOS 27 UART.Skywalk control ABI documented by OneiOS c801314e,
// drivers/bluetooth/oneios_bt_sk.c. This is a userspace implementation for ikernel.
#include "bluetooth.h"
#include "bluetooth_ring.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

#include <condition_variable>
#include <mutex>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

namespace idroid::bt {
namespace {
using namespace idroid::gen;
using trap::Sys;
namespace d = idroid::darwin;
sockaddr_un endpoint{};
socklen_t endpoint_size;

// The app owns an external controller. A probe returns its actual public address
// and closes. Each channel gets a new H4 stream, including after daemon restart.
int open_link(bool probe) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  timeval timeout{1, 0};
  ucred peer{};
  socklen_t n = sizeof peer;
  uint8_t op = probe ? 0 : 1, mac[6]{};
  if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) ||
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
      connect(fd, reinterpret_cast<sockaddr*>(&endpoint), endpoint_size) ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) || peer.uid != getuid() ||
      send(fd, &op, 1, MSG_NOSIGNAL) != 1 || recv(fd, mac, 6, MSG_WAITALL) != 6 ||
      std::all_of(mac, mac + 6, [](uint8_t v) { return !v; }) ||
      std::all_of(mac, mac + 6, [](uint8_t v) { return v == 255; }) ||
      (!probe && memcmp(address, mac, 6))) {
    close(fd);
    return -1;
  }
  timeout = {};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout)) {
    close(fd);
    return -1;
  }
  if (probe) memcpy(address, mac, 6);
  return fd;
}

// One controller in the daemon's process. The receive thread owns no guest addresses.
// Keep a separate host mapping while the guest has its descriptor.
struct Channel {
  std::mutex lock;
  std::condition_variable space;
  int ctl = -1, fd = -1, notify = -1, link = -1;
  bool stopping = false, signaled = false;
  pthread_t reader{};
  uint64_t guest = 0;
  uint8_t uuid[16]{}, init[72]{}, termios[72]{};
  Rings rings{Spec{}};

  void unmap() {
    if (guest) vm::deallocate(guest, rings.size);
    if (rings.mem) munmap(rings.mem, rings.size);
    guest = 0;
    rings.mem = nullptr;
  }

  bool map() {
    int file = syscall(SYS_memfd_create, "idroid-bt", 1);
    if (file < 0) return false;
    bool ok = false;
    if (!ftruncate(file, rings.size)) {
      auto* alias = mmap(nullptr, rings.size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
      if (alias != MAP_FAILED) {
        rings.mem = static_cast<uint8_t*>(alias);
        guest = vm::allocate(rings.size);
        ok = guest && mmap(reinterpret_cast<void*>(guest), rings.size, PROT_READ | PROT_WRITE,
                          MAP_FIXED | MAP_SHARED, file, 0) != MAP_FAILED;
      }
    }
    close(file);
    if (ok) rings.init(rings.mem);
    else unmap();
    return ok;
  }

  static void* pump(void* data) {
    auto& c = *static_cast<Channel*>(data);
    uint8_t bytes[4096];
    for (;;) {
      ssize_t got = recv(c.link, bytes, c.rings.spec.capacity, 0);
      if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      std::unique_lock guard(c.lock);
      if (got <= 0 || c.stopping) break;
      c.space.wait(guard, [&] { return c.stopping || c.rings.room(); });
      if (c.stopping || !c.rings.receive(bytes, got)) break;
      if (!c.signaled) {
        if (send(c.notify, "r", 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1) break;
        c.signaled = true;
      }
    }
    c.rings.publish(4, 0);
    shutdown(c.notify, SHUT_RDWR);
    return nullptr;
  }

  Sys start(const uint64_t* a) {
    if (ctl < 0 || !rings.size || fd >= 0 || a[1] != sizeof init) return Sys::fail(d::ENXIO_);
    if (!trap::copy_in(init, a[0], sizeof init)) return Sys::fail(d::EFAULT_);
    uint32_t mode = 0, version = 0;
    memcpy(&version, init, 4);
    memcpy(&mode, init + 4, 4);
    if (version != 1 || (mode & (8 | 64)) || memcmp(init + 16, uuid, 16)) return Sys::fail(d::EINVAL_);
    link = open_link(false);
    if (link < 0) return Sys::fail(d::ENXIO_);
    int pair[2];
    if (!map() || socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair)) {
      unmap();
      close(link);
      link = -1;
      return Sys::fail(d::ENOMEM_);
    }
    fd = pair[0];
    notify = pair[1];
    signaled = false;
    if (create_host_thread(&reader, nullptr, pump, this)) {
      close(fd);
      close(notify);
      close(link);
      fd = notify = link = -1;
      unmap();
      return Sys::fail(d::EAGAIN_);
    }
    logf("bluetooth: H4 channel opened, %u bytes, %u TX and %u RX slots",
         rings.spec.capacity, rings.spec.tx, rings.spec.rx);
    return Sys::ok(fd);
  }

  Sys sync(uint32_t mode) {
    if (!rings.load(4)) return Sys::fail(d::ENXIO_);
    if (mode == 1) {
      uint32_t head = rings.load(rings.rx.ring);
      if (head >= rings.rx.count) return Sys::fail(d::EINVAL_);
      rings.publish(rings.rx.ring + 8, head);
      if (signaled && head == rings.rx.cursor) {
        char b;
        recv(fd, &b, 1, MSG_DONTWAIT);
        signaled = false;
      }
      space.notify_one();
      return Sys::ok();
    }
    if (mode) return Sys::fail(d::ENOTSUP_);
    bool ok = rings.transmit([&](const uint8_t* p, uint32_t size) {
      while (size) {
        ssize_t n = send(link, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= n;
      }
      return true;
    });
    if (!ok) shutdown(link, SHUT_RDWR);
    return ok ? Sys::ok() : Sys::fail(d::EIO_);
  }

  Sys option(const uint64_t* a, bool get) {
    uint32_t key = a[2];
    if (!get) {
      if (key == 0x80487414 && a[4] == sizeof termios)
        return trap::copy_in(termios, a[3], sizeof termios) ? Sys::ok() : Sys::fail(d::EFAULT_);
      if (key != 0x800c5414) return Sys::fail(d::ENOPROTOOPT_);
      Spec spec{};
      if (a[4] != sizeof spec) return Sys::fail(d::EINVAL_);
      if (!trap::copy_in(&spec, a[3], sizeof spec)) return Sys::fail(d::EFAULT_);
      if (!spec.valid()) return Sys::fail(d::EINVAL_);
      if (rings.size) return memcmp(&spec, &rings.spec, sizeof spec) ? Sys::fail(d::EBUSY_) : Sys::ok();
      if (getrandom(uuid, sizeof uuid, 0) != sizeof uuid) return Sys::fail(d::EIO_);
      rings = Rings(spec);
      return Sys::ok();
    }
    auto answer = [&](const void* buf, uint32_t size) {
      uint32_t cap;
      if (!trap::copy_in(&cap, a[4], sizeof cap)) return Sys::fail(d::EFAULT_);
      if (cap < size) return Sys::fail(d::EINVAL_);
      return trap::copy_out(a[3], buf, size) && trap::copy_out(a[4], &size, sizeof size)
                 ? Sys::ok() : Sys::fail(d::EFAULT_);
    };
    if (key == 0x40487413) return answer(termios, sizeof termios);
    if (!rings.size) return Sys::fail(d::ENXIO_);
    if (key == 0x400c5413) return answer(&rings.spec, sizeof rings.spec);
    if (key == 0x40105412) return answer(uuid, sizeof uuid);
    return Sys::fail(d::ENOPROTOOPT_);
  }
} channel;
}  // namespace

void configure(const char* name) {
  if (!name || !*name || strlen(name) >= sizeof endpoint.sun_path - 1) return;
  endpoint.sun_family = AF_UNIX;
  memcpy(endpoint.sun_path + 1, name, strlen(name));
  endpoint_size = offsetof(sockaddr_un, sun_path) + 1 + strlen(name);
  int fd = open_link(true);
  if (fd >= 0) {
    close(fd);
    enabled = true;
  }
  logf("bluetooth: H4 controller %s", enabled ? "available" : "unavailable");
}

void closed(int fd) {
  auto& c = channel;
  std::unique_lock guard(c.lock);
  if (c.ctl == fd) c.ctl = -1;
  if (c.fd == fd && !c.stopping) {
    c.stopping = true;
    shutdown(c.link, SHUT_RDWR);
    c.space.notify_all();
    guard.unlock();
    pthread_join(c.reader, nullptr);
    guard.lock();
    close(c.link);
    close(c.notify);
    c.link = c.fd = c.notify = -1;
    c.unmap();
    c.rings = Rings(c.rings.spec);
    c.stopping = false;
  }
  if (c.ctl == -1 && c.fd == -1) c.rings = Rings(Spec{});
}

bool call(int n, const uint64_t* a, Sys* out) {
  auto& c = channel;
  int fd = static_cast<int>(a[0]);
  if (n == B_connect || n == B_connect_nocancel) {
    uint8_t name[8];
    uint32_t id;
    if (fd < 0 || a[2] < 8 || !trap::copy_in(name, a[1], 8) || name[1] != 32) return false;
    memcpy(&id, name + 4, 4);
    if (id != kControl) return false;
    std::lock_guard guard(c.lock);
    if (c.ctl != -1 || c.fd != -1) *out = Sys::fail(d::EBUSY_);
    else {
      c.ctl = fd;
      memset(c.termios, 0, sizeof c.termios);
      *out = Sys::ok();
    }
    return true;
  }
  if (n != B_setsockopt && n != B_getsockopt && (n < B___channel_open || n > B___channel_sync)) return false;
  std::lock_guard guard(c.lock);
  if (c.stopping) return false;
  if (n == B___channel_open) *out = c.start(a);
  else if (fd >= 0 && fd == c.ctl && (n == B_setsockopt || n == B_getsockopt))
    *out = c.option(a, n == B_getsockopt);
  else if (fd >= 0 && fd == c.fd && n == B___channel_sync) *out = c.sync(a[1]);
  else if (fd >= 0 && fd == c.fd && n == B___channel_get_info) {
    uint8_t info[Rings::kInfo];
    c.rings.info(info, c.uuid, c.init, c.guest);
    *out = a[2] != sizeof info ? Sys::fail(d::EINVAL_) :
           trap::copy_out(a[1], info, sizeof info) ? Sys::ok() : Sys::fail(d::EFAULT_);
  } else return false;
  return true;
}
}  // namespace idroid::bt
