// SPDX-License-Identifier: GPL-3.0-or-later

// Where the phone is (Android's LocationManager), sent from the app over the battery link
// (hostlink.h) as a 40-byte 'IDLC' record. ikernel keeps the latest fix in the shared
// arena (like kernel/battery.h) so every guest process sees the same one, and
// guest/location (idroid-location) reads it via sysctl("net.idroid.location") and gives
// it to locationd as a simulated location.
#pragma once
#include <cstdint>

namespace idroid::sensors {

// A location fix, as the battery link carries it after its magic ('IDLC'): 36 bytes.
struct __attribute__((packed)) Fix {
  double latitude, longitude;  // degrees, WGS 84
  float altitude;              // metres above the WGS 84 ellipsoid; NaN: not known
  float horizontal_accuracy;   // metres (68%); > 0
  float vertical_accuracy;     // metres; < 0: not known
  float speed;                 // m/s; < 0: not known
  float course;                // degrees from true north; < 0: not known
};
static_assert(sizeof(Fix) == 36);

// The shared state: made once, before the first fork.
void init();

// Records a fix from the battery link's thread. Invalid fixes are dropped.
void report_location(const Fix& f);

// The last fix, its count and its age; false before the first.
bool location(Fix* out, uint32_t* generation, int64_t* age_ms);

}  // namespace idroid::sensors
