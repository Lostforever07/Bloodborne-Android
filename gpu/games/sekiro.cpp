// SPDX-License-Identifier: GPL-2.0-or-later
// Sekiro: Shadows Die Twice (PS4 v1.06): dedicated game profile.
// Shader hashes captured via GPU profile in Ashina Reservoir (CUSA13801).
#include "game_profile.h"

namespace Game {
namespace {

constexpr const char* Serials[] = {"CUSA12047", "CUSA13801", "CUSA13909", "CUSA13910"};

// 2048x2048 D16Unorm shadow map passes (~7.6 ms/frame on Adreno 825).
constexpr ShaderPair ShadowShaders[] = {
    {0x00000000daff68fcull, 0x0000000000000000ull},
    {0x00000000dbc2282aull, 0x0000000000000000ull},
    {0x000000007732ecf4ull, 0x0000000029fa5336ull},
    {0x000000005996e154ull, 0x000000006e46e5a9ull},
};

// SSAO (R16G16Sfloat) and screen-space post-FX passes (~4.2 ms/frame).
constexpr ShaderPair SsaoShaders[] = {
    {0x000000005e217925ull, 0x0000000030a3de9dull},
    {0x00000000ac7a0516ull, 0x00000000573e8e2dull},
    {0x000000008a597eb9ull, 0x00000000cd0c2bb6ull},
};

// Half-res 640x360 bloom/post-FX passes (~5.4 ms/frame).
constexpr ShaderPair SsrShaders[] = {
    {0x00000000c0ed29feull, 0x000000008b0f7009ull},
    {0x00000000c958709dull, 0x0000000041164f0full},
    {0x00000000568d637aull, 0x000000001c0b2a67ull},
};

// 16x8x63 volumetric fog/froxel lighting compute pass (~4.85 ms/frame).
constexpr std::uint64_t VolumetricComputeShaders[] = {
    0x00000000224f5c85ull,
};

} // namespace

extern const Profile SekiroProfile = {
    .name = "Sekiro",
    .serials = Serials,
    .install_hooks = nullptr,
    .dynamic_writers = {},
    .buffer_copy_shader = 0,
    .shadow_shaders = ShadowShaders,
    .ssao_shaders = SsaoShaders,
    .ssr_shaders = SsrShaders,
    .volumetric_compute_shaders = VolumetricComputeShaders,
};

} // namespace Game
