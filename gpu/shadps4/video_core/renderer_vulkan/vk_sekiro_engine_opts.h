#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "game_profile.h"

namespace Vulkan {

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

    static const uint8_t v_ssao = env_flag("BB_SEKIRO_OPT_SSAO", 0);
    static const uint8_t v_mb = env_flag("BB_SEKIRO_OPT_MOTION_BLUR", 0);
    static const uint8_t v_aa = env_flag("BB_SEKIRO_OPT_AA", 0);
    static const uint8_t v_sun = env_flag("BB_SEKIRO_OPT_SUN_SHADOWS", 0);
    static const uint8_t v_above = env_flag("BB_SEKIRO_OPT_ABOVE_SHADOW", 0);
    static const uint8_t v_dyn = env_flag("BB_SEKIRO_OPT_DYN_LIGHTS", 1);
    static const uint8_t v_lshad = env_flag("BB_SEKIRO_OPT_LIGHT_SHADOWS", 0);
    static const uint8_t v_lens = env_flag("BB_SEKIRO_OPT_LENS", 0);
    static const uint8_t v_scat = env_flag("BB_SEKIRO_OPT_LIGHT_SCATTER", 0);
    static const uint8_t v_ssr = env_flag("BB_SEKIRO_OPT_SSR", 0);
    static const uint8_t v_sss = env_flag("BB_SEKIRO_OPT_SKIN_SSS", 0);
    static const uint8_t v_wrip = env_flag("BB_SEKIRO_OPT_WATER_RIPPLES", 0);
    static const uint8_t v_wphys = env_flag("BB_SEKIRO_OPT_WATER_PHYSICS", 0);
    static const uint8_t v_env = env_flag("BB_SEKIRO_OPT_ENV_REFLECT", 0);
    static const uint8_t v_wet = env_flag("BB_SEKIRO_OPT_WET", 0);

    static const std::uintptr_t kImageBase = [] {
        const char* e = std::getenv("BB_SEKIRO_IMAGE_BASE");
        return (e && *e) ? (std::uintptr_t)std::strtoull(e, nullptr, 0) : (std::uintptr_t)0x800000000ull;
    }();
    const std::uintptr_t kRendererPtrAddr = kImageBase + 0x40ed4a0ull;

    const std::uintptr_t ptr = *reinterpret_cast<const std::uintptr_t*>(kRendererPtrAddr);
    if (ptr < 0x100000000ull || ptr >= 0x800000000000ull || (ptr & 7ull) != 0) {
        static int null_logs = 0;
        if (null_logs++ == 20) {
            std::printf("Sekiro EngineOptions: waiting on base=0x%llx addr=0x%llx val=0x%llx\n",
                        (unsigned long long)kImageBase, (unsigned long long)kRendererPtrAddr,
                        (unsigned long long)ptr);
            std::fflush(stdout);
        }
        return;
    }

    auto* r = reinterpret_cast<uint8_t*>(ptr);
    static constexpr uint32_t kOffs[] = {
        0x10f5a, 0x10f5b, 0x10f5c, 0x10f5e, 0x10f60, 0x10f61, 0x10f62, 0x10f64,
        0x10f65, 0x10f67, 0x10f68, 0x10f69, 0x10f6a, 0x10f6b, 0x10f71, 0x10f72
    };
    static bool validated = false;
    static bool rejected = false;
    if (rejected) {
        return;
    }
    if (!validated) {
        for (uint32_t off : kOffs) {
            if (r[off] > 1) {
                rejected = true;
                std::printf(
                             "Sekiro EngineOptions: sanity check failed at ptr=0x%llx +0x%x val=%u\n",
                             (unsigned long long)ptr, off, (unsigned)r[off]);
                std::fflush(stdout);
                return;
            }
        }
        validated = true;
        std::printf(
                     "Sekiro EngineOptions: verified renderer=0x%llx init[ssao=%u mb=%u aa=%u sun=%u lshad=%u scat=%u ssr=%u]\n",
                     (unsigned long long)ptr, r[0x10f5a], r[0x10f5b], r[0x10f5c],
                     r[0x10f5e], r[0x10f62], r[0x10f67], r[0x10f68]);
        std::fflush(stdout);
    }

    r[0x10f5a] = v_ssao;
    r[0x10f5b] = v_mb;
    r[0x10f5c] = v_aa;
    r[0x10f5e] = v_sun;
    r[0x10f60] = v_above;
    r[0x10f61] = v_dyn;
    r[0x10f62] = v_lshad;
    r[0x10f64] = v_lens;
    r[0x10f65] = v_lens;
    r[0x10f67] = v_scat;
    r[0x10f68] = v_ssr;
    r[0x10f69] = v_sss;
    r[0x10f6a] = v_wrip;
    r[0x10f6b] = v_wphys;
    r[0x10f71] = v_env;
    r[0x10f72] = v_wet;
}

} // namespace Vulkan
