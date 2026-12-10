// Guest threads: pthreads (bsdthread_create/terminate) and the workqueue
// (workq_kernreturn), each a host thread running guest code natively.
#pragma once
#include <cstdint>
#include <ucontext.h>

#include "trap.h"

namespace idroid {
struct ThreadHost;
}

namespace idroid::threads {

struct GuestRegs {
  uint64_t x[8];
  uint64_t sp, pc, x18;
};

// Values from bsdthread_register.
struct Registration {
  uint64_t thread_start, wqthread, pthread_size;
  uint32_t tsd_offset;
  uint32_t mach_thread_self_offset;  // the kernel stores the thread port in this TSD slot
};
extern Registration g_reg;

// Starts a host thread that enters guest code with these registers.
void spawn(const GuestRegs& r, uint32_t thread_port, uint32_t qos = 0);

trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a);
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a);

// In a new process (fork) or after exec: forget the workqueue and workers of
// the old image (their host threads are gone).
void reset_after_fork();
// exec: other guest threads of the process end.
void kill_others();

// The workqueue kqueue has deliverable events: make sure a worker will collect them.
void kevent_request(bool manager);
// A workloop has events or a thread request: make sure a thread will serve it.
void workloop_request(uint64_t id, int32_t qos);

// ---- scheduling: iOS QoS -> Linux nice ---------------------------------------------
// XNU runs a thread at its QoS class's priority; every host thread here is a plain CFS
// thread, so without this a daemon's background work competes with backboardd's and
// SpringBoard's frames as an equal. QoS classes (thread_qos_t, 1..6): MAINTENANCE,
// BACKGROUND, UTILITY, DEFAULT, USER_INITIATED, USER_INTERACTIVE; 0 unspecified.
// The QoS class (1..6, 0 if none) of a pthread_priority_t.
uint32_t qos_of_priority(uint64_t pp);
// Gives the calling guest thread its QoS class's priority (th: the calling thread's block,
// or another thread of this process; null: the caller, uncached).
void apply_qos(ThreadHost* th, uint32_t qos);
// THREAD_TIME_CONSTRAINT_POLICY (Core Animation's render and display-link threads, audio
// I/O): the thread stays at least at the real-time floor whatever its QoS says.
void set_time_constraint(ThreadHost* th, bool on);
// setpriority(PRIO_DARWIN_THREAD, 0, PRIO_DARWIN_BG or 0): the calling thread in or out of
// the background band.
void set_darwin_bg(ThreadHost* th, bool bg);
// BSDTHREAD_CTL_QOS_OVERRIDE_*: a thread of this process something of QoS `pp` waits for
// runs at least at that QoS's priority; _end puts it back to its own QoS.
void qos_override(ThreadHost* th, uint64_t pp);
void qos_override_end(ThreadHost* th);
// A kernel helper thread (timers, port watcher, epoll, the panel's links): the process's
// own priority (called at the start of every host thread).
void helper_priority();
// exec: the program the process runs now (its base name) sets the process's priority:
// the display's processes (backboardd, SpringBoard) run their main thread and the kernel's
// helper threads ahead of the rest.
void program_priority(const char* base, ThreadHost* main_thread);
// Whether this process is one of the display's (its main thread starts user-interactive).
bool ui_process();

}  // namespace idroid::threads
