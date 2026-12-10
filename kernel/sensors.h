// SPDX-License-Identifier: GPL-3.0-or-later

// What the host knows that a phone's radios would tell iOS: whether it is online (Android's
// ConnectivityManager) and where it is (Android's LocationManager). Both come from the app
// over the battery link (hostlink.h), as one more 40-byte record type each, and are the
// kernel's, one copy for every process, in the shared arena (like kernel/battery.h).
//
// Network: Network.framework's path (NECP, kernel/bsd_net.cpp) is satisfied while the host is
// online, and a change wakes its NECP descriptors so that it asks again.
// Location: the guest's idroid-location daemon (guest/location) reads the last fix with
// sysctlbyname("net.idroid.location") and gives it to locationd as a simulated location.
#pragma once
#include <cstdint>

namespace idroid::sensors {

// A network report, as the link carries it after its magic ('IDNW'): i32 each.
struct Network {
  int32_t connected;   // 1: the host has a validated default network
  int32_t transport;   // kTransport*
  int32_t metered;     // 1: Android calls it metered
  int32_t has_ipv4;    // 1: it has an IPv4 default route
  int32_t has_ipv6;    // 1: it has an IPv6 default route
  int32_t reserved[4];
};
inline constexpr int32_t kTransportNone = 0, kTransportWifi = 1, kTransportCellular = 2,
                         kTransportEthernet = 3, kTransportOther = 4;

// A location fix, as the link carries it after its magic ('IDLC'): 36 bytes.
struct __attribute__((packed)) Fix {
  double latitude, longitude;  // degrees, WGS 84
  float altitude;              // metres above the WGS 84 ellipsoid; NaN: not known
  float horizontal_accuracy;   // metres (68%); > 0
  float vertical_accuracy;     // metres; < 0: not known
  float speed;                 // m/s; < 0: not known
  float course;                // degrees from true north; < 0: not known
};
static_assert(sizeof(Network) == 36 && sizeof(Fix) == 36);

// The shared state: made once, before the first fork.
void init();

// New reports (the battery link's thread). Invalid ones are dropped.
void report_network(const Network& n);
void report_location(const Fix& f);

// The last network report; false before the first (then the caller asks the host's routes).
bool network(Network* out);
// Counts network reports: bsd_net's watcher waits for it to move.
uint32_t network_generation();
// Waits while the network generation is `seen` (timeout_ns < 0: forever).
void wait_network(uint32_t seen, int64_t timeout_ns);

// The last fix, its count and its age; false before the first.
bool location(Fix* out, uint32_t* generation, int64_t* age_ms);

}  // namespace idroid::sensors
