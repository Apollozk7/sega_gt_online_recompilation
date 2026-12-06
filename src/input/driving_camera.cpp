#include "input/xbox_input.h"
#include "input/driver_camera.h"
#include "xbox/memory.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

namespace
{
bool readable_guest_span(XboxVirtualMemory& memory, uint32_t addr, uint32_t bytes)
{
    if (addr < 0x10000u || addr >= 0xf0000000u || uint64_t(addr) + bytes > 0xf0000000ull)
        return false;
    if (addr >= 0x80000000u && addr < 0x84000000u)
    {
        uint32_t checked = 0;
        return uint64_t(addr) + bytes <= 0x84000000ull &&
               memory.try_dma_address(addr - 0x80000000u, bytes, checked);
    }
    return true;
}

bool estimate_hood_mount_from_mesh(Cpu& cpu, XboxVirtualMemory& memory, uint32_t model_id,
                                   float ride_height_y, float front_z, float near_z,
                                   float& out_y, float& out_z, float& out_tilt)
{
    if (model_id >= 512u) return false;
    const uint32_t lod_entry = model_id * 0xecu + 0x3e406cu;
    if (!readable_guest_span(memory, lod_entry, 4u)) return false;
    const uint32_t lod0_idx = cpu.rd32(lod_entry);
    if (lod0_idx >= 0x8000u) return false;
    const uint32_t slot_addr = 0x55d8f8u + lod0_idx * 8u;
    if (!readable_guest_span(memory, slot_addr, 8u)) return false;
    if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return false;
    const uint32_t model_ptr = cpu.rd32(slot_addr);
    if (!model_ptr || !readable_guest_span(memory, model_ptr, 0x2cu)) return false;
    const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
    const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
    if (mat_count <= 0 || mat_count > 512 || !mat_array ||
        !readable_guest_span(memory, mat_array, uint32_t(mat_count) * 0xe8u))
        return false;

    // Sample the continuous upper envelope of opaque body triangles along Z in car chassis meters.
    // FUN_00032910 renders car body models with S(0.1) * T(0, ride_height_y, 0) * (body + 0x100).
    constexpr int k_bins = 64;
    const float z_lo = -0.60f;
    const float z_hi = std::clamp(front_z > 0.8f ? front_z + 0.35f : 2.80f, 1.80f, 3.20f);
    const float inv_dz = float(k_bins) / (z_hi - z_lo);
    std::array<float, k_bins> bin_top{};
    std::array<float, k_bins> bin_roof{}; // excludes narrow |x|<0.05m centerline so roof whip antennas don't skew roof height
    bin_top.fill(-1e9f);
    bin_roof.fill(-1e9f);
    float body_z_max = -1e9f;
    unsigned tri_samples = 0;

    auto record_point = [&](float cx, float cy, float cz)
    {
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cz)) return;
        if (std::abs(cx) > 1.5f || cy < 0.05f || cy > 2.2f || cz < -3.5f || cz > 3.5f) return;
        if (std::abs(cx) <= 0.55f && cz > body_z_max) body_z_max = cz;
        if (std::abs(cx) > 0.44f || cz < z_lo || cz >= z_hi) return;
        const int b = std::clamp(int((cz - z_lo) * inv_dz), 0, k_bins - 1);
        if (cy > bin_top[b]) bin_top[b] = cy;
        if (std::abs(cx) >= 0.06f && cy > bin_roof[b]) bin_roof[b] = cy;
        ++tri_samples;
    };

    auto sample_tri = [&](const std::array<float, 3>& a, const std::array<float, 3>& b, const std::array<float, 3>& c)
    {
        // Quick reject triangles completely outside the hood corridor.
        if ((a[0] < -0.46f && b[0] < -0.46f && c[0] < -0.46f) ||
            (a[0] >  0.46f && b[0] >  0.46f && c[0] >  0.46f))
            return;
        // Sample 4x4 barycentric grid across each triangle so large low-poly hood/roof faces
        // populate every Z slice cleanly without gaps.
        constexpr int k_steps = 4;
        for (int i = 0; i <= k_steps; ++i)
        {
            for (int j = 0; j <= k_steps - i; ++j)
            {
                const float u = float(i) / float(k_steps);
                const float v = float(j) / float(k_steps);
                const float w = 1.f - u - v;
                record_point(u * a[0] + v * b[0] + w * c[0],
                             u * a[1] + v * b[1] + w * c[1],
                             u * a[2] + v * b[2] + w * c[2]);
            }
        }
    };

    for (int32_t mi = 0; mi < mat_count; ++mi)
    {
        const uint32_t mat = mat_array + uint32_t(mi) * 0xe8u;
        const uint32_t mat_flags = cpu.rd32(mat + 4u);
        // Skip additive passes and translucent glass/decals (sorted pass without explicit alpha-test).
        if (mat_flags & 0x400000u) continue;
        if ((mat_flags & 0x7800u) == 0x0800u) continue;
        if ((mat_flags & 0x40u) != 0u && (mat_flags & 0x10000u) == 0u) continue;

        const int32_t mesh_count = static_cast<int32_t>(cpu.rd32(mat + 0x78u));
        const uint32_t mesh_array = cpu.rd32(mat + 0x7cu);
        if (mesh_count <= 0 || mesh_count > 256 || !mesh_array ||
            !readable_guest_span(memory, mesh_array, uint32_t(mesh_count) * 0x48u))
            continue;

        for (int32_t ji = 0; ji < mesh_count; ++ji)
        {
            const uint32_t m = mesh_array + uint32_t(ji) * 0x48u;
            if (cpu.rd32(m + 8u) == 0u) continue;
            const uint32_t mflags = cpu.rd32(m);
            const uint32_t topo_sel = mflags & 3u;
            const uint32_t prim_count = cpu.rd32(m + 0x34u);
            if (prim_count == 0u || prim_count > 65536u) continue;
            const uint32_t index_count = (topo_sel == 2u) ? (prim_count * 3u) : (prim_count + 2u);
            const bool alternate = (cpu.rd32(m + 0x14u) == UINT32_MAX);
            const uint32_t vb_obj = cpu.rd32(m + (alternate ? 0x38u : 0x20u));
            const uint32_t ib_obj = cpu.rd32(m + (alternate ? 0x3cu : 0x24u));
            const uint32_t stride = cpu.rd32(m + 0x2cu);
            if (!vb_obj || !ib_obj || stride < 12u || stride > 256u ||
                !readable_guest_span(memory, vb_obj, 8u) || !readable_guest_span(memory, ib_obj, 8u))
                continue;

            const uint32_t vb_off = cpu.rd32(vb_obj + 4u);
            const uint32_t ib_base = cpu.rd32(ib_obj + 4u);
            const uint32_t idx_start = alternate ? 0u : cpu.rd32(m + 0x18u);
            const uint64_t ib_addr64 = uint64_t(ib_base) + uint64_t(idx_start) * 2u;
            const uint32_t ib_bytes = index_count * 2u;
            if (ib_addr64 < 0x10000ull || ib_addr64 + ib_bytes > 0xf0000000ull) continue;
            const uint32_t ib_guest = uint32_t(ib_addr64);
            if (!readable_guest_span(memory, ib_guest, ib_bytes)) continue;
            const auto* idx_src = reinterpret_cast<const uint16_t*>(cpu.host(ib_guest));

            uint32_t min_v = UINT32_MAX, max_v = 0u;
            for (uint32_t k = 0; k < index_count; ++k)
            {
                if (idx_src[k] < min_v) min_v = idx_src[k];
                if (idx_src[k] > max_v) max_v = idx_src[k];
            }
            if (min_v > max_v) continue;

            const uint8_t* vb_span_src = nullptr;
            const uint64_t span_off = uint64_t(min_v) * stride;
            const uint64_t span_bytes64 = uint64_t(max_v - min_v + 1u) * stride;
            if (span_bytes64 > (64u << 20)) continue;
            const uint32_t span_bytes = uint32_t(span_bytes64);
            const bool vb_is_virtual = vb_off >= 0x80000000u;
            if (vb_is_virtual)
            {
                const uint64_t vb_addr64 = uint64_t(vb_off) + span_off;
                if (vb_addr64 >= 0xf0000000ull || vb_addr64 + span_bytes > 0xf0000000ull) continue;
                const uint32_t vb_guest = uint32_t(vb_addr64);
                if (!readable_guest_span(memory, vb_guest, span_bytes)) continue;
                vb_span_src = cpu.host(vb_guest);
            }
            else if (vb_off >= 0x10000u && vb_off < 0x600000u && span_off + span_bytes <= 0x600000u)
            {
                // Direct flat guest buffer (used by synthetic tests and non-DMA allocations).
                vb_span_src = cpu.host(vb_off + uint32_t(span_off));
            }
            else
            {
                const uint64_t span_phys64 = uint64_t(vb_off) + span_off;
                if (span_phys64 + span_bytes > (64u << 20)) continue;
                uint32_t vb_guest = 0;
                if (memory.try_dma_address(uint32_t(span_phys64), span_bytes, vb_guest) &&
                    readable_guest_span(memory, vb_guest, span_bytes))
                {
                    vb_span_src = cpu.host(vb_guest);
                }
            }

            auto fetch_pos = [&](uint16_t vi, std::array<float, 3>& out_p) -> bool
            {
                const uint8_t* ptr = nullptr;
                if (vb_span_src)
                {
                    ptr = vb_span_src + size_t(vi - min_v) * stride;
                }
                else if (!vb_is_virtual)
                {
                    const uint64_t v_phys64 = uint64_t(vb_off) + uint64_t(vi) * stride;
                    if (v_phys64 + 12u > (64u << 20)) return false;
                    uint32_t vg = 0;
                    if (!memory.try_dma_address(uint32_t(v_phys64), 12u, vg) || !readable_guest_span(memory, vg, 12u))
                        return false;
                    ptr = cpu.host(vg);
                }
                if (!ptr) return false;
                float vx = 0.f, vy = 0.f, vz = 0.f;
                std::memcpy(&vx, ptr, 4);
                std::memcpy(&vy, ptr + 4, 4);
                std::memcpy(&vz, ptr + 8, 4);
                out_p = {vx * 0.1f, vy * 0.1f + ride_height_y, vz * 0.1f};
                return true;
            };

            if (topo_sel == 2u)
            {
                for (uint32_t t = 0; t + 2u < index_count; t += 3u)
                {
                    std::array<float, 3> p0{}, p1{}, p2{};
                    if (fetch_pos(idx_src[t], p0) && fetch_pos(idx_src[t + 1u], p1) && fetch_pos(idx_src[t + 2u], p2))
                        sample_tri(p0, p1, p2);
                }
            }
            else
            {
                for (uint32_t t = 0; t + 2u < index_count; ++t)
                {
                    const uint16_t i0 = idx_src[t], i1 = idx_src[t + 1u], i2 = idx_src[t + 2u];
                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                    std::array<float, 3> p0{}, p1{}, p2{};
                    if (fetch_pos(i0, p0) && fetch_pos(i1, p1) && fetch_pos(i2, p2))
                        sample_tri(p0, p1, p2);
                }
            }
        }
    }

    if (tri_samples < 16u || body_z_max < 1.0f) return false;
    const float z_front = body_z_max;
    const float bin_w = (z_hi - z_lo) / float(k_bins);
    const auto bin_z = [&](int b) { return z_lo + (float(b) + 0.5f) * bin_w; };
    const auto z_to_bin = [&](float z) { return std::clamp(int((z - z_lo) * inv_dz), 0, k_bins - 1); };

    // Fill any isolated empty interior bin by linear interpolation between populated neighbors.
    for (int b = 1; b < k_bins - 1; ++b)
    {
        if (bin_top[b] < -1e8f)
        {
            int l = b - 1, r = b + 1;
            while (l >= 0 && bin_top[l] < -1e8f) --l;
            while (r < k_bins && bin_top[r] < -1e8f) ++r;
            if (l >= 0 && r < k_bins && (r - l) <= 4)
            {
                const float t = float(b - l) / float(r - l);
                bin_top[b] = bin_top[l] * (1.f - t) + bin_top[r] * t;
            }
        }
    }

    // Measure cabin roof height (ignoring narrow centerline antennas) and nose height.
    float y_roof = -1e9f;
    int roof_front_bin = z_to_bin(0.0f);
    const int b_cabin_end = z_to_bin(z_front * 0.40f);
    for (int b = 0; b <= b_cabin_end; ++b)
    {
        const float y = bin_roof[b] > -1e8f ? bin_roof[b] : bin_top[b];
        if (y > y_roof) y_roof = y;
    }
    if (y_roof < 0.4f) return false;

    const int b_nose = z_to_bin(z_front * 0.90f);
    float y_nose = -1e9f;
    for (int b = (std::max)(0, b_nose - 2); b <= (std::min)(k_bins - 1, b_nose + 1); ++b)
    {
        if (bin_top[b] > y_nose) y_nose = bin_top[b];
    }
    if (y_nose < 0.15f) y_nose = y_roof - 0.45f;

    const float drop = (std::max)(0.20f, y_roof - y_nose);
    for (int b = 0; b <= b_cabin_end; ++b)
    {
        const float y = bin_roof[b] > -1e8f ? bin_roof[b] : bin_top[b];
        if (y >= y_roof - 0.08f * drop) roof_front_bin = b;
    }

    // Walk forward from the front edge of the roof down the windshield to find the cowl inflection
    // where the silhouette drops below the windshield midline and flattens onto the hood deck.
    float z_cowl = z_front * 0.28f;
    const int b_search_end = z_to_bin(z_front * 0.58f);
    for (int b = roof_front_bin + 1; b <= b_search_end; ++b)
    {
        if (bin_top[b] < -1e8f) continue;
        const bool below_windshield = bin_top[b] <= y_roof - 0.42f * drop;
        const int bn = (std::min)(k_bins - 1, b + 2);
        const float slope = (bin_top[bn] > -1e8f)
            ? ((bin_top[bn] - bin_top[b]) / (std::max)(0.04f, float(bn - b) * bin_w))
            : 0.f;
        if (below_windshield && slope > -0.42f)
        {
            z_cowl = bin_z(b);
            break;
        }
    }

    // Place the camera cleanly just ahead of the cowl / base of windshield so A-pillars and glass
    // sit behind the eye while most of the hood stretches ahead across the lower viewport.
    const float hood_z = std::clamp(z_cowl + 0.12f, z_front * 0.22f, z_front * 0.50f);
    const int b_hood_start = z_to_bin(hood_z - 0.05f);
    const int b_hood_end = z_to_bin(z_front);
    float y_hood_near = -1e9f;
    for (int b = (std::max)(0, b_hood_start); b <= (std::min)(k_bins - 1, b_hood_start + 3); ++b)
    {
        if (bin_top[b] > y_hood_near) y_hood_near = bin_top[b];
    }
    float y_hood_max = y_hood_near;
    for (int b = (std::max)(0, b_hood_start); b <= b_hood_end; ++b)
    {
        if (bin_top[b] > y_hood_max) y_hood_max = bin_top[b];
    }
    if (y_hood_near < 0.15f) y_hood_near = y_nose + 0.15f;
    if (y_hood_max < y_hood_near) y_hood_max = y_hood_near;

    // Keep the eye low above the hood deck while clearing hood scoops and the near clip plane.
    const float min_clear = (std::max)(0.15f, std::clamp(near_z, 0.05f, 0.45f) * 0.62f);
    float hood_y = (std::max)(y_hood_near + min_clear, y_hood_max + 0.12f);
    if (y_hood_max <= y_roof)
        hood_y = (std::min)(hood_y, y_roof + 0.02f);

    // Adapt downward pitch to the car's actual hood slope so the front nose frames cleanly
    // in the lower ~20% of the viewport on both steep mid-engine bonnets and long flat hoods.
    const float z_nose = z_front * 0.92f;
    const float nose_angle = std::atan2((std::max)(0.05f, hood_y - y_nose), (std::max)(0.35f, z_nose - hood_z));
    constexpr float k_deg = 3.14159265358979323846f / 180.f;
    const float tilt = std::clamp(nose_angle - 13.5f * k_deg, 1.5f * k_deg, 6.5f * k_deg);

    out_y = hood_y;
    out_z = hood_z;
    out_tilt = tilt;
    return true;
}
} // namespace

// The retail camera controller selects the normal three-view list at 0x15650.
void XboxInput::camera(Cpu& cpu, XboxVirtualMemory& memory, std::ostream& log)
{
    const auto actor = cpu.eip == 0x2fe10u ? cpu.r[1] : cpu.r[6];
    if (!actor || cpu.rd32(0x52326cu) == 5u) return;
    const uint32_t split = cpu.rd32(0x4e42e8u);
    const uint32_t players = cpu.rd32(0x523270u);
    const uint32_t max_slots = split == 0u ? 1u : (std::min)(players, 4u);
    uint32_t slot = 4u;
    for (uint32_t i = 0; i < max_slots; ++i)
    {
        if (actor == cpu.rd32(0x4aad78u + i * 4u))
        {
            slot = i;
            break;
        }
    }
    if (slot >= 4u) return;
    const uint32_t body = cpu.rd32(actor + 0x1e8u);
    uint32_t expected_slot = slot;
    if (split == 0u && (cpu.rd32(0x4e4300u) & 0x200u) != 0u)
    {
        const int8_t local_slot = static_cast<int8_t>(cpu.rd8(0x59af3cu));
        if (local_slot >= 0 && local_slot < 16)
        {
            expected_slot = static_cast<uint32_t>(local_slot);
        }
    }
    if (!body || body != cpu.rd32(0x4e3f38u + expected_slot * 4u)) return;
    bool hood = false, orbit = false;
    int fov = 56, speed_fov = 0, chase_stiffness = 0, look_to_apex = 0;
    float chase_distance = 0.0f, chase_height = 0.0f;
    int16_t axes[2]{};
    {
        std::lock_guard guard(lock);
        hood = hood_enabled;
        orbit = orbit_enabled;
        fov = camera_fov;
        speed_fov = camera_speed_fov;
        chase_distance = camera_chase_distance;
        chase_height = camera_chase_height;
        chase_stiffness = camera_chase_stiffness;
        look_to_apex = camera_look_to_apex;
        std::memcpy(axes, ports[slot].report.data() + 14, sizeof(axes));
    }
    if (cpu.eip == 0x2260bu)
    {
        const auto mode = cpu.rd32(actor + 0x770u);
        if (mode == 2u || mode == 3u)
        {
            const float orig_h = cpu.rdf32(0x2e33f8u + mode * 0x20u + 4u);
            const float orig_d = cpu.rdf32(0x2e33f8u + mode * 0x20u + 8u);
            if (std::isfinite(orig_h) && std::isfinite(orig_d))
            {
                const float tuned_h = std::abs(chase_height) > 0.0005f
                    ? std::clamp(orig_h + chase_height, 0.1f, 3.0f)
                    : orig_h;
                const float tuned_d = std::abs(chase_distance) > 0.0005f
                    ? std::clamp(orig_d + chase_distance, 2.5f, 12.0f)
                    : orig_d;
                cpu.wrf32(actor + 0x738u, tuned_h);
                cpu.wrf32(actor + 0x73cu, tuned_d);
            }
        }
        return;
    }
    if (cpu.eip == 0x22658u)
    {
        if (chase_stiffness > 0)
        {
            const auto mode = cpu.rd32(actor + 0x770u);
            if (mode == 2u || mode == 3u)
            {
                // Original chase camera at 0x22666 advances yaw by delta * 0.04f.
                // Pre-stepping current yaw by (alpha - 0.04) / 0.96 yields exact total step alpha.
                const float alpha = std::clamp(0.04f * std::pow(25.0f, float(chase_stiffness) * 0.1f), 0.04f, 1.0f);
                const float pre_step = (alpha - 0.04f) / 0.96f;
                const int16_t target_yaw = int16_t(cpu.rd16(cpu.r[4] + 0x34u));
                const int16_t curr_yaw = int16_t(cpu.rd16(actor + 0x120u));
                const int16_t delta = int16_t(target_yaw - curr_yaw);
                const int32_t next_curr = int32_t(cpu.rd32(actor + 0x120u)) +
                                          int32_t(std::lround(float(delta) * pre_step));
                cpu.wr32(actor + 0x120u, uint32_t(next_curr));
            }
        }
        return;
    }
    if (cpu.eip == 0x15655)
    {
        if (split != 0u || slot != 0u) return;
        if (hood)
        {
            if (!hood_list)
            {
                hood_list = memory.allocate_pool(cpu, 16);
                if (!hood_list) throw std::runtime_error("Cannot allocate the extended race camera list");
                std::memcpy(cpu.host(hood_list), cpu.host(0x2e3c68), 12);
                cpu.wr32(hood_list + 12, 1); // Use the driver-view renderer for the bonnet.
            }
            cpu.wr32(actor + 0x988, hood_list);
            cpu.wr32(actor + 0x98c, 4);
        }
        else
        {
            if (hood_list && cpu.rd32(actor + 0x988) == hood_list)
            {
                cpu.wr32(actor + 0x988, 0x2e3c68);
                cpu.wr32(actor + 0x98c, 3);
            }
            if (cpu.rd32(actor + 0x774) >= 3)
            {
                cpu.wr32(actor + 0x774, 0);
                cpu.wr32(actor + 0x778, cpu.rd32(0x2e3c68));
            }
        }
        return;
    }
    const auto mode = cpu.rd32(actor + 0x770);
    const bool hood_active = (mode == 1u || (hood_visibility_actor == actor && mode == 2u)) &&
                             cpu.rd32(actor + 0x774u) == 3u;
    // Lock the hood camera rigidly to body + 0x100 (exact same-frame car-to-world matrix used by
    // FUN_00032910) at both 0x17657 (update) and 0x2fe10 (render view build), skipping mirror (8)
    // and split-screen passes. Zeroes bumper suspension bob, ground clamp, and random camera shake.
    if (split == 0u && slot == 0u && hood && hood_active &&
        cpu.rd32(0x5230d0u) != 8u && cpu.rd32(0x4e42f4u) == 0u)
    {
        const float front_z = cpu.rdf32(body + 0x44cu);
        const uint32_t model_id = cpu.rd32(body + 0x60u);
        const uint32_t profile = cpu.rd32(body + 0x6cu);
        float ride_height_y = 0.f;
        if (profile && readable_guest_span(memory, profile, 0x38u))
        {
            const float rh = cpu.rdf32(profile + 0x34u);
            if (std::isfinite(rh) && rh > -1.0f && rh < 2.0f) ride_height_y = rh;
        }
        float near_z = cpu.rdf32(actor + 0x5cu);
        if (!std::isfinite(near_z) || near_z <= 0.01f || near_z > 1.5f) near_z = 0.2f;

        const uint64_t cache_key = (uint64_t(model_id) << 32) |
            uint32_t(std::clamp(int(std::lround(ride_height_y * 1000.f)) + 10000, 0, 30000));
        HoodMount mount{};
        const auto cached = hood_mount_cache.find(cache_key);
        if (cached != hood_mount_cache.end())
        {
            mount = cached->second;
        }
        else if (estimate_hood_mount_from_mesh(cpu, memory, model_id, ride_height_y, front_z, near_z,
                                               mount.y, mount.z, mount.tilt))
        {
            mount.from_mesh = true;
            hood_mount_cache.emplace(cache_key, mount);
        }
        else
        {
            const uint32_t car_slot = cpu.rd32(actor + 0x1e0u);
            const uint32_t car_id = car_slot < 16u ? cpu.rd32(0x523338u + car_slot * 4u) : 0u;
            const auto read_driver_offset = [&](uint32_t id) -> std::array<float, 3>
            {
                const uint32_t meta = cpu.rd32(0x2adc50u + id * 4u);
                const uint32_t flag = (meta && (cpu.rd8(meta + 8u) & 8u)) ? 1u : 0u;
                const uint32_t base = 0x2a3bc0u + id * 12u;
                const uint32_t add = 0x4062f8u + flag * 0x48u;
                return {cpu.rdf32(base) + cpu.rdf32(add),
                        cpu.rdf32(base + 4u) + cpu.rdf32(add + 4u),
                        cpu.rdf32(base + 8u) + cpu.rdf32(add + 8u)};
            };
            const auto driver = read_driver_offset(car_id);
            mount.y = driver[1] + 0.14f;
            mount.z = std::clamp(front_z * 0.28f, 0.35f, (std::max)(0.45f, front_z * 0.42f));
            mount.tilt = 4.0f * (3.14159265358979323846f / 180.f);
        }

        // Verify body + 0x100 holds a valid orthonormal car-to-world matrix.
        std::array<float, 16> car_m{};
        bool valid_car_m = true;
        for (unsigned i = 0; i < 16u; ++i)
        {
            car_m[i] = cpu.rdf32(body + 0x100u + i * 4u);
            if (!std::isfinite(car_m[i])) { valid_car_m = false; break; }
        }
        if (valid_car_m)
        {
            for (unsigned r = 0; r < 3u; ++r)
            {
                const float len = std::sqrt(car_m[r * 4] * car_m[r * 4] +
                                            car_m[r * 4 + 1] * car_m[r * 4 + 1] +
                                            car_m[r * 4 + 2] * car_m[r * 4 + 2]);
                if (len < 0.9f || len > 1.1f) { valid_car_m = false; break; }
            }
        }
        if (valid_car_m)
        {
            const auto pose = sgt::rigid_hood_camera_pose(car_m, mount.y, mount.z, mount.tilt);
            for (unsigned i = 0; i < 3u; ++i)
            {
                cpu.wrf32(actor + 0x10u + 4u * i, pose.position[i]);
                cpu.wr32(actor + 0x1cu + 4u * i, uint32_t(pose.angles[i]));
                // Zero independent speed/acceleration camera shake (pos + angles) so the hood never jitters.
                cpu.wrf32(actor + 0x2cu + 4u * i, 0.f);
                cpu.wr32(actor + 0x38u + 4u * i, 0u);
            }
            if (cpu.eip == 0x2fe10u && std::abs(apex_angle[slot]) > 0.00001f)
            {
                constexpr float tau = 6.28318530718f;
                cpu.wr32(actor + 0x20u,
                         cpu.rd32(actor + 0x20u) + int(std::lround(apex_angle[slot] * 65536.f / tau)));
            }
            if (verify_camera && !hood_reported)
            {
                log << "Fourth camera locked rigidly to car chassis at y=" << mount.y
                    << " z=" << mount.z << " (" << (mount.from_mesh ? "mesh" : "fallback") << ").\n" << std::flush;
                hood_reported = true;
            }
        }
    }
    if (cpu.eip == 0x2fe10u) return;

    constexpr float tau = 6.28318530718f;
    const float hz = float((std::max)(1u, cpu.rd32(0x4e4320u)));
    const float dt = 1.f / hz;
    const bool forward_driving_mode = mode == 1u || mode == 2u || mode == 3u;
    const bool driving_mode = forward_driving_mode || mode == 0x21u || mode == 0x22u;
    if (tuning_actor[slot] != actor)
    {
        tuning_actor[slot] = actor;
        speed_fov_smooth[slot] = 0.f;
        apex_angle[slot] = 0.f;
        has_prev_car_yaw[slot] = false;
    }

    const float forward_mps = (std::max)(0.f, cpu.rdf32(body + 0x424u)) * hz;
    if (driving_mode)
    {
        float target_boost = 0.f;
        if (speed_fov > 0 && forward_driving_mode)
        {
            const float t = std::clamp((forward_mps - 15.f) / 60.f, 0.f, 1.f);
            const float smooth_t = t * t * (3.f - 2.f * t);
            target_boost = float(speed_fov) * smooth_t;
        }
        speed_fov_smooth[slot] += (target_boost - speed_fov_smooth[slot]) * (1.f - std::exp(-6.f * dt));
        if (speed_fov_smooth[slot] < 0.001f)
            speed_fov_smooth[slot] = 0.f;

        if (fov != 56 || speed_fov_smooth[slot] > 0.f)
        {
            const float base_fov = cpu.rdf32(actor + 0x28u);
            if (std::isfinite(base_fov) && base_fov > 5.f && base_fov < 140.f)
            {
                const float fov_scale = float(std::clamp(fov, 40, 85)) / 56.f;
                const float split_scale = split == 1u ? 0.5f : 1.f;
                const float min_fov = split == 1u ? 18.f : 35.f;
                const float max_fov = split == 1u ? 52.f : 95.f;
                const float tuned_fov = std::clamp(
                    base_fov * fov_scale + speed_fov_smooth[slot] * split_scale, min_fov, max_fov);
                cpu.wrf32(actor + 0x28u, tuned_fov);
            }
        }
    }
    else
    {
        speed_fov_smooth[slot] = 0.f;
    }

    if (!orbit || orbit_actor[slot] != actor || (mode != 2 && mode != 3)) orbit_angle[slot] = 0;
    orbit_actor[slot] = actor;
    if (orbit && (mode == 2 || mode == 3))
    {
        const float x = axes[0] / 32767.f, y = axes[1] / 32767.f;
        const float weight = std::clamp((std::hypot(x, y) - .15f) / .85f, 0.f, 1.f);
        const float target = weight ? -std::atan2(x, y) * weight : 0;
        orbit_angle[slot] = std::remainder(orbit_angle[slot] + std::remainder(target - orbit_angle[slot], tau) *
                                           (1.f - std::exp(-18.f * dt)), tau);
        if (std::abs(orbit_angle[slot]) < .00001f)
        {
            orbit_angle[slot] = 0;
        }
        else
        {
            if (verify_camera && !orbit_reported && std::abs(orbit_angle[slot]) > .1f)
            {
                log << "Right stick rotated the exterior camera by " << orbit_angle[slot] << " radians.\n" << std::flush;
                orbit_reported = true;
            }
            const float cx = cpu.rdf32(body + 0x2c0), cz = cpu.rdf32(body + 0x2c8);
            const float dx = cpu.rdf32(actor + 0x10) - cx, dz = cpu.rdf32(actor + 0x18) - cz;
            const float sine = std::sin(orbit_angle[slot]), cosine = std::cos(orbit_angle[slot]);
            cpu.wrf32(actor + 0x10, cx + cosine * dx + sine * dz);
            cpu.wrf32(actor + 0x18, cz - sine * dx + cosine * dz);
            cpu.wr32(actor + 0x20, cpu.rd32(actor + 0x20) + int(std::lround(orbit_angle[slot] * 65536.f / tau)));
        }
    }

    const float car_yaw = cpu.rdf32(body + 0x2d0u);
    float dyaw = 0.f;
    if (std::isfinite(car_yaw))
    {
        if (has_prev_car_yaw[slot])
        {
            dyaw = std::remainder(car_yaw - prev_car_yaw[slot], tau);
            if (std::abs(dyaw) > 0.35f)
                dyaw = 0.f;
        }
        prev_car_yaw[slot] = car_yaw;
        has_prev_car_yaw[slot] = true;
    }
    float target_apex = 0.f;
    if (look_to_apex > 0 && forward_driving_mode && std::abs(orbit_angle[slot]) <= 0.02f)
    {
        const float speed_gate = std::clamp((forward_mps - 4.f) / 14.f, 0.f, 1.f);
        const float turn_norm = std::clamp((dyaw * hz) / 0.9f, -1.f, 1.f);
        const float max_rad = float(std::clamp(look_to_apex, 0, 15)) * (3.14159265358979323846f / 180.f);
        target_apex = turn_norm * speed_gate * max_rad;
    }
    apex_angle[slot] += (target_apex - apex_angle[slot]) * (1.f - std::exp(-7.f * dt));
    if (std::abs(apex_angle[slot]) < 0.00001f)
        apex_angle[slot] = 0.f;
    if (apex_angle[slot] != 0.f && forward_driving_mode)
    {
        cpu.wr32(actor + 0x20u,
                 cpu.rd32(actor + 0x20u) + int(std::lround(apex_angle[slot] * 65536.f / tau)));
    }
}

void XboxInput::car_visibility(Cpu& cpu, std::ostream&)
{
    if (cpu.eip == 0x6a3edu)
    {
        if (hood_visibility_actor)
        {
            if (cpu.rd32(hood_visibility_actor + 0x770u) == 2u)
            {
                cpu.wr32(hood_visibility_actor + 0x770u, 1u);
            }
            hood_visibility_actor = 0;
        }
        return;
    }
    if (cpu.eip != 0x411f0u || cpu.rd32(0x5230d0u) != 5u || cpu.rd32(0x4e42e8u) != 0u || cpu.rd32(0x52326cu) == 5u)
    {
        return;
    }
    const auto actor = cpu.rd32(0x4aad78u);
    if (!actor || cpu.rd32(actor + 0x1e8u) != cpu.rd32(0x4e3f38u) ||
        cpu.rd32(actor + 0x770u) != 1u || cpu.rd32(actor + 0x774u) != 3u)
    {
        return;
    }
    bool hood = false;
    {
        std::lock_guard guard(lock);
        hood = hood_enabled;
    }
    if (!hood)
    {
        return;
    }
    // FUN_000411f0 culls the player's own car when camera mode == 1; temporarily unmask it for the
    // main 3D pass (0x5230d0 == 5) while keeping the rear-view mirror (8) and look-back (0x21) hidden.
    cpu.wr32(actor + 0x770u, 2u);
    hood_visibility_actor = actor;
}

