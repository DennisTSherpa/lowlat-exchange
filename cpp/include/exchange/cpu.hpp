#pragma once

// Pinning a thread to one CPU core (Linux only).
//
// By default the OS scheduler may move a thread from core to core. Each move
// leaves the thread's data behind in the old core's cache, and a spinning
// thread may share its core with something else. Pinning says "run this
// thread on core N only". Pin each spinning thread to its own core.

#include <pthread.h>
#include <sched.h>

namespace exchange {

// Pins the calling thread to `core`. A negative core means "don't pin" and
// returns true. Returns false if the OS refused (for example, no such core).
inline bool pin_this_thread(int core) {
    if (core < 0) return true;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
}

}  // namespace exchange
