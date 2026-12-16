// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: see vk_copy_filter.h.

// ~5000 copies of ~250 bytes a frame: hashed inline, not a library call each.
#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "bbport_cpu.h"
#include <atomic>
#include <chrono>
#include <cstdint>
namespace BbRelief {
struct MinuteGate {
    std::atomic<int64_t> next_ns{0};
    bool Due() {
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        int64_t expect = next_ns.load(std::memory_order_relaxed);
        if (expect == 0) {
            next_ns.compare_exchange_strong(expect, now + 60'000'000'000LL, std::memory_order_relaxed);
            return false;
        }
        if (now < expect) {
            return false;
        }
        return next_ns.compare_exchange_strong(expect, now + 60'000'000'000LL, std::memory_order_relaxed);
    }
};
} // namespace BbRelief
#include "bbport_toggles.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/page_generation.h"
#include "video_core/renderer_vulkan/vk_copy_filter.h"

namespace Vulkan {

namespace {
std::atomic<bool> started{false};

constexpr u64 PageSize = 4096;

/// The game's memory, hashed. With precise readbacks the GPU-written pages are protected against
/// reads (a read fault would wait for the GPU thread, which may wait for this one): the backing
/// view then.
u64 HashGuest(u64 address, u64 size) {
    static const bool precise = EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    if (!precise) {
        return XXH3_64bits(reinterpret_cast<const void*>(address), size);
    }
    thread_local std::vector<u8> bytes;
    bytes.resize(size);
    Core::Memory::Instance()->ReadBacking(address, bytes.data(), size);
    return XXH3_64bits(bytes.data(), size);
}

/// DS3 port (0377): BB_COPYFILTER_BATCH=1 (default off), audit #8. Stage A wakes bb:CopyFilter on every post
/// (~57 calls a frame; the thread checks faster than they come, so it sleeps and is woken each time). With the
/// switch a post only publishes the job, and wakes the thread when BB_COPYFILTER_BATCH_N jobs (default 6) wait, or
/// the oldest waiting job was posted BB_COPYFILTER_BATCH_US ago (default 150); stage B wakes it too when it finds
/// its job still waiting (Take). The filter is advisory: a job stage B takes unchecked runs its call whole, as
/// before; the minute line counts those, the number to watch (the copies left out must not fall).
struct Batch {
    bool on = false;
    u64 jobs = 6;
    u64 age_cycles = 0;
    std::array<std::atomic<u64>, 512> posted_at{}; ///< per job slot: the cycle counter at its post
    std::atomic<u64> posts{0}, wakes{0}, stage_b_wakes{0}, unchecked{0};
    BbRelief::MinuteGate gate;
};
Batch& TheBatch() {
    static Batch batch;
    static const bool read = [] {
        const char* e = std::getenv("BB_COPYFILTER_BATCH");
        batch.on = e && e[0] == '1' && e[1] == 0;
        if (const char* n = std::getenv("BB_COPYFILTER_BATCH_N")) {
            batch.jobs = u64(std::clamp(std::atoi(n), 1, 256));
        }
        long us = 150;
        if (const char* a = std::getenv("BB_COPYFILTER_BATCH_US")) {
            us = std::clamp(std::atol(a), 0L, 100000L);
        }
        batch.age_cycles = BbCpu::MicrosToCycles(u64(us));
        if (batch.on) {
            std::printf("Copy filter: batched wakes on (BB_COPYFILTER_BATCH=1: bb:CopyFilter is woken once %llu jobs "
                        "wait or the oldest waited %ld us, or by stage B; a line a minute)\n",
                        (unsigned long long)batch.jobs, us);
            std::fflush(stdout);
        }
        return true;
    }();
    (void)read;
    return batch;
}

void BatchMinute(Batch& b) {
    if (!b.gate.Due()) {
        return;
    }
    const u64 posts = b.posts.exchange(0, std::memory_order_relaxed);
    const u64 wakes = b.wakes.exchange(0, std::memory_order_relaxed);
    const u64 by_b = b.stage_b_wakes.exchange(0, std::memory_order_relaxed);
    const u64 unchecked = b.unchecked.exchange(0, std::memory_order_relaxed);
    std::printf("Copy filter (BB_COPYFILTER_BATCH): %llu jobs posted in 60 s, %llu wakes by stage A and %llu by "
                "stage B (instead of one a post); %llu jobs taken unchecked (the call ran whole)\n",
                (unsigned long long)posts, (unsigned long long)wakes, (unsigned long long)by_b,
                (unsigned long long)unchecked);
    std::fflush(stdout);
}
} // namespace

bool CopyFilter::On() {
    static const bool env = [] {
        const char* value = std::getenv("BB_COPY_SKIP_SAME");
        return !value || value[0] != '0';
    }();
    return env && CopyShaderIsHle();
}

bool CopyFilter::Started() {
    return started.load(std::memory_order_relaxed);
}

CopyFilter& CopyFilter::Get() {
    static CopyFilter instance;
    return instance;
}

CopyFilter::CopyFilter() : thread{[this] { Run(); }} {
    started.store(true, std::memory_order_relaxed);
    thread.detach();
}

void CopyFilter::Post(u64 packet, std::vector<CopyEntry>& entries) {
    const u64 at = head.load(std::memory_order_relaxed);
    // A slot is free once stage B took it and the checking thread checked it (either order).
    const u64 free_from =
        std::min(tail.load(std::memory_order_acquire), processed.load(std::memory_order_acquire));
    if (at - free_from >= jobs.size()) {
        return;
    }
    auto& job = jobs[at % jobs.size()];
    job.packet = packet;
    job.abandoned.store(false, std::memory_order_relaxed);
    job.entries.swap(entries);
    Batch& batch = TheBatch();
    if (batch.on) {
        batch.posted_at[at % batch.posted_at.size()].store(BbCpu::Cycles(), std::memory_order_relaxed);
    }
    head.store(at + 1, std::memory_order_release);
    if (!batch.on) {
        head.notify_one();
        return;
    }
    // DS3 port (0377): wake the checking thread only for a batch, or for a job that has waited long enough.
    batch.posts.fetch_add(1, std::memory_order_relaxed);
    const u64 done = processed.load(std::memory_order_acquire);
    const u64 waiting = at + 1 - std::min(done, at + 1);
    if (waiting >= batch.jobs ||
        (waiting != 0 && BbCpu::Cycles() - batch.posted_at[done % batch.posted_at.size()].load(
                                               std::memory_order_relaxed) >= batch.age_cycles)) {
        head.notify_one();
        batch.wakes.fetch_add(1, std::memory_order_relaxed);
    }
    BatchMinute(batch);
}

CopyFilter::Job* CopyFilter::Take(u64 packet, bool& unchecked) {
    unchecked = false;
    for (;;) {
        const u64 at = tail.load(std::memory_order_relaxed);
        if (at == head.load(std::memory_order_acquire)) {
            Invalidate();
            return nullptr;
        }
        Job& job = jobs[at % jobs.size()];
        if (job.packet == packet) {
            if (processed.load(std::memory_order_acquire) <= at) {
                if (Batch& batch = TheBatch(); batch.on) {
                    // DS3 port (0377): the checking thread may sleep on a batch still too small: wake it now.
                    head.notify_one();
                    batch.stage_b_wakes.fetch_add(1, std::memory_order_relaxed);
                    batch.unchecked.fetch_add(1, std::memory_order_relaxed);
                }
                unchecked = true;
                // The call runs whole; the check, still to come or running, must not record
                // what it finds in memory from now on.
                job.abandoned.store(true, std::memory_order_release);
                Invalidate();
                tail.store(at + 1, std::memory_order_release);
                ++unchecked_calls;
                return nullptr;
            }
            return &job;
        }
        if (job.packet > packet) {
            Invalidate();
            return nullptr;
        }
        Invalidate();
        tail.store(at + 1, std::memory_order_release);
    }
}

void CopyFilter::Release() {
    tail.store(tail.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void CopyFilter::Invalidate() {
    epoch.fetch_add(1, std::memory_order_acq_rel);
}

void CopyFilter::Run() {
    Common::SetCurrentThreadName("bb:CopyFilter");
    for (u64 at = 0;; ++at) {
        for (u64 h = head.load(std::memory_order_acquire); h <= at;
             h = head.load(std::memory_order_acquire)) {
            head.wait(h, std::memory_order_acquire);
        }
        Check(jobs[at % jobs.size()]);
        processed.store(at + 1, std::memory_order_release);
    }
}

void CopyFilter::Check(Job& job) {
    const u64 now_epoch = Epoch();
    if (now_epoch != history_epoch) {
        last.clear();
        ranges.clear();
        history_epoch = now_epoch;
    }
    job.epoch = now_epoch;
    const auto& entries = job.entries;
    job.control.clear();
    job.skipped_sources.clear();
    job.skipped_destinations.clear();
    job.skipped_signatures.clear();
    spans.clear();
    dst_spans.clear();
    u32 kept = 0;
    // In list order against the history as it stands: a copy into a destination overlapping a
    // later one takes that one's note away, and the later one runs.
    for (u32 i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const u64 hash = HashGuest(e.src, e.size);
        const u64 pages = VideoCore::PageGeneration::Signature(e.dst, e.size);
        const auto it = last.find(e.dst);
        if (it != last.end() && it->second.size == e.size && it->second.hash == hash &&
            it->second.pages == pages) {
            spans.emplace_back(e.src / PageSize * PageSize,
                               (e.src + e.size + PageSize - 1) / PageSize * PageSize);
            dst_spans.emplace_back(e.dst / PageSize * PageSize,
                                   (e.dst + e.size + PageSize - 1) / PageSize * PageSize);
            job.skipped_signatures.push_back({e.dst, e.size, pages});
            continue; // nothing changes
        }
        ++kept;
        job.control.resize(job.control.size() + sizeof(e.control));
        std::memcpy(job.control.data() + job.control.size() - sizeof(e.control), e.control,
                    sizeof(e.control));
        // Noted copies never overlap each other: one into exactly a noted destination updates it
        // in place (the ordered map only for new destinations).
        if (it != last.end() && it->second.size == e.size) {
            it->second = {e.size, hash, pages};
            continue;
        }
        auto lo = ranges.lower_bound(e.dst);
        if (lo != ranges.begin()) {
            auto prev = std::prev(lo);
            if (prev->first + prev->second > e.dst) {
                lo = prev;
            }
        }
        while (lo != ranges.end() && lo->first < e.dst + e.size) {
            last.erase(lo->first);
            lo = ranges.erase(lo);
        }
        ranges.emplace(e.dst, e.size);
        last[e.dst] = {e.size, hash, pages};
    }
    total += entries.size();
    left_out += entries.size() - kept;
    ++calls;
    job.kept = kept;
    if (kept == entries.size()) {
        job.control.clear(); // all kept: the call's own list
    }
    // The sources and destinations of the copies left out, merged.
    const auto merge = [](std::vector<std::pair<u64, u64>>& list,
                          std::vector<std::pair<u64, u64>>& out) {
        std::sort(list.begin(), list.end());
        size_t merged = 0;
        for (size_t i = 1; i < list.size(); ++i) {
            if (list[i].first <= list[merged].second) {
                list[merged].second = std::max(list[merged].second, list[i].second);
            } else {
                list[++merged] = list[i];
            }
        }
        list.resize(list.empty() ? 0 : merged + 1);
        for (const auto& span : list) {
            out.emplace_back(span.first, span.second - span.first);
        }
    };
    merge(spans, job.skipped_sources);
    merge(dst_spans, job.skipped_destinations);
    if (kept == 0) {
        ++skipped_calls;
    }
    if (last.size() > 200000 || job.abandoned.load(std::memory_order_acquire)) {
        Invalidate(); // (abandoned: the call ran whole, whichever came first)
    }
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (now - printed >= 5) {
        static const bool where = std::getenv("BB_COPY_WHERE") != nullptr;
        if (printed != 0 && where) {
            std::printf("Copy filter (5 s): %llu of %llu copies left out in %llu calls (%llu "
                        "not recorded at all); history restarted %llu times; %llu calls ran "
                        "unchecked\n",
                        (unsigned long long)left_out, (unsigned long long)total,
                        (unsigned long long)calls, (unsigned long long)skipped_calls,
                        (unsigned long long)(now_epoch - printed_epoch),
                        (unsigned long long)unchecked_calls.exchange(0));
        }
        printed = now;
        printed_epoch = now_epoch;
        total = left_out = calls = skipped_calls = 0;
    }
}

} // namespace Vulkan
