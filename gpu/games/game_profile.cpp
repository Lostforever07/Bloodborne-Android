// SPDX-License-Identifier: GPL-2.0-or-later
#include "game_profile.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Game {

// One per game (games/<game>.cpp).
extern const Profile BloodborneProfile;
extern const Profile SekiroProfile;

namespace {
constexpr std::array<const Profile*, 2> Profiles = {&BloodborneProfile, &SekiroProfile};
std::atomic<const Profile*> active{nullptr};
} // namespace

void Select(const char* serial) {
    const char* env = std::getenv("BB_GAME_PROFILE");
    if (env && std::strcmp(env, "none") == 0) {
        std::printf("Game profile: none (BB_GAME_PROFILE=none): the game runs as an unknown one\n");
        return;
    }
    for (const Profile* profile : Profiles) {
        const bool match = serial && std::ranges::any_of(profile->serials, [&](const char* s) {
                               return std::strcmp(s, serial) == 0;
                           });
        if (match) {
            active.store(profile, std::memory_order_release);
            std::printf("Game profile: %s (%s)\n", profile->name, serial);
            return;
        }
    }
    std::printf("Game profile: none for %s: the generic paths only\n", serial ? serial : "?");
}

const Profile* Active() {
    return active.load(std::memory_order_acquire);
}

bool IsDynamicWriter(std::uint64_t guest_rip) {
    const Profile* profile = Active();
    return profile && std::ranges::any_of(profile->dynamic_writers, [&](const CodeRange& r) {
               return guest_rip >= r.begin && guest_rip < r.end;
           });
}

bool ShouldSkipGraphicsPass(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    const Profile* profile = Active();
    if (!profile) {
        return false;
    }
    static const bool skip_shadows = [] {
        const char* e = std::getenv("BB_SEKIRO_SKIP_SHADOWS");
        return e && e[0] == '1';
    }();
    static const bool skip_ssao = [] {
        const char* e = std::getenv("BB_SEKIRO_SKIP_SSAO");
        return e && e[0] == '1';
    }();
    static const bool skip_ssr = [] {
        const char* e = std::getenv("BB_SEKIRO_SKIP_SSR");
        return e && e[0] == '1';
    }();
    static const bool logged = [&] {
        std::printf("Sekiro shader skips: shadows=%d ssao=%d ssr_post=%d\n",
                    int(skip_shadows), int(skip_ssao), int(skip_ssr));
        return true;
    }();
    (void)logged;
    if (skip_shadows && !profile->shadow_shaders.empty()) {
        for (const auto& s : profile->shadow_shaders) {
            if (s.vs == vs_hash && s.ps == ps_hash) {
                return true;
            }
        }
    }
    if (skip_ssao && !profile->ssao_shaders.empty()) {
        for (const auto& s : profile->ssao_shaders) {
            if (s.vs == vs_hash && s.ps == ps_hash) {
                return true;
            }
        }
    }
    if (skip_ssr && !profile->ssr_shaders.empty()) {
        for (const auto& s : profile->ssr_shaders) {
            if (s.vs == vs_hash && s.ps == ps_hash) {
                return true;
            }
        }
    }
    return false;
}

bool ShouldSkipComputePass(std::uint64_t cs_hash) {
    const Profile* profile = Active();
    if (!profile || profile->volumetric_compute_shaders.empty()) {
        return false;
    }
    static const bool skip_vol = [] {
        const char* e = std::getenv("BB_SEKIRO_SKIP_VOLUMETRICS");
        return e && e[0] == '1';
    }();
    if (skip_vol) {
        for (std::uint64_t h : profile->volumetric_compute_shaders) {
            if (h == cs_hash) {
                return true;
            }
        }
    }
    return false;
}

} // namespace Game
