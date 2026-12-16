#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include "game_profile.h"

namespace Vulkan {

struct SekiroLiveOpts {
    uint8_t ssao = 0;
    uint8_t mb = 0;
    uint8_t aa = 0;
    uint8_t sun = 0;
    uint8_t above = 0;
    uint8_t dyn = 1;
    uint8_t lshad = 0;
    uint8_t lens = 0;
    uint8_t scat = 0;
    uint8_t ssr = 0;
    uint8_t sss = 0;
    uint8_t wrip = 0;
    uint8_t wphys = 0;
    uint8_t env = 0;
    uint8_t wet = 0;
    uint8_t sfx_off = 1;
};

inline void LoadSekiroLiveOptsFile(const char* path, SekiroLiveOpts& o) {
    FILE* f = std::fopen(path, "r");
    if (!f) return;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char* k = line;
        const uint8_t v = (std::atoi(eq + 1) != 0) ? 1 : 0;
        if (std::strcmp(k, "ssao") == 0) o.ssao = v;
        else if (std::strcmp(k, "mb") == 0) o.mb = v;
        else if (std::strcmp(k, "aa") == 0) o.aa = v;
        else if (std::strcmp(k, "sun") == 0) o.sun = v;
        else if (std::strcmp(k, "above") == 0) o.above = v;
        else if (std::strcmp(k, "dyn") == 0) o.dyn = v;
        else if (std::strcmp(k, "lshad") == 0) o.lshad = v;
        else if (std::strcmp(k, "lens") == 0) o.lens = v;
        else if (std::strcmp(k, "scat") == 0) o.scat = v;
        else if (std::strcmp(k, "ssr") == 0) o.ssr = v;
        else if (std::strcmp(k, "sss") == 0) o.sss = v;
        else if (std::strcmp(k, "wrip") == 0) o.wrip = v;
        else if (std::strcmp(k, "wphys") == 0) o.wphys = v;
        else if (std::strcmp(k, "env") == 0) o.env = v;
        else if (std::strcmp(k, "wet") == 0) o.wet = v;
        else if (std::strcmp(k, "sfx_off") == 0) o.sfx_off = v;
    }
    std::fclose(f);
}

inline void ApplySekiroEngineOptions() {
    const auto* prof = Game::Active();
    if (!prof || !prof->name || std::strcmp(prof->name, "Sekiro") != 0) {
        return;
    }
    static const bool enabled = [] {
        const char* e = std::getenv("BB_SEKIRO_ENGINE_OPTS");
        return !e || std::atoi(e) != 0;
    }();
    if (!enabled) {
        return;
    }

    auto env_flag = [](const char* name, uint8_t def_val) -> uint8_t {
        const char* e = std::getenv(name);
        return e ? (std::atoi(e) != 0 ? 1 : 0) : def_val;
    };

    static SekiroLiveOpts opts = [&] {
        SekiroLiveOpts o;
        o.ssao = env_flag("BB_SEKIRO_OPT_SSAO", 0);
        o.mb = env_flag("BB_SEKIRO_OPT_MOTION_BLUR", 0);
        o.aa = env_flag("BB_SEKIRO_OPT_AA", 0);
        o.sun = env_flag("BB_SEKIRO_OPT_SUN_SHADOWS", 0);
        o.above = env_flag("BB_SEKIRO_OPT_ABOVE_SHADOW", 0);
        o.dyn = env_flag("BB_SEKIRO_OPT_DYN_LIGHTS", 1);
        o.lshad = env_flag("BB_SEKIRO_OPT_LIGHT_SHADOWS", 0);
        o.lens = env_flag("BB_SEKIRO_OPT_LENS", 0);
        o.scat = env_flag("BB_SEKIRO_OPT_LIGHT_SCATTER", 0);
        o.ssr = env_flag("BB_SEKIRO_OPT_SSR", 0);
        o.sss = env_flag("BB_SEKIRO_OPT_SKIN_SSS", 0);
        o.wrip = env_flag("BB_SEKIRO_OPT_WATER_RIPPLES", 0);
        o.wphys = env_flag("BB_SEKIRO_OPT_WATER_PHYSICS", 0);
        o.env = env_flag("BB_SEKIRO_OPT_ENV_REFLECT", 0);
        o.wet = env_flag("BB_SEKIRO_OPT_WET", 0);
        o.sfx_off = env_flag("BB_SEKIRO_OPT_SFX_OFF", 1);
        return o;
    }();

    // Poll live no-restart options file every 30 calls
    static uint32_t poll_cnt = 0;
    static time_t last_mtime = 0;
    if ((poll_cnt++ % 8u) == 0u) {
        static const char* kLivePath = []() -> const char* {
            if (const char* e = std::getenv("BB_SEKIRO_LIVE_OPTS"); e && *e) return e;
            return "/data/user/0/com.lostforever07.sekiro/files/bbport/sekiro_live_opts.ini";
        }();
        struct stat st{};
        if (stat(kLivePath, &st) == 0 && st.st_mtime != last_mtime) {
            last_mtime = st.st_mtime;
            LoadSekiroLiveOptsFile(kLivePath, opts);
            std::printf("Sekiro EngineOptions: live reload [sfx_off=%u ssao=%u mb=%u sun=%u lshad=%u scat=%u ssr=%u dyn=%u]\n",
                        opts.sfx_off, opts.ssao, opts.mb, opts.sun, opts.lshad, opts.scat, opts.ssr, opts.dyn);
            std::fflush(stdout);
        }
    }

    static const std::uintptr_t kImageBase = [] {
        const char* e = std::getenv("BB_SEKIRO_IMAGE_BASE");
        return (e && *e) ? (std::uintptr_t)std::strtoull(e, nullptr, 0) : (std::uintptr_t)0x800000000ull;
    }();

    // 1. Renderer singleton (16 native render switches at +0x10f5a..+0x10f72)
    const std::uintptr_t kRendererPtrAddr = kImageBase + 0x40ed4a0ull;
    const std::uintptr_t ptr = *reinterpret_cast<const std::uintptr_t*>(kRendererPtrAddr);
    if (ptr >= 0x100000000ull && ptr < 0x800000000000ull && (ptr & 7ull) == 0) {
        auto* r = reinterpret_cast<uint8_t*>(ptr);
        static constexpr uint32_t kOffs[] = {
            0x10f5a, 0x10f5b, 0x10f5c, 0x10f5e, 0x10f60, 0x10f61, 0x10f62, 0x10f64,
            0x10f65, 0x10f67, 0x10f68, 0x10f69, 0x10f6a, 0x10f6b, 0x10f71, 0x10f72
        };
        static bool validated = false;
        static bool rejected = false;
        if (!rejected) {
            if (!validated) {
                bool ok = true;
                for (uint32_t off : kOffs) {
                    if (r[off] > 1) {
                        ok = false;
                        rejected = true;
                        std::printf("Sekiro EngineOptions: sanity check failed at ptr=0x%llx +0x%x val=%u\n",
                                    (unsigned long long)ptr, off, (unsigned)r[off]);
                        std::fflush(stdout);
                        break;
                    }
                }
                if (ok) {
                    validated = true;
                    std::printf("Sekiro EngineOptions: verified renderer=0x%llx init[ssao=%u mb=%u aa=%u sun=%u lshad=%u scat=%u ssr=%u]\n",
                                (unsigned long long)ptr, r[0x10f5a], r[0x10f5b], r[0x10f5c],
                                r[0x10f5e], r[0x10f62], r[0x10f67], r[0x10f68]);
                    std::fflush(stdout);
                }
            }
            if (validated) {
                // Sekiro CS::GX::Renderer debug switches are disable flags: 0=normal(ON), 1=disabled(OFF)
                r[0x10f5a] = opts.ssao ? 0 : 1;
                r[0x10f5b] = opts.mb ? 0 : 1;
                r[0x10f5c] = opts.aa ? 0 : 1;
                r[0x10f5e] = opts.sun ? 0 : 1;
                r[0x10f60] = opts.above ? 0 : 1;
                r[0x10f61] = opts.dyn ? 0 : 1;
                r[0x10f62] = opts.lshad ? 0 : 1;
                r[0x10f64] = opts.lens ? 0 : 1;
                r[0x10f65] = opts.lens ? 0 : 1;
                r[0x10f67] = opts.scat ? 0 : 1;
                r[0x10f68] = opts.ssr ? 0 : 1;
                r[0x10f69] = opts.sss ? 0 : 1;
                r[0x10f6a] = opts.wrip ? 0 : 1;
                r[0x10f6b] = opts.wphys ? 0 : 1;
                r[0x10f71] = opts.env ? 0 : 1;
                r[0x10f72] = opts.wet ? 0 : 1;
            }
        }
    }

    // 2. Native SFX-OFF (+0x4c7) via verified SFX singleton (image+0x40f1f50 or [[image+0x40f1de0]+0x48])
    static std::uintptr_t sfx_ptr = 0;
    static bool sfx_done = false;
    static bool sfx_failed = false;
    if (!sfx_done && !sfx_failed) {
        auto check_sfx = [](std::uintptr_t cand) -> bool {
            if (cand < 0x100000000ull || cand >= 0x800000000000ull || (cand & 7ull) != 0) return false;
            const auto* b = reinterpret_cast<const uint8_t*>(cand);
            float scale = 0.0f;
            std::memcpy(&scale, b + 0x4d4, sizeof(scale));
            return (b[0x4c0] <= 1 && b[0x4c7] <= 1 && std::isfinite(scale) && scale >= 0.0f && scale <= 10.0f);
        };
        const std::uintptr_t p1 = *reinterpret_cast<const std::uintptr_t*>(kImageBase + 0x40f1f50ull);
        if (check_sfx(p1)) {
            sfx_ptr = p1;
            sfx_done = true;
        } else {
            const std::uintptr_t p2a = *reinterpret_cast<const std::uintptr_t*>(kImageBase + 0x40f1de0ull);
            if (p2a >= 0x100000000ull && p2a < 0x800000000000ull && (p2a & 7ull) == 0) {
                const std::uintptr_t p2 = *reinterpret_cast<const std::uintptr_t*>(p2a + 0x48ull);
                if (check_sfx(p2)) {
                    sfx_ptr = p2;
                    sfx_done = true;
                }
            }
        }
        if (!sfx_done) {
            static int sfx_miss = 0;
            if (++sfx_miss == 40) {
                const std::uintptr_t p2v = *reinterpret_cast<const std::uintptr_t*>(kImageBase + 0x40f1de0ull);
                uint8_t b1 = (p1 >= 0x100000000ull && p1 < 0x800000000000ull) ? *reinterpret_cast<const uint8_t*>(p1 + 0x4c7) : 255;
                uint8_t b2 = (p2v >= 0x100000000ull && p2v < 0x800000000000ull) ? *reinterpret_cast<const uint8_t*>(p2v + 0x4c7) : 255;
                std::printf("Sekiro EngineOptions: sfx probe p1=0x%llx (+4c7=%u) p2a=0x%llx (+4c7=%u)\n",
                            (unsigned long long)p1, (unsigned)b1, (unsigned long long)p2v, (unsigned)b2);
                std::fflush(stdout);
                if (b1 <= 1) { sfx_ptr = p1; sfx_done = true; }
                else if (b2 <= 1) { sfx_ptr = p2v; sfx_done = true; }
            }
        }
        if (sfx_done) {
            float sc = 0.0f;
            std::memcpy(&sc, reinterpret_cast<const uint8_t*>(sfx_ptr) + 0x4d4, sizeof(sc));
            std::printf("Sekiro EngineOptions: verified sfx=0x%llx init[c0=%u sfx_off=%u scale=%.2f]\n",
                        (unsigned long long)sfx_ptr,
                        reinterpret_cast<const uint8_t*>(sfx_ptr)[0x4c0],
                        reinterpret_cast<const uint8_t*>(sfx_ptr)[0x4c7], sc);
            std::fflush(stdout);
        }
    }
    if (sfx_done && sfx_ptr) {
        reinterpret_cast<uint8_t*>(sfx_ptr)[0x4c7] = opts.sfx_off;
    }
}

} // namespace Vulkan
