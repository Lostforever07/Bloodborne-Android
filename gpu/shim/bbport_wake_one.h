// SPDX-License-Identifier: GPL-2.0-or-later
// DS3 port (0368): BB_WAKE_ONE=1 (default off). Wake-ups the inherited code makes for nobody, and wake-ups made
// while the waiter's lock is still held (the woken thread then blocks on that lock at once). Sites:
//   vblank   (videoout/driver.cpp, video_out.cpp): the vblank thread wakes the sceVideoOutWaitVblank waiters at every
//            refresh, whatever the frame cap. Every waiter must see each vblank, so it stays a wake of all; with the
//            switch it is skipped when no thread waits (waiters counted under vo_mutex) and made after the unlock.
//   equeue   (kernel/equeue.cpp): TriggerEvent wakes one WaitForEvents waiter (as before); with the switch it is
//            skipped when no event matched (nothing a waiter could take changed) or no thread waits (counted under
//            the queue's mutex). Already after the unlock.
//   zlib     (src/runtime_zlib.c, its own line): one finished inflate wakes every sceZlibWaitForDone waiter; one
//            waiter can take it, so one is woken (each finished task signals once), after the unlock.
// Correctness: a waiter registers under the same mutex the notifier holds while it changes the state, so a notifier
// that sees no waiter knows a later waiter will find the new state before it sleeps.
// Lines: at the first use "Wake one: on (BB_WAKE_ONE=1: ...)"; a minute (the vblank thread)
// "Wake one (BB_WAKE_ONE): vblank ..., equeue ... in 60 s".
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace BbWakeOne {

inline bool On() {
    static const bool on = [] {
        const char* e = std::getenv("BB_WAKE_ONE");
        const bool v = e && e[0] == '1' && e[1] == 0;
        if (v) {
            std::printf("Wake one: on (BB_WAKE_ONE=1: the vblank wake skipped with no waiter and made after the "
                        "unlock; the event queue wake skipped with no matching event or no waiter; a line a minute)\n");
            std::fflush(stdout);
        }
        return v;
    }();
    return on;
}

enum Site { VblankWake, VblankSkip, EqueueWake, EqueueNoEvent, EqueueNoWaiter, SiteCount };

inline std::atomic<std::uint64_t> g_counts[SiteCount];

inline void Count(Site s) {
    g_counts[s].fetch_add(1, std::memory_order_relaxed);
}

/// Called by the vblank thread at each refresh: the minute line.
inline void Tick() {
    if (!On()) {
        return;
    }
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next = Clock::now() + std::chrono::seconds(60);
    const auto now = Clock::now();
    if (now < next) {
        return;
    }
    next = now + std::chrono::seconds(60);
    std::uint64_t c[SiteCount];
    for (int i = 0; i < SiteCount; ++i) {
        c[i] = g_counts[i].exchange(0, std::memory_order_relaxed);
    }
    std::printf("Wake one (BB_WAKE_ONE): vblank %llu wakes, %llu skipped (no waiter); equeue %llu wakes, %llu skipped "
                "(no matching event), %llu skipped (no waiter) in 60 s\n",
                (unsigned long long)c[VblankWake], (unsigned long long)c[VblankSkip],
                (unsigned long long)c[EqueueWake], (unsigned long long)c[EqueueNoEvent],
                (unsigned long long)c[EqueueNoWaiter]);
    std::fflush(stdout);
}

} // namespace BbWakeOne
