// SPDX-License-Identifier: GPL-3.0-or-later

#include "sensors.h"

#include <atomic>
#include <cmath>
#include <ctime>
#include <new>

#include "log.h"
#include "shm.h"

namespace idroid::sensors {
namespace {

struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> fix_generation{0};
  Fix fix{};
  int64_t fix_at_ms = 0;  // CLOCK_MONOTONIC (shared across every guest process)
};
Shared* g_shared = nullptr;

int64_t now_ms() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

void init() { g_shared = new (shm::alloc(sizeof(Shared))) Shared(); }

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
  // Never log coordinates; only note when the first fix arrives.
  if (first) logf("ikernel: location: first fix (accuracy %.0f m)", f.horizontal_accuracy);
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
