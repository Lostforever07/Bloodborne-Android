// SPDX-License-Identifier: GPL-2.0-or-later
// Sekiro Optimization v7: runtime meshoptimizer LOD for static world meshes.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/uio.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include <vk_mem_alloc.h>
#include "meshoptimizer.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan {

class SekiroLod {
public:
    struct Result {
        vk::Buffer buffer{};
        u32 index_count = 0;
    };

    static bool Enabled() {
        static const bool on = [] {
            const char* e = std::getenv("BB_SEKIRO_LOD");
            const bool v = e && e[0] == '1';
            if (v) {
                std::fprintf(stderr, "Sekiro LOD: on (BB_SEKIRO_LOD=1, ratio=%u%%, all=%d)\n",
                            RatioPct(), AllShaders() ? 1 : 0);
                std::fflush(stdout);
            }
            return v;
        }();
        return on;
    }

    static u32 RatioPct() {
        static const u32 pct = [] {
            const char* e = std::getenv("BB_SEKIRO_LOD_RATIO");
            if (!e || !*e) return 55u;
            int v = std::atoi(e);
            return u32(v < 25 ? 25 : (v > 90 ? 90 : v));
        }();
        return pct;
    }

    static bool AllShaders() {
        static const bool all = [] {
            const char* e = std::getenv("BB_SEKIRO_LOD_ALL");
            return e && e[0] == '1';
        }();
        return all;
    }

    static bool MatchVs(u64 vs_hash) {
        if (AllShaders()) return true;
        return vs_hash == 0x00000000b2638fc9ull || vs_hash == 0x000000008262fe64ull || vs_hash == 0x00000000ea2478e0ull;
    }

    Result LookupOrBuild(const Instance& instance, u64 ib_addr, u64 vb_addr, u32 vb_stride,
                         u32 vb_size, u32 first_vertex, u32 num_indices, bool is_index16) {
        if (!ib_addr || !vb_addr || vb_stride < 12 || num_indices < 900 || (num_indices % 3) != 0) {
            return {};
        }
        const Key key{ib_addr, vb_addr, num_indices, first_vertex, is_index16 ? 1u : 0u};
        auto it = cache.find(key);
        if (it != cache.end()) {
            if (it->second.buffer) {
                ++hits;
                orig_tris += num_indices / 3;
                lod_tris += it->second.index_count / 3;
                if ((hits % 5000) == 0) {
                    const double saved = orig_tris ? 100.0 * (1.0 - double(lod_tris) / double(orig_tris)) : 0.0;
                    std::fprintf(stderr, "Sekiro LOD: %zu meshes cached (%.1f MiB), %llu draws simplified (saved %.1f%% tris)\n",
                                good_meshes, double(used_bytes) / (1024.0 * 1024.0),
                                (unsigned long long)hits, saved);
                    std::fflush(stdout);
                }
            }
            return it->second;
        }
        if (used_bytes >= MaxBytes || builds_this_window >= 4) {
            return {};
        }
        ++builds_this_window;
        Result res = Build(instance, ib_addr, vb_addr, vb_stride, vb_size, first_vertex, num_indices, is_index16);
        cache.emplace(key, res);
        if (res.buffer) {
            ++good_meshes;
        }
        return res;
    }

    void OnFrameBoundary() { builds_this_window = 0; }

private:
    static constexpr size_t MaxBytes = 32 * 1024 * 1024;

    struct Key {
        u64 ib_addr;
        u64 vb_addr;
        u32 num_indices;
        u32 first_vertex;
        u32 is16;
        bool operator==(const Key& o) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key& k) const noexcept {
            u64 h = k.ib_addr * 11400714819323198485ull;
            h ^= k.vb_addr * 14029467366897019727ull;
            h ^= (u64(k.num_indices) << 32) | k.first_vertex;
            return size_t(h ^ (h >> 33) ^ k.is16);
        }
    };

    static bool SafeRead(u64 addr, void* dst, size_t len) {
        if (!addr || !len) return false;
        iovec local{dst, len};
        iovec remote{reinterpret_cast<void*>(addr), len};
        return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(len);
    }

    Result Build(const Instance& instance, u64 ib_addr, u64 vb_addr, u32 vb_stride, u32 vb_size,
                 u32 first_vertex, u32 num_indices, bool is_index16) {
        const size_t ib_bytes = size_t(num_indices) * (is_index16 ? 2 : 4);
        if (ib_bytes > 4 * 1024 * 1024) return {};
        std::vector<u32> idx32(num_indices);
        u32 max_v = 0;
        if (is_index16) {
            std::vector<u16> idx16(num_indices);
            if (!SafeRead(ib_addr, idx16.data(), ib_bytes)) return {};
            for (u32 i = 0; i < num_indices; ++i) {
                idx32[i] = idx16[i];
                if (idx16[i] > max_v) max_v = idx16[i];
            }
        } else {
            if (!SafeRead(ib_addr, idx32.data(), ib_bytes)) return {};
            for (u32 i = 0; i < num_indices; ++i) {
                if (idx32[i] > max_v) max_v = idx32[i];
            }
        }
        const u32 vertex_count = max_v + 1;
        if (vertex_count < 16 || vertex_count > 131072) return {};
        const u64 vb_start = vb_addr + u64(first_vertex) * vb_stride;
        const size_t vb_bytes = size_t(vertex_count) * vb_stride;
        if (u64(first_vertex + vertex_count) * vb_stride > vb_size || vb_bytes > 16 * 1024 * 1024) {
            return {};
        }
        std::vector<u8> vb_raw(vb_bytes);
        if (!SafeRead(vb_start, vb_raw.data(), vb_bytes)) return {};
        std::vector<float> pos(size_t(vertex_count) * 3);
        for (u32 i = 0; i < vertex_count; ++i) {
            float xyz[3];
            std::memcpy(xyz, vb_raw.data() + size_t(i) * vb_stride, 12);
            if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) {
                return {};
            }
            pos[size_t(i) * 3 + 0] = xyz[0];
            pos[size_t(i) * 3 + 1] = xyz[1];
            pos[size_t(i) * 3 + 2] = xyz[2];
        }
        const size_t target = std::max<size_t>(3, ((size_t(num_indices) * RatioPct()) / 100) / 3 * 3);
        std::vector<u32> out32(num_indices);
        float out_err = 0.0f;
        const size_t new_count = meshopt_simplify(out32.data(), idx32.data(), num_indices,
                                                  pos.data(), vertex_count, 12, target, 0.02f, 0, &out_err);
        if (new_count < 3 || new_count > (size_t(num_indices) * 85) / 100) {
            return {};
        }
        const size_t out_bytes = new_count * (is_index16 ? 2 : 4);
        if (used_bytes + out_bytes > MaxBytes) return {};

        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = out_bytes;
        bci.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VkBuffer raw_buf = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        VmaAllocationInfo ainfo{};
        if (vmaCreateBuffer(instance.GetAllocator(), &bci, &aci, &raw_buf, &alloc, &ainfo) != VK_SUCCESS ||
            !ainfo.pMappedData) {
            return {};
        }
        if (is_index16) {
            auto* dst = static_cast<u16*>(ainfo.pMappedData);
            for (size_t i = 0; i < new_count; ++i) dst[i] = u16(out32[i]);
        } else {
            std::memcpy(ainfo.pMappedData, out32.data(), out_bytes);
        }
        vmaFlushAllocation(instance.GetAllocator(), alloc, 0, out_bytes);
        allocs.push_back({raw_buf, alloc});
        used_bytes += out_bytes;
        return Result{vk::Buffer{raw_buf}, u32(new_count)};
    }

    std::unordered_map<Key, Result, KeyHash> cache;
    std::vector<std::pair<VkBuffer, VmaAllocation>> allocs;
    size_t used_bytes = 0;
    size_t good_meshes = 0;
    u32 builds_this_window = 0;
    u64 hits = 0, orig_tris = 0, lod_tris = 0;
};

} // namespace Vulkan
