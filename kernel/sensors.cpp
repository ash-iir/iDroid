// SPDX-License-Identifier: GPL-3.0-or-later

#include "sensors.h"

#include <cmath>
#include <ctime>
#include <new>

#include "log.h"
#include "shm.h"

namespace idroid::sensors {
namespace {

struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> net_generation{0};
  Network net{};
  std::atomic<uint32_t> fix_generation{0};
  Fix fix{};
  int64_t fix_at_ms = 0;  // CLOCK_MONOTONIC (the boot clock is shared by every process)
};
Shared* g_shared = nullptr;

int64_t now_ms() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool flag(int32_t v) { return v == 0 || v == 1; }

}  // namespace

void init() { g_shared = new (shm::alloc(sizeof(Shared))) Shared(); }

void report_network(const Network& n) {
  if (!g_shared || !flag(n.connected) || n.transport < kTransportNone || n.transport > kTransportOther ||
      !flag(n.metered) || !flag(n.has_ipv4) || !flag(n.has_ipv6))
    return;
  bool changed;
  {
    shm::Hold hold(g_shared->lock);
    const Network& o = g_shared->net;
    changed = g_shared->net_generation.load(std::memory_order_relaxed) == 0 || o.connected != n.connected ||
              o.transport != n.transport || o.metered != n.metered || o.has_ipv4 != n.has_ipv4 ||
              o.has_ipv6 != n.has_ipv6;
    if (changed) {
      g_shared->net = n;
      g_shared->net_generation.fetch_add(1, std::memory_order_release);
    }
  }
  if (!changed) return;
  shm::futex_wake_all(&g_shared->net_generation);
  logf("ikernel: network: %s (transport %d%s%s%s)", n.connected ? "online" : "offline", n.transport,
       n.has_ipv4 ? ", IPv4" : "", n.has_ipv6 ? ", IPv6" : "", n.metered ? ", metered" : "");
}

void report_location(const Fix& f) {
  if (!g_shared || !std::isfinite(f.latitude) || !std::isfinite(f.longitude) || f.latitude < -90 ||
      f.latitude > 90 || f.longitude < -180 || f.longitude > 180 || !(f.horizontal_accuracy > 0))
    return;
  bool first;
  {
    shm::Hold hold(g_shared->lock);
    first = g_shared->fix_generation.load(std::memory_order_relaxed) == 0;
    g_shared->fix = f;
    g_shared->fix_at_ms = now_ms();
    g_shared->fix_generation.fetch_add(1, std::memory_order_release);
  }
  // (Where the phone is goes to no log: the first fix is only noted.)
  if (first) logf("ikernel: location: first fix (accuracy %.0f m)", f.horizontal_accuracy);
}

bool network(Network* out) {
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  if (g_shared->net_generation.load(std::memory_order_relaxed) == 0) return false;
  *out = g_shared->net;
  return true;
}

uint32_t network_generation() {
  return g_shared ? g_shared->net_generation.load(std::memory_order_acquire) : 0;
}

void wait_network(uint32_t seen, int64_t timeout_ns) {
  if (g_shared) shm::wait(&g_shared->net_generation, seen, timeout_ns);
}

bool location(Fix* out, uint32_t* generation, int64_t* age_ms) {
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  const uint32_t g = g_shared->fix_generation.load(std::memory_order_relaxed);
  if (g == 0) return false;
  *out = g_shared->fix;
  *generation = g;
  *age_ms = now_ms() - g_shared->fix_at_ms;
  return true;
}

}  // namespace idroid::sensors
