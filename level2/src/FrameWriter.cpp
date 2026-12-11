#include "sci/l2/FrameWriter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "sci/l2/Dealias.h"

namespace sci::l2 {

FrameWriteResult write_rda_frames(FrameStorageManager& storage, const RadarFrame& frame,
                                  const std::string& station, const std::string& product,
                                  const std::string& timestamp, bool save_tilts, bool save_volume,
                                  const std::function<bool()>& should_stop) {
    FrameWriteResult result;
    auto is_stopped = [&]() { return should_stop && should_stop(); };
    if (frame.available_tilts.empty()) return result;

    std::vector<float> sorted_tilts = frame.available_tilts;
    std::sort(sorted_tilts.begin(), sorted_tilts.end());

    const uint16_t vol_num_rays = 720;
    const float vol_res_factor = 2.0f;
    const uint16_t vol_num_gates = frame.ngates;
    const uint16_t vol_num_tilts = static_cast<uint16_t>(sorted_tilts.size());
    
    if (vol_num_gates == 0 || frame.gate_spacing_meters <= 0) return result;
    
    // Safety: limit allocation size (16-bit grid, 2 bytes per cell)
    size_t total_elements = static_cast<size_t>(vol_num_tilts) * vol_num_rays * vol_num_gates;
    if (total_elements > 100000000) {
        return result;
    }

    // Every moment is stored 16-bit with its range in the
    // frame metadata, so CC/ZDR/velocity keep native precision.
    const auto params = get_quant_params(product);
    const ValueEncoding encoding{16, params.value_min, params.value_max};
    const bool is_velocity = (product == "velocity");

    std::vector<uint16_t> vol_grid(total_elements, 0);
    std::vector<uint16_t> grid_2d;
    std::vector<uint8_t> bitmask_bytes;
    std::vector<uint8_t> value_bytes;

    // Pack non-zero levels: MSB-first presence bitmask plus
    // little-endian 16-bit values in cell order.
    auto pack = [&](const std::vector<uint16_t>& grid) {
        bitmask_bytes.assign((grid.size() + 7) / 8, 0);
        value_bytes.clear();
        for (size_t c = 0; c < grid.size(); ++c) {
            if (grid[c] == 0) continue;
            bitmask_bytes[c / 8] |= static_cast<uint8_t>(1u << (7 - (c % 8)));
            value_bytes.push_back(static_cast<uint8_t>(grid[c] & 0xFF));
            value_bytes.push_back(static_cast<uint8_t>(grid[c] >> 8));
        }
    };

    for (size_t tilt_idx = 0; tilt_idx < sorted_tilts.size(); ++tilt_idx) {
        if (is_stopped()) break;
        const float tilt = sorted_tilts[tilt_idx];

        // One sweep per tilt. Split cuts and SAILS repeat an
        // elevation; merging them (the old per-gate max) mixed
        // scan times and biased velocity high. Use the sweep
        // with the most gates of this moment, earliest on ties
        // so it matches the volume timestamp.
        int best = -1;
        size_t most_bins = 0;
        for (const auto& sweep : frame.sweeps) {
            if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg) {
                most_bins = std::max(most_bins, sweep.bins.size());
            }
        }
        for (size_t si = 0; si < frame.sweeps.size() && most_bins > 0; ++si) {
            const auto& sweep = frame.sweeps[si];
            if (std::abs(sweep.elevation_deg - tilt) <= kTiltMatchDeg &&
                sweep.bins.size() * 10 >= most_bins * 9) {
                best = static_cast<int>(si);
                break;
            }
        }
        if (best < 0) continue;

        const RadarFrame::Sweep* sweep = &frame.sweeps[best];
        RadarFrame::Sweep dealiased;
        if (is_velocity) {
            dealiased = *sweep;
            dealias_sweep(dealiased, frame.gate_spacing_meters, frame.first_gate_meters);
            sweep = &dealiased;
        }

        const uint16_t num_rays = sweep->ray_count > 400 ? 720 : 360;
        const float resolution_factor = num_rays == 720 ? 2.0f : 1.0f;
        grid_2d.assign(static_cast<size_t>(num_rays) * vol_num_gates, 0);

        for (size_t j = 0; j + 2 < sweep->bins.size(); j += 3) {
            const float azimuth = sweep->bins[j];
            const float range = sweep->bins[j + 1];
            const uint16_t val = quantize_value16(sweep->bins[j + 2], params.value_min, params.value_max);

            const long gate_idx = std::lround((range - frame.first_gate_meters) / frame.gate_spacing_meters);
            if (gate_idx < 0 || gate_idx >= static_cast<long>(vol_num_gates)) continue;

            int ray_idx_2d = static_cast<int>(std::floor(azimuth * resolution_factor + 0.01f)) % num_rays;
            if (ray_idx_2d < 0) ray_idx_2d += num_rays;
            grid_2d[static_cast<size_t>(ray_idx_2d) * vol_num_gates + gate_idx] = val;

            int ray_idx_3d = static_cast<int>(std::floor(azimuth * vol_res_factor + 0.01f)) % vol_num_rays;
            if (ray_idx_3d < 0) ray_idx_3d += vol_num_rays;
            const size_t tilt_base = static_cast<size_t>(tilt_idx) * vol_num_rays * vol_num_gates;
            vol_grid[tilt_base + static_cast<size_t>(ray_idx_3d) * vol_num_gates + gate_idx] = val;
            if (resolution_factor < 1.5f) {
                // 1-degree sweep in the 0.5-degree volume: fill the
                // neighbouring half-degree ray if nothing owns it.
                const int adjacent_ray = (ray_idx_3d + 1) % vol_num_rays;
                uint16_t& adj = vol_grid[tilt_base + static_cast<size_t>(adjacent_ray) * vol_num_gates + gate_idx];
                if (adj == 0) adj = val;
            }
        }

        if (is_stopped()) break;

        if (save_tilts) {
            pack(grid_2d);
            if (storage.save_frame_bitmask(station, product, timestamp, tilt, num_rays, vol_num_gates, frame.gate_spacing_meters, frame.first_gate_meters, bitmask_bytes, value_bytes, frame.dualpol_meta, false, encoding)) {
                ++result.tilts;
            }
        }
    }

    if (is_stopped()) return result;

    if (save_volume) {
        pack(vol_grid);
        if (!value_bytes.empty() && !is_stopped()) {
            result.volume = storage.save_volumetric_bitmask(station, product, timestamp, sorted_tilts, vol_num_rays, vol_num_gates, frame.gate_spacing_meters, frame.first_gate_meters, bitmask_bytes, value_bytes, frame.dualpol_meta, false, encoding);
        }
    }

    return result;
}

} // namespace sci::l2
