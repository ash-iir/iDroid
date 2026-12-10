// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "darwin.h"
#include "gen/trap_names.inc"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "proc.h"
#include "sensors.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

struct RouteSocket {
  int guest_fd;
  int write_fd;
};

pthread_mutex_t g_route_lock = PTHREAD_MUTEX_INITIALIZER;
std::vector<RouteSocket> g_route_sockets;

Sys open_route_socket() {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0) return Sys::fail(d::err(errno));
  int write_fd = fcntl(pair[1], F_DUPFD_CLOEXEC, 940);
  close(pair[1]);
  if (write_fd < 0) {
    close(pair[0]);
    return Sys::fail(d::EMFILE_);
  }
  pthread_mutex_lock(&g_route_lock);
  g_route_sockets.push_back(RouteSocket{pair[0], write_fd});
  pthread_mutex_unlock(&g_route_lock);
  return Sys::ok(pair[0]);
}

// Tracks inert PF_SYSTEM control socketpairs so blocking sends cannot hang if their
// unread peer buffer fills.
constexpr int kInertBits = 1024;
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  void write(void* dst, uint32_t* size) {
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout. No Darwin control messages pass to Linux.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
      if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, 28u))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  if (!receive) {
    if (h.control_len) return Sys::fail(d::ENOTSUP_);
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
    return host(sendmsg(fd, &msg, sflags));
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  h.control_len = 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  // PF_ROUTE (AF_ROUTE): loopback-echoing routing socket for configd / mDNSResponder.
  if (domain == 17) return open_route_socket();
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// Listening sockets take connections from inside the device only. The firmware's launchd
// listens for lockdownd (62078) and remote pairing on every interface; on the Android device
// that would put them on its Wi-Fi. Bound to the loopback interface where the host allows it
// (unprivileged since Linux 5.7), so that nothing from outside is even queued; accept_socket
// turns away what arrives where it does not.
Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6) &&
      setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  Sys res = host(listen(fd, backlog));
  if (!res.err) kevent::socket_listening(fd);
  return res;
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  if (dst && (!vm::range_in_guest(len, 4) || !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), 28u))))
    return Sys::fail(d::EFAULT_);
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  // Through the loopback interface everything is the device's own, whatever address it used.
  char dev[16] = {};
  socklen_t dev_len = sizeof dev;
  bool local = !getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) && !strcmp(dev, "lo");
  if (!local && !loopback(peer.storage)) {
    close(conn);
    return Sys::fail(d::err(ECONNABORTED));
  }
  set_inert_ctl(conn, false);
  kevent::socket_connecting(conn);
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  if (dst) peer.write(gp<void>(dst), gp<uint32_t>(len));
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  return result;
}

Sys advisory_option(const uint64_t* a, bool get) {
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return Sys::ok();
  }
  if (a[3] && a[4]) {
    if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
    uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
    if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
    if (n) {
      memobj::prepare_write(a[3], n);
      memset(gp<void>(a[3]), 0, n);
    }
  }
  return Sys::ok();
}

#ifndef TCP_NOTSENT_LOWAT
#define TCP_NOTSENT_LOWAT 25
#endif

uint8_t darwin_tcp_state(uint8_t linux_state) {
  switch (linux_state) {
    case TCP_ESTABLISHED: return 4;
    case TCP_SYN_SENT: return 2;
    case TCP_SYN_RECV: return 3;
    case TCP_FIN_WAIT1: return 6;
    case TCP_FIN_WAIT2: return 9;
    case TCP_TIME_WAIT: return 10;
    case TCP_CLOSE: return 0;
    case TCP_CLOSE_WAIT: return 5;
    case TCP_LAST_ACK: return 8;
    case TCP_LISTEN: return 1;
    case TCP_CLOSING: return 7;
    default: return 0;
  }
}

Sys tcp_connection_info(int fd, const uint64_t* a) {
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  struct tcp_info ti{};
  socklen_t tilen = sizeof ti;
  if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &tilen) < 0) return Sys::fail(d::err(errno));
  struct DarwinTcpConnectionInfo {
    uint8_t tcpi_state;
    uint8_t tcpi_snd_wscale;
    uint8_t tcpi_rcv_wscale;
    uint8_t pad1;
    uint32_t tcpi_options;
    uint32_t tcpi_flags;
    uint32_t tcpi_rto;
    uint32_t tcpi_maxseg;
    uint32_t tcpi_snd_ssthresh;
    uint32_t tcpi_snd_cwnd;
    uint32_t tcpi_snd_wnd;
    uint32_t tcpi_snd_sbbytes;
    uint32_t tcpi_rcv_wnd;
    uint32_t tcpi_rttcur;
    uint32_t tcpi_srtt;
    uint32_t tcpi_rttvar;
    uint32_t tcpi_tfo_flags;
    uint64_t tcpi_txbytes;
    uint64_t tcpi_txretransmitbytes;
    uint64_t tcpi_rxbytes;
    uint64_t tcpi_rxoutoforderbytes;
    uint64_t tcpi_txretransmitpackets;
    uint64_t pad2;
  } info{};
  static_assert(sizeof(DarwinTcpConnectionInfo) == 104);
  info.tcpi_state = darwin_tcp_state(ti.tcpi_state);
  info.tcpi_snd_wscale = ti.tcpi_snd_wscale;
  info.tcpi_rcv_wscale = ti.tcpi_rcv_wscale;
  info.tcpi_rto = ti.tcpi_rto / 1000;
  info.tcpi_maxseg = ti.tcpi_snd_mss;
  info.tcpi_snd_ssthresh = ti.tcpi_snd_ssthresh;
  info.tcpi_snd_cwnd = ti.tcpi_snd_cwnd;
  info.tcpi_rttcur = ti.tcpi_rtt / 1000;
  info.tcpi_srtt = ti.tcpi_rtt / 1000;
  info.tcpi_rttvar = ti.tcpi_rttvar / 1000;
  socklen_t n = std::min<socklen_t>(*len, sizeof info);
  if (n) {
    memobj::prepare_write(a[3], n);
    memcpy(gp<void>(a[3]), &info, n);
  }
  *len = n;
  return Sys::ok();
}

// Darwin IPPROTO_TCP TCP_INFO (0x200, XNU bsd/netinet/tcp_private.h struct tcp_info).
Sys tcp_info_option(int fd, const uint64_t* a) {
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  struct tcp_info ti{};
  socklen_t tilen = sizeof ti;
  if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &tilen) < 0) return Sys::fail(d::err(errno));
  struct DarwinTcpInfo {
    uint8_t tcpi_state;
    uint8_t tcpi_options;
    uint8_t tcpi_snd_wscale;
    uint8_t tcpi_rcv_wscale;
    uint32_t tcpi_flags;
    uint32_t tcpi_rto;
    uint32_t tcpi_snd_mss;
    uint32_t tcpi_rcv_mss;
    uint32_t tcpi_rttcur;
    uint32_t tcpi_srtt;
    uint32_t tcpi_rttvar;
    uint32_t tcpi_rttbest;
    uint32_t tcpi_snd_ssthresh;
    uint32_t tcpi_snd_cwnd;
    uint32_t tcpi_rcv_space;
    uint32_t tcpi_snd_wnd;
    uint32_t tcpi_snd_nxt;
    uint32_t tcpi_rcv_nxt;
    int32_t tcpi_last_outif;
    uint32_t tcpi_snd_sbbytes;
    uint64_t tcpi_txpackets;
    uint64_t tcpi_txbytes;
    uint64_t tcpi_txretransmitbytes;
    uint64_t tcpi_txunacked;
    uint64_t tcpi_rxpackets;
    uint64_t tcpi_rxbytes;
    uint64_t tcpi_rxduplicatebytes;
    uint64_t tcpi_rxoutoforderbytes;
    uint64_t tcpi_snd_bw;
    uint8_t tcpi_synrexmits;
    uint8_t tcpi_unused1;
    uint16_t tcpi_unused2;
    uint32_t pad_cell;
    uint64_t tcpi_cell_rxpackets;
    uint64_t tcpi_cell_rxbytes;
    uint64_t tcpi_cell_txpackets;
    uint64_t tcpi_cell_txbytes;
    uint64_t tcpi_wifi_rxpackets;
    uint64_t tcpi_wifi_rxbytes;
    uint64_t tcpi_wifi_txpackets;
    uint64_t tcpi_wifi_txbytes;
    uint64_t tcpi_wired_rxpackets;
    uint64_t tcpi_wired_rxbytes;
    uint64_t tcpi_wired_txpackets;
    uint64_t tcpi_wired_txbytes;
    uint32_t tcpi_connstatus;
    uint16_t tcpi_tfo_bits;
    uint16_t tcpi_ecn_if_bits;
    uint32_t tcpi_ecn_recv_ce;
    uint32_t tcpi_ecn_recv_cwr;
    uint32_t tcpi_rcvoopack;
    uint32_t tcpi_pawsdrop;
    uint32_t tcpi_sack_recovery_episode;
    uint32_t tcpi_reordered_pkts;
    uint32_t tcpi_dsack_sent;
    uint32_t tcpi_dsack_recvd;
    uint32_t tcpi_flowhash;
    uint32_t pad_txretrans;
    uint64_t tcpi_txretransmitpackets;
    uint32_t tcpi_rcv_srtt;
    uint32_t tcpi_client_accecn_state;
    uint32_t tcpi_server_accecn_state;
    uint32_t pad_ecn;
    uint64_t tcpi_ecn_capable_packets_sent;
    uint64_t tcpi_ecn_capable_packets_acked;
    uint64_t tcpi_ecn_capable_packets_marked;
    uint64_t tcpi_ecn_capable_packets_lost;
    uint64_t tcpi_received_ce_packets;
    uint64_t tcpi_received_ect0_bytes;
    uint64_t tcpi_received_ect1_bytes;
    uint64_t tcpi_received_ce_bytes;
    uint64_t tcpi_delivered_ect0_bytes;
    uint64_t tcpi_delivered_ect1_bytes;
    uint64_t tcpi_delivered_ce_bytes;
    uint64_t tcpi_flow_control_total_time;
    uint64_t tcpi_rcvwnd_limited_total_time;
    uint64_t tcpi_pacing_rate;
    uint64_t tcpi_max_pacing_rate;
  } info{};
  static_assert(sizeof(DarwinTcpInfo) == 440);
  info.tcpi_state = darwin_tcp_state(ti.tcpi_state);
  info.tcpi_snd_wscale = ti.tcpi_snd_wscale;
  info.tcpi_rcv_wscale = ti.tcpi_rcv_wscale;
  info.tcpi_rto = ti.tcpi_rto / 1000;
  info.tcpi_snd_mss = ti.tcpi_snd_mss;
  info.tcpi_rcv_mss = ti.tcpi_rcv_mss;
  info.tcpi_rttcur = ti.tcpi_rtt / 1000;
  info.tcpi_srtt = ti.tcpi_rtt / 1000;
  info.tcpi_rttvar = ti.tcpi_rttvar / 1000;
  info.tcpi_rttbest = ti.tcpi_min_rtt / 1000;
  info.tcpi_snd_ssthresh = ti.tcpi_snd_ssthresh;
  info.tcpi_snd_cwnd = ti.tcpi_snd_cwnd;
  info.tcpi_last_outif = kInterfaceIndex;
  info.tcpi_ecn_if_bits = (1u << 7) | (1u << 9);  // tcpi_if_wifi | tcpi_if_wifi_infra
  socklen_t n = std::min<socklen_t>(*len, sizeof info);
  if (n) {
    memobj::prepare_write(a[3], n);
    memcpy(gp<void>(a[3]), &info, n);
  }
  memobj::prepare_write(a[4], sizeof *len);
  *len = n;
  return Sys::ok();
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  const int raw_level = static_cast<int>(a[1]), raw_opt = static_cast<int>(a[2]);
  int level = raw_level, opt = raw_opt;
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    return advisory_option(a, get);
  }
  if (domain != AF_INET && domain != AF_INET6) {
    // Local socket pairs and inert control sockets have advisory options.
    return advisory_option(a, get);
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool nosigpipe = false;
  bool nread = false;
  bool is_timeval = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x80:
      case 0x1080: opt = SO_LINGER; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1004: opt = SO_RCVLOWAT; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1020:
        if (!get) {
          ILOG(kMissing, "setsockopt fd %d level %#x opt %#x", fd, raw_level, raw_opt);
          return Sys::fail(d::ENOPROTOOPT_);
        }
        nread = true;
        break;
      case 0x1022:
        if (!get) return Sys::ok();  // send uses MSG_NOSIGNAL
        nosigpipe = true;
        break;
      case 0x0001:  // SO_DEBUG
      case 0x0010:  // SO_DONTROUTE
      case 0x0400:  // SO_TIMESTAMP
      case 0x0800:  // SO_TIMESTAMP_MONOTONIC
      case 0x1003:  // SO_SNDLOWAT
      case 0x1021:  // SO_NKE
      case 0x1023:  // SO_NOADDRERR
      case 0x1024:  // SO_NWRITE
      case 0x1025:   // SO_REUSESHAREUID
      case 0x1026:   // SO_NOTIFYCONFLICT
      case 0x1081:   // SO_RESTRICTIONS
      case 0x1082:   // SO_RANDOMPORT
      case 0x1083:   // SO_NP_EXTENSIONS
      case 0x1085:   // SO_EXECPATH
      case 0x1086:   // SO_TRAFFIC_CLASS
      case 0x1087:   // SO_RECV_TRAFFIC_CLASS
      case 0x1090:   // SO_PRIVILEGED_TRAFFIC_CLASS
      case 0x1104:   // SO_RECV_ANYIF
      case 0x1105:   // SO_TRAFFIC_MGT_BACKGROUND
      case 0x1106:   // SO_FLOW_DIVERT_TOKEN
      case 0x1107:   // SO_DELEGATED
      case 0x1108:   // SO_DELEGATED_UUID
      case 0x1109:   // SO_NECP_ATTRIBUTES
      case 0x1110:   // SO_CFIL_SOCK_ID
      case 0x1111:   // SO_NECP_CLIENTUUID
      case 0x1112:   // SO_NUMRCVPKT
      case 0x1113:   // SO_NECP_LISTENUUID
      case 0x1114:   // SO_EXTENDED_BK_IDLE
      case 0x1115:   // SO_NETSVC_MARKING_LEVEL
      case 0x1116:   // SO_NET_SERVICE_TYPE
      case 0x1118:   // SO_INTCOPROC_ALLOW
      case 0x1119:   // SO_MARK_WAKE_PKT
      case 0x1120:   // SO_RECV_WAKE_PKT
      case 0x1121:   // SO_TRAFFIC_CLASS_STATS
      case 0x1122:   // SO_POLICY_FAIL_MSG
      case 0x1123:
      case 0x1124:
      case 0x1125:
      case 0x1126:
      case 0x1130:   // SO_FALLBACK_MODE
      case 0x1132:   // SO_MARK_CELLFALLBACK_UUID
      case 0x1133:   // SO_APPLICATION_ID
      case 0x1135:   // SO_MARK_DOMAIN_INFO_SILENT
      case 0x1136:   // SO_MAX_PACING_RATE
      case 0x1137:   // SO_CONNECTION_IDLE
      case 0x10000:  // SO_NOWAKEFROMSLEEP
      case 0x20000:  // SO_NOAPNFALLBK
        return advisory_option(a, get);
      default:
        ILOG(kMissing, "%s fd %d level %#x opt %#x", get ? "getsockopt" : "setsockopt", fd, raw_level, raw_opt);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP) {
    switch (opt) {
      case 1: opt = IP_OPTIONS; break;
      case 2: opt = IP_HDRINCL; break;
      case 3: opt = IP_TOS; break;
      case 4: opt = IP_TTL; break;
      case 20:  // IP_RECVIF
      case 21:  // IP_RECVDSTADDR
      case 24:  // IP_RECVTTL
      case 25:  // IP_BOUND_IF
      case 26:  // IP_PKTINFO / IP_RECVPKTINFO
      case 27:  // IP_RECVTOS
      case 28:  // IP_DONTFRAG
      case 36:  // IP_TRAFFIC_CLASS
        return advisory_option(a, get);
      case kIpOutIf:
        if (!out_if) {
          ILOG(kMissing, "setsockopt fd %d level %#x opt %#x", fd, raw_level, raw_opt);
          return Sys::fail(d::ENOPROTOOPT_);
        }
        break;
      default:
        ILOG(kMissing, "%s fd %d level %#x opt %#x", get ? "getsockopt" : "setsockopt", fd, raw_level, raw_opt);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IPV6) {
    switch (opt) {
      case 4: opt = IPV6_UNICAST_HOPS; break;
      case 27: opt = IPV6_V6ONLY; break;
      case 36: opt = IPV6_TCLASS; break;
      case 35:   // IPV6_RECVTCLASS
      case 37:   // IPV6_RECVHOPLIMIT
      case 61:   // IPV6_RECVPKTINFO
      case 62:   // IPV6_DONTFRAG
      case 63:   // IPV6_PREFER_TEMPADDR
      case 125:  // IPV6_BOUND_IF
        return advisory_option(a, get);
      default:
        ILOG(kMissing, "%s fd %d level %#x opt %#x", get ? "getsockopt" : "setsockopt", fd, raw_level, raw_opt);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_TCP) {
    switch (opt) {
      case 1: opt = TCP_NODELAY; break;
      case 2: opt = TCP_MAXSEG; break;
      case 0x10: opt = TCP_KEEPIDLE; break;
      case 0x101: opt = TCP_KEEPINTVL; break;
      case 0x102: opt = TCP_KEEPCNT; break;
      case 0x201: opt = TCP_NOTSENT_LOWAT; break;
      case 0x106:  // TCP_CONNECTION_INFO
        if (!get) return Sys::ok();
        return tcp_connection_info(fd, a);
      case 0x200:  // TCP_INFO
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        return tcp_info_option(fd, a);
      case 0x20:   // TCP_CONNECTIONTIMEOUT
      case 0x80:   // TCP_RXT_CONNDROPTIME
      case 0x103:  // TCP_SENDMOREACKS
      case 0x104:  // TCP_ENABLE_ECN
      case 0x105:  // TCP_FASTOPEN
      case 0x109:  // TCP_ECN_MODE
      case 0x202:  // TCP_ADAPTIVE_READ_TIMEOUT
      case 0x203:  // TCP_ADAPTIVE_WRITE_TIMEOUT
        return advisory_option(a, get);
      default:
        ILOG(kMissing, "%s fd %d level %#x opt %#x", get ? "getsockopt" : "setsockopt", fd, raw_level, raw_opt);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_UDP && (opt == 1 || opt == 2)) {  // UDP_NOCKSUM, UDP_KEEPALIVE_OFFLOAD
    return advisory_option(a, get);
  } else {
    ILOG(kMissing, "%s fd %d level %#x opt %#x", get ? "getsockopt" : "setsockopt", fd, raw_level, raw_opt);
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (out_if || nosigpipe || nread || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (nosigpipe) {
      value = 1;
    } else if (nread) {
      if (ioctl(fd, FIONREAD, &value) < 0) return Sys::fail(d::err(errno));
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// A UDP connect selects a route without sending any packets, also revealing the active source IPv4.
bool probe_host_ipv4(uint32_t* addr_be) {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  if (ok && addr_be) {
    sockaddr_in local{};
    socklen_t len = sizeof local;
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0 && local.sin_family == AF_INET)
      *addr_be = local.sin_addr.s_addr;
    else
      *addr_be = 0;
  }
  close(fd);
  return ok;
}

bool ipv4_route() { return probe_host_ipv4(nullptr); }

// Whether the guest is online: what the app says of Android's default network (the battery
// link, kernel/sensors.h) where it has said, else whether the host has an IPv4 route. A
// network the app calls connected without an IPv4 route of its own (an IPv6-only carrier,
// whose CLAT gives IPv4 sockets a way out on a stacked link) counts where the host's route
// check says IPv4 goes out.
bool online() {
  sensors::Network n;
  if (sensors::network(&n)) return n.connected && (n.has_ipv4 || ipv4_route());
  return ipv4_route();
}

// ---- NECP descriptors that wake on a network change ----
//
// Network.framework waits for its NECP descriptor to be readable, then copies its clients'
// results again (COPY_UPDATED_RESULT). Every NECP descriptor of a process is a duplicate of
// one eventfd of the process's own, kept above the guest's descriptors; a thread waits for
// the network report to change and makes it readable, so a path that began unsatisfied (iOS
// booted before Android's network was up, or a phone that went offline and back) is asked
// again instead of staying so. The copy that follows takes the event back; so does the thread
// a second later, so that a client that never copies cannot keep the descriptor readable.
std::mutex g_necp_lock;
int g_necp_event = -1;   // (not close-on-exec: exec keeps this process and its threads)
pid_t g_necp_pid = 0;    // the process that made it (a fork's child makes its own)

void necp_drain() {
  std::lock_guard<std::mutex> hold(g_necp_lock);
  if (g_necp_event < 0 || g_necp_pid != getpid()) return;
  uint64_t v;
  while (read(g_necp_event, &v, sizeof v) == static_cast<ssize_t>(sizeof v)) {}
}

void* necp_watch_main(void*) {
  uint32_t seen = sensors::network_generation();
  const pid_t self = getpid();
  while (true) {
    sensors::wait_network(seen, -1);
    const uint32_t now = sensors::network_generation();
    if (now == seen) continue;
    seen = now;
    {
      std::lock_guard<std::mutex> hold(g_necp_lock);
      if (g_necp_pid != self) return nullptr;
      uint64_t one = 1;
      if (write(g_necp_event, &one, sizeof one) < 0) {}
    }
    usleep(1000 * 1000);
    necp_drain();
  }
}

// A new NECP descriptor: a duplicate of the process's event.
Sys necp_open() {
  std::lock_guard<std::mutex> hold(g_necp_lock);
  if (g_necp_event < 0 || g_necp_pid != getpid()) {
    int e = eventfd(0, EFD_NONBLOCK);
    int high = e < 0 ? -1 : fcntl(e, F_DUPFD, 900);
    if (e >= 0) close(e);
    if (high < 0) return host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));  // as before: never wakes
    g_necp_event = high;
    g_necp_pid = getpid();
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (create_host_thread(&t, &attr, necp_watch_main, nullptr) != 0)
      ILOG(kMissing, "necp: no thread to watch the network");
    pthread_attr_destroy(&attr);
  }
  return host(fcntl(g_necp_event, F_DUPFD_CLOEXEC, 0));
}

Sys necp_action(const uint64_t* a) {
  if (fcntl(static_cast<int>(a[0]), F_GETFD) < 0) return Sys::fail(d::EBADF_);
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE (XNU bsd/net/necp.h struct necp_interface_details, 108 bytes)
    struct Interface {
      char name[16];
      uint32_t index, generation, type, delegate, flags, mtu;
      uint8_t ipv4_signature[20];
      uint8_t ipv4_signature_len;
      uint8_t ipv6_signature[20];
      uint8_t ipv6_signature_len;
      uint16_t pad0;
      uint32_t ipv4_netmask;
      uint32_t ipv4_broadcast;
      uint32_t tso_max_segment_size_v4;
      uint32_t tso_max_segment_size_v6;
      uint32_t hwcsum_flags;
      uint8_t radio_type;
      uint8_t radio_channel;
      uint8_t l4s_mode;
      uint8_t pad1;
    };
    static_assert(sizeof(Interface) == 108);
    if (a[3] != 4 || size < 40) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, sizeof req_index);
    Interface iface{};
    // en0 is a Wi-Fi network (functional type IFRTYPE_FUNCTIONAL_WIFI_INFRA, 3), whatever
    // Android's network is: an iPhone's one infrastructure interface, never expensive or
    // constrained, so no app holds back or asks for cellular data it cannot have (no
    // CommCenter here). Flags: SUPPORTS_MULTICAST | HAS_DNS [| HAS_NETMASK | HAS_BROADCAST | IPV4_ROUTABLE].
    if (req_index == kInterfaceIndex) {
      memcpy(iface.name, "en0", 4);
      iface.index = kInterfaceIndex;
      iface.generation = 1;
      iface.type = 3;
      iface.mtu = 1500;
      iface.flags = 0x0200u | 0x0400u;  // SUPPORTS_MULTICAST | HAS_DNS
      uint32_t ip = 0;
      if (online()) {
        iface.flags |= 0x1000u;  // IPV4_ROUTABLE
        if (probe_host_ipv4(&ip) && ip != 0) {
          uint32_t mask = htonl(0xffffff00u);
          iface.flags |= 0x0080u | 0x0100u;  // HAS_NETMASK | HAS_BROADCAST
          iface.ipv4_netmask = mask;
          iface.ipv4_broadcast = ip | ~mask;
        }
      }
    } else if (req_index == 1) {
      memcpy(iface.name, "lo0", 4);
      iface.index = 1;
      iface.generation = 1;
      iface.type = 1;
      iface.flags = 0x0200u;  // SUPPORTS_MULTICAST
      iface.mtu = 16384;
    } else {
      return Sys::fail(d::ENOENT_);
    }
    memset(buf, 0, size);
    memcpy(buf, &iface, std::min(size, sizeof iface));
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1:  // ADD
      if (!fill_random(id, 16)) return Sys::fail(d::EIO_);
      id[9] &= ~1;
      return Sys::ok();
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      if (a[1] != 4) necp_drain();  // the update the descriptor woke for is taken
      // NECP results use packed TLVs with a one-byte type and a native 32-bit length:
      // FLAGS (SATISFIED | HAS_IPV4 | ALLOW_QOS_MARKING | IS_GLOBAL_INTERNET while online),
      // POLICY_RESULT (PASS), INTERFACE_INDEX,
      // EFFECTIVE_MTU and, while online, INTERFACE (generation, index) as XNU writes for the
      // interface a path goes over: Network.framework's path lists its interfaces from it
      // (nw_path_uses_interface_type, an interface type of Wi-Fi), where without it a
      // satisfied path had no interface and code that asks for Wi-Fi or cellular saw neither.
      struct __attribute__((packed)) Field { uint8_t type; uint32_t length, value; };
      struct __attribute__((packed)) InterfaceField { uint8_t type; uint32_t length, generation, index; };
      const bool up = online();
      Field result[] = {{7, 4, up ? 0x101024u : 0u}, {2, 4, 1}, {5, 4, kInterfaceIndex}, {10, 4, 1500}};
      InterfaceField iface = {8, 8, 1, kInterfaceIndex};
      const size_t total = sizeof result + (up ? sizeof iface : 0);
      if (size < total) return Sys::fail(d::ERANGE_);
      memcpy(buf, result, sizeof result);
      if (up) memcpy(buf + sizeof result, &iface, sizeof iface);
      return Sys::ok(total);
    }
    case 17:  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      if (!fill_random(buf + 16, 16)) return Sys::fail(d::EIO_);
      buf[25] |= 1;
      return Sys::ok();
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

void net_fd_closed(int fd) {
  set_inert_ctl(fd, false);
  pthread_mutex_lock(&g_route_lock);
  std::erase_if(g_route_sockets, [&](const RouteSocket& s) {
    if (s.guest_fd != fd) return false;
    close(s.write_fd);
    return true;
  });
  pthread_mutex_unlock(&g_route_lock);
}

void net_before_fork() { pthread_mutex_lock(&g_route_lock); }

void net_after_fork(bool child) {
  if (child) {
    for (const auto& s : g_route_sockets) close(s.write_fd);
    g_route_sockets.clear();
  }
  pthread_mutex_unlock(&g_route_lock);
}

struct NetIfInfo {
  bool up;
  bool active;
  uint32_t ipv4_addr;  // network byte order
  uint32_t ipv4_mask;  // network byte order
};

NetIfInfo net_if_info() {
  NetIfInfo info{};
  info.up = online();
  if (!info.up) return info;
  uint32_t addr = 0;
  if (probe_host_ipv4(&addr) && addr != 0) {
    info.active = true;
    info.ipv4_addr = addr;
    info.ipv4_mask = htonl(0xffffff00u);
  }
  return info;
}

bool net_route_write(int fd, uint64_t buf, size_t len, Sys* out) {
  int write_fd = -1;
  pthread_mutex_lock(&g_route_lock);
  for (const auto& s : g_route_sockets) {
    if (s.guest_fd == fd) {
      write_fd = s.write_fd;
      break;
    }
  }
  pthread_mutex_unlock(&g_route_lock);
  if (write_fd < 0) return false;
  if (len == 0) {
    *out = Sys::ok(0);
    return true;
  }
  if (!buf || !vm::range_in_guest(buf, len)) {
    *out = Sys::fail(d::EFAULT_);
    return true;
  }
  std::vector<uint8_t> pkt(len);
  memcpy(pkt.data(), gp<void>(buf), len);
  if (len >= 24) {
    // rt_msghdr: rtm_flags at +8, rtm_pid at +16, rtm_errno at +24 (when len >= 28).
    int32_t flags = 0;
    memcpy(&flags, pkt.data() + 8, 4);
    flags |= 0x40;  // RTF_DONE
    memcpy(pkt.data() + 8, &flags, 4);
    int32_t pid = proc::self_pid();
    memcpy(pkt.data() + 16, &pid, 4);
    if (len >= 28) {
      int32_t zero = 0;
      memcpy(pkt.data() + 24, &zero, 4);
    }
  }
  send(write_fd, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
  *out = Sys::ok(len);
  return true;
}

bool net_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out) {
  if (cmd == 0xc0407398u) {  // SIOCGCONNINFO64 (struct so_cinforeq64, 64 bytes)
    if (!arg || !vm::range_in_guest(arg, 64)) { *out = Sys::fail(d::EFAULT_); return true; }
    struct DarwinSoCinfoReq64 {
      uint32_t scir_cid;
      uint32_t scir_flags;
      uint32_t scir_ifindex;
      int32_t scir_error;
      uint64_t scir_src;
      uint32_t scir_src_len;
      uint32_t pad0;
      uint64_t scir_dst;
      uint32_t scir_dst_len;
      uint32_t scir_aux_type;
      uint64_t scir_aux_data;
      uint32_t scir_aux_len;
      uint32_t pad1;
    } req{};
    static_assert(sizeof(DarwinSoCinfoReq64) == 64);
    memcpy(&req, gp<void>(arg), sizeof req);
    Address src, dst;
    bool has_src = getsockname(fd, src.ptr(), &src.len) == 0 &&
                   (src.storage.ss_family == AF_INET || src.storage.ss_family == AF_INET6);
    bool has_dst = getpeername(fd, dst.ptr(), &dst.len) == 0 &&
                   (dst.storage.ss_family == AF_INET || dst.storage.ss_family == AF_INET6);
    if (!has_src && errno == EBADF) { *out = Sys::fail(d::EBADF_); return true; }
    req.scir_flags = has_dst ? (0x2u | 0x80u) : 0u;  // CIF_CONNECTED | CIF_PREFERRED
    req.scir_ifindex = has_dst ? (loopback(dst.storage) ? 1u : kInterfaceIndex) : 0u;
    int so_err = 0;
    socklen_t elen = sizeof so_err;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) == 0 && so_err)
      req.scir_error = d::err(so_err);
    else
      req.scir_error = 0;
    auto copy_addr = [&](Address& addr, bool have, uint64_t ptr, uint32_t* lenp) -> bool {
      if (!have) { *lenp = 0; return true; }
      if (!ptr || !*lenp) { *lenp = addr.len; return true; }
      uint32_t copy_len = std::min(*lenp, addr.len);
      if (!vm::range_in_guest(ptr, copy_len)) return false;
      memobj::prepare_write(ptr, copy_len);
      uint32_t out_len = *lenp;
      addr.write(gp<void>(ptr), &out_len);
      *lenp = out_len;
      return true;
    };
    if (!copy_addr(src, has_src, req.scir_src, &req.scir_src_len) ||
        !copy_addr(dst, has_dst, req.scir_dst, &req.scir_dst_len)) {
      *out = Sys::fail(d::EFAULT_);
      return true;
    }
    req.scir_aux_len = 0;
    memobj::prepare_write(arg, sizeof req);
    memcpy(gp<void>(arg), &req, sizeof req);
    *out = Sys::ok();
    return true;
  }
  if ((cmd & 0xff00u) != ('i' << 8)) return false;
  const NetIfInfo info = net_if_info();

  switch (cmd) {
    case 0xc0206911u: {  // SIOCGIFFLAGS
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      int16_t flags = 0;
      if (!strcmp(ifn, "en0"))
        flags = static_cast<int16_t>(info.up ? 0x8863 : 0x8822);  // UP|BROADCAST|RUNNING|SIMPLEX|MULTICAST
      else if (!strcmp(ifn, "lo0"))
        flags = static_cast<int16_t>(0x8049);  // UP|LOOPBACK|RUNNING|MULTICAST
      else { *out = Sys::fail(d::ENXIO_); return true; }
      memobj::prepare_write(arg + 16, sizeof flags);
      memcpy(gp<uint8_t>(arg) + 16, &flags, sizeof flags);
      *out = Sys::ok();
      return true;
    }
    case 0x80206910u:  // SIOCSIFFLAGS
    case 0x80206919u:  // SIOCDIFADDR
    case 0x8040691au:  // SIOCAIFADDR
    case 0x8080691au:  // SIOCAIFADDR_IN6
      *out = Sys::ok();
      return true;
    case 0xc0206921u:  // SIOCGIFADDR
    case 0xc0206922u:  // SIOCGIFDSTADDR
    case 0xc0206923u:  // SIOCGIFBRDADDR
    case 0xc0206925u: {  // SIOCGIFNETMASK
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      uint32_t ip = 0, mask = 0;
      if (!strcmp(ifn, "lo0")) {
        ip = htonl(0x7f000001u);
        mask = htonl(0xff000000u);
      } else if (!strcmp(ifn, "en0")) {
        if (!info.active || !info.ipv4_addr) { *out = Sys::fail(d::EADDRNOTAVAIL_); return true; }
        ip = info.ipv4_addr;
        mask = info.ipv4_mask;
      } else {
        *out = Sys::fail(d::ENXIO_);
        return true;
      }
      uint32_t val = (cmd == 0xc0206925u) ? mask : (cmd == 0xc0206923u) ? (ip | ~mask) : ip;
      uint8_t sa[16] = {};
      sa[0] = 16;  // sin_len
      sa[1] = 2;   // AF_INET
      memcpy(sa + 4, &val, 4);
      memobj::prepare_write(arg + 16, sizeof sa);
      memcpy(gp<uint8_t>(arg) + 16, sa, sizeof sa);
      *out = Sys::ok();
      return true;
    }
    case 0xc0206933u: {  // SIOCGIFMTU
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      int32_t mtu = !strcmp(ifn, "lo0") ? 16384 : !strcmp(ifn, "en0") ? 1500 : 0;
      if (!mtu) { *out = Sys::fail(d::ENXIO_); return true; }
      memobj::prepare_write(arg + 16, sizeof mtu);
      memcpy(gp<uint8_t>(arg) + 16, &mtu, sizeof mtu);
      *out = Sys::ok();
      return true;
    }
    case 0xc0206944u: {  // SIOCGIFDEVMTU
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      int32_t mtu = !strcmp(ifn, "lo0") ? 16384 : !strcmp(ifn, "en0") ? 1500 : 0;
      if (!mtu) { *out = Sys::fail(d::ENXIO_); return true; }
      int32_t devmtu[3] = {mtu, 68, mtu};
      memobj::prepare_write(arg + 16, sizeof devmtu);
      memcpy(gp<uint8_t>(arg) + 16, devmtu, sizeof devmtu);
      *out = Sys::ok();
      return true;
    }
    case 0xc020695bu: {  // SIOCGIFCAP
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      int32_t caps[2] = {0, 0};
      memobj::prepare_write(arg + 16, sizeof caps);
      memcpy(gp<uint8_t>(arg) + 16, caps, sizeof caps);
      *out = Sys::ok();
      return true;
    }
    case 0xc020698eu: {  // SIOCGIFEFLAGS (uint64_t ifr_eflags)
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      uint64_t ef = 0;
      memobj::prepare_write(arg + 16, sizeof ef);
      memcpy(gp<uint8_t>(arg) + 16, &ef, sizeof ef);
      *out = Sys::ok();
      return true;
    }
    case 0xc02069b5u:    // SIOCSQOSMARKINGENABLED
    case 0xc02069cdu:    // SIOCSIFCONSTRAINED
    case 0xc0206950u:    // SIOCPROTOATTACH
    case 0xc0206926u:    // SIOCAUTOADDR
    case 0xc0206928u: {  // SIOCARPIPLL
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      *out = Sys::ok();
      return true;
    }
    case 0xc0186955u: {  // SIOCSDEFIFACE_IN6_64 (struct in6_ndifreq_64, 24 bytes)
      if (!arg || !vm::range_in_guest(arg, 24)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      *out = Sys::ok();
      return true;
    }
    case 0xc080696eu:    // SIOCPROTOATTACH_IN6_64 (struct in6_aliasreq_64, 128 bytes)
    case 0xc0806982u: {  // SIOCLL_START_64 (struct in6_aliasreq_64, 128 bytes)
      if (!arg || !vm::range_in_guest(arg, 128)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      *out = Sys::ok();
      return true;
    }
    case 0xc020698au: {  // SIOCGIFLINKQUALITYMETRIC (int32_t ifr_link_quality_metric)
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      int32_t lqm = (!strcmp(ifn, "lo0") || info.up) ? 100 : -2;  // IFNET_LQM_THRESH_GOOD / OFF
      memobj::prepare_write(arg + 16, sizeof lqm);
      memcpy(gp<uint8_t>(arg) + 16, &lqm, sizeof lqm);
      *out = Sys::ok();
      return true;
    }
    case 0xc030694cu: {  // SIOCGIFINFO_IN6 (struct in6_ondireq, 48 bytes)
      if (!arg || !vm::range_in_guest(arg, 48)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      struct DarwinIn6Ndi {
        uint32_t linkmtu, maxmtu, basereachable, reachable, retrans, flags;
        int32_t recalctm;
        uint8_t chlim, receivedra, collision_count, pad;
      } ndi{};
      static_assert(sizeof(DarwinIn6Ndi) == 32);
      uint32_t mtu = !strcmp(ifn, "lo0") ? 16384u : 1500u;
      ndi.linkmtu = mtu;
      ndi.maxmtu = mtu;
      ndi.basereachable = 30000u;
      ndi.reachable = 30000u;
      ndi.retrans = 1000u;
      ndi.flags = 1u;  // ND6_IFF_PERFORMNUD
      ndi.chlim = 64;
      memobj::prepare_write(arg + 16, sizeof ndi);
      memcpy(gp<uint8_t>(arg) + 16, &ndi, sizeof ndi);
      *out = Sys::ok();
      return true;
    }
    case 0xc02069d9u: {  // SIOCGIFGENERATIONID (uint64_t ifr_creation_generation_id)
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      uint64_t gen = 1;
      memobj::prepare_write(arg + 16, sizeof gen);
      memcpy(gp<uint8_t>(arg) + 16, &gen, sizeof gen);
      *out = Sys::ok();
      return true;
    }
    case 0xc02069a0u: {  // SIOCGIFEXPENSIVE (uint32_t ifr_expensive = 0)
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") && strcmp(ifn, "lo0")) { *out = Sys::fail(d::ENXIO_); return true; }
      uint32_t exp = 0;
      memobj::prepare_write(arg + 16, sizeof exp);
      memcpy(gp<uint8_t>(arg) + 16, &exp, sizeof exp);
      *out = Sys::ok();
      return true;
    }
    case 0xc020699fu: {  // SIOCGIFTYPE: {ift_type, ift_family, ift_subfamily}
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      uint32_t t[3] = {};
      if (!strcmp(ifn, "en0")) {
        t[0] = 6u;  // IFT_ETHER
        t[1] = 2u;  // IFRTYPE_FAMILY_ETHERNET
        t[2] = 3u;  // IFRTYPE_SUBFAMILY_WIFI
      } else if (!strcmp(ifn, "lo0")) {
        t[0] = 24u;  // IFT_LOOP
        t[1] = 1u;   // IFRTYPE_FAMILY_LOOPBACK
        t[2] = 0u;   // IFRTYPE_SUBFAMILY_ANY
      } else {
        *out = Sys::fail(d::ENXIO_);
        return true;
      }
      memobj::prepare_write(arg + 16, sizeof t);
      memcpy(gp<uint8_t>(arg) + 16, t, sizeof t);
      *out = Sys::ok();
      return true;
    }
    case 0xc02069adu: {  // SIOCGIFFUNCTIONALTYPE (matches NECP functional type 3 = Wi-Fi infra)
      if (!arg || !vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      uint32_t ft = !strcmp(ifn, "en0") ? 3u : !strcmp(ifn, "lo0") ? 1u : 0u;
      if (!ft) { *out = Sys::fail(d::ENXIO_); return true; }
      memobj::prepare_write(arg + 16, sizeof ft);
      memcpy(gp<uint8_t>(arg) + 16, &ft, sizeof ft);
      *out = Sys::ok();
      return true;
    }
    case 0xc02c6938u:   // SIOCGIFMEDIA (struct ifmediareq, 44 bytes packed(4))
    case 0xc02c6948u: { // SIOCGIFXMEDIA
      if (!arg || !vm::range_in_guest(arg, 44)) { *out = Sys::fail(d::EFAULT_); return true; }
      char ifn[17] = {};
      memcpy(ifn, gp<void>(arg), 16);
      if (strcmp(ifn, "en0") != 0) { *out = Sys::fail(d::ENXIO_); return true; }
      auto* p = gp<uint8_t>(arg);
      int32_t media = 0x80;  // IFM_IEEE80211 | IFM_AUTO
      int32_t mask = 0;
      int32_t status = info.active ? 0x3 : 0x1;  // IFM_AVALID [| IFM_ACTIVE]
      int32_t active = info.active ? 0x80 : 0;
      int32_t count = 0;
      uint64_t ulist = 0;
      memcpy(&count, p + 32, 4);
      memcpy(&ulist, p + 36, 8);
      if (count > 0 && ulist) {
        if (!vm::range_in_guest(ulist, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        memobj::prepare_write(ulist, 4);
        memcpy(gp<void>(ulist), &media, 4);
      }
      count = 1;
      memobj::prepare_write(arg + 16, 20);
      memcpy(p + 16, &media, 4);
      memcpy(p + 20, &mask, 4);
      memcpy(p + 24, &status, 4);
      memcpy(p + 28, &active, 4);
      memcpy(p + 32, &count, 4);
      *out = Sys::ok();
      return true;
    }
    case 0xc0106924u: {  // SIOCGIFCONF (struct ifconf: int ifc_len, uint32_t pad, caddr_t ifcu_buf)
      if (!arg || !vm::range_in_guest(arg, 16)) { *out = Sys::fail(d::EFAULT_); return true; }
      struct DarwinIfConf {
        int32_t len;
        uint32_t pad;
        uint64_t buf;
      } ifc{};
      memcpy(&ifc, gp<void>(arg), sizeof ifc);
      std::vector<uint8_t> recs;
      auto push_v4 = [&](const char* name, uint32_t ip_be) {
        size_t base = recs.size();
        recs.resize(base + 32, 0);
        memcpy(recs.data() + base, name, strlen(name));
        recs[base + 16] = 16;  // sin_len
        recs[base + 17] = 2;   // AF_INET
        memcpy(recs.data() + base + 20, &ip_be, 4);
      };
      push_v4("lo0", htonl(0x7f000001u));
      if (info.active && info.ipv4_addr) push_v4("en0", info.ipv4_addr);
      int32_t written = static_cast<int32_t>(recs.size());
      if (ifc.buf) {
        if (ifc.len < 0) { *out = Sys::fail(d::EINVAL_); return true; }
        written = std::min<int32_t>(ifc.len, static_cast<int32_t>(recs.size()));
        if (written > 0) {
          if (!vm::range_in_guest(ifc.buf, written)) { *out = Sys::fail(d::EFAULT_); return true; }
          memobj::prepare_write(ifc.buf, written);
          memcpy(gp<void>(ifc.buf), recs.data(), written);
        }
      }
      memobj::prepare_write(arg, 4);
      memcpy(gp<void>(arg), &written, 4);
      *out = Sys::ok();
      return true;
    }
    default:
      return false;
  }
}

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  *len = 0;
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    static_assert(sizeof(Result) == 40);
    while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
      *len += 4;
    }
  }
  close(fd);
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        kevent::socket_connecting(pair[0]);
        kevent::socket_connecting(pair[1]);
        memcpy(gp<void>(a[3]), pair, sizeof pair);
      }
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if (ep.srcif && ep.srcif != 1 && ep.srcif != kInterfaceIndex) {
        *out = Sys::fail(d::ENOTSUP_);
        return true;
      }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // Network.framework's QUIC retries path migration indefinitely without NECP flow
      // registrations (seen first in WebKit's networking process). Every process's HTTP/3
      // goes the same way: CFNetwork in an app, nsurlsessiond, the App Store's and
      // StoreKit's daemons all race QUIC to UDP 443 against TCP for Apple's hosts, which
      // advertise h3. A UDP connect to port 443, IPv4 or IPv6, fails at once, so the TCP
      // candidate wins before QUIC starts migrating.
      const uint16_t dst_port = dst.storage.ss_family == AF_INET6
                                    ? reinterpret_cast<sockaddr_in6*>(dst.ptr())->sin6_port
                                    : reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port;
      if (!e && (dst.storage.ss_family == AF_INET || dst.storage.ss_family == AF_INET6) &&
          dst_port == htons(443)) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && a[5]) e = d::ENOTSUP_;
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) *gp<size_t>(a[6]) = 0;
        if (a[7]) *gp<uint32_t>(a[7]) = 1;
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2]);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else *out = n == B_bind ? host(bind(fd, addr.ptr(), addr.len)) : connect_socket(fd, addr);
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), 28u)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
      *out = e ? Sys::fail(e) : host(sendto(fd, gp<void>(a[1]), a[2], sflags,
                                            a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_listen: *out = listen_socket(fd, static_cast<int>(a[1])); return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = necp_open(); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
