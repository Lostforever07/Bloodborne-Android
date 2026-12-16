// SPDX-License-Identifier: GPL-2.0-or-later
// Sekiro: Shadows Die Twice (PS4 v1.06): dedicated game profile.
// Shader hashes captured via GPU profile in Ashina Reservoir (CUSA13801).
#include "game_profile.h"

namespace Game {
namespace {

constexpr const char* Serials[] = {"CUSA12047", "CUSA13801", "CUSA13909", "CUSA13910"};

// 2048x2048 D16Unorm depth-only shadow map passes (~7.6 ms/frame on Adreno 825).
constexpr ShaderPair ShadowShaders[] = {
    {0x00000000daff68fcull, 0x0000000000000000ull},
    {0x00000000dbc2282aull, 0x0000000000000000ull},
    {0x000000007732ecf4ull, 0x0000000029fa5336ull},
    {0x000000005996e154ull, 0x000000006e46e5a9ull},
    {0x0000000011b32d37ull, 0x00000000e219ae58ull},
};

} // namespace

extern const Profile SekiroProfile = {
    .name = "Sekiro",
    .serials = Serials,
    .install_hooks = nullptr,
    .dynamic_writers = {},
    .buffer_copy_shader = 0,
    .shadow_shaders = ShadowShaders,
    .ssao_shaders = {},
    .ssr_shaders = {},
    .volumetric_compute_shaders = {},
};

} // namespace Game
