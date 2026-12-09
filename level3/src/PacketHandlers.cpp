#include "leveliii/PacketHandlers.h"
#include <netinet/in.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace leveliii {

namespace {

// Level III start/delta angles are in tenths of a degree.  The .RDA consumer
// assumes ray i covers [i * 360 / rayCount, (i + 1) * 360 / rayCount), so a
// radial belongs in the beam containing its center, not the beam containing
// its leading edge and not simply its position in the file.
uint16_t BeamIndexForRadial(uint16_t start_angle, uint16_t delta_angle, uint16_t ray_count) {
    if (ray_count == 0) return 0;

    const double center = std::fmod((static_cast<double>(start_angle) +
                                     static_cast<double>(delta_angle) * 0.5) / 10.0,
                                    360.0);
    const double beam_width = 360.0 / static_cast<double>(ray_count);
    int beam = static_cast<int>(std::floor(center / beam_width));
    beam %= static_cast<int>(ray_count);
    if (beam < 0) beam += ray_count;
    return static_cast<uint16_t>(beam);
}

double BeamCenterError(uint16_t start_angle, uint16_t delta_angle,
                       uint16_t beam, uint16_t ray_count) {
    const double center = std::fmod((static_cast<double>(start_angle) +
                                     static_cast<double>(delta_angle) * 0.5) / 10.0,
                                    360.0);
    const double beam_center = (static_cast<double>(beam) + 0.5) *
                               (360.0 / static_cast<double>(ray_count));
    double error = std::fabs(center - beam_center);
    if (error > 180.0) error = 360.0 - error;
    return error;
}

void PlaceRadial(RadarFrame& frame, uint16_t start_angle, uint16_t delta_angle,
                 const std::vector<uint8_t>& src, std::vector<uint8_t>& filled,
                 std::vector<double>& best_error, uint8_t mask) {
    if (frame.ray_count == 0 || frame.gate_count == 0 || src.empty()) return;

    const uint16_t beam = BeamIndexForRadial(start_angle, delta_angle, frame.ray_count);
    const double error = BeamCenterError(start_angle, delta_angle, beam, frame.ray_count);

    // Normally every radial lands in a unique beam.  If rounding puts two in
    // the same beam, keep the one whose center is closest to the beam center.
    if (filled[beam] && error >= best_error[beam]) return;
    filled[beam] = 1;
    best_error[beam] = error;

    const size_t count = std::min(static_cast<size_t>(frame.gate_count), src.size());
    const size_t offset = static_cast<size_t>(beam) * frame.gate_count;
    std::copy(src.begin(), src.begin() + count, frame.data.begin() + offset);

    if (mask != 0) {
        for (size_t i = 0; i < count; ++i) {
            frame.data[offset + i] &= mask;
        }
    }
}

} // namespace

bool RadialPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 16;
}

bool RadialPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t first_bin, num_bins, i_center, j_center, range_scale, num_radials;
    is.read(reinterpret_cast<char*>(&first_bin), 2);
    is.read(reinterpret_cast<char*>(&num_bins), 2);
    is.read(reinterpret_cast<char*>(&i_center), 2);
    is.read(reinterpret_cast<char*>(&j_center), 2);
    is.read(reinterpret_cast<char*>(&range_scale), 2);
    is.read(reinterpret_cast<char*>(&num_radials), 2);

    frame.ray_count = ntohs(num_radials);
    frame.gate_count = ntohs(num_bins);

    uint16_t actual_range_scale = ntohs(range_scale);
    float multiplier = 0.001f;

    switch (ctx.product_code) {
        case 94:  // DR/N0Q
        case 99:  // DV/N0U
        case 153: // SDR
        case 154: // SDV
        case 155: // SDW
        case 159: // DZD
        case 161: // DCC
        case 163: // DKD
        case 165: // DHC
        case 176: // IPR
        case 177: // HHC
            multiplier = 0.00025f;
            break;
        case 180: // TDR
        case 182: // TDV
            multiplier = 0.00015f;
            break;
        case 186: // TZL
            multiplier = 0.0003f;
            break;
        case 20:  // N0R (some versions)
        case 25:  // N0Z
            multiplier = 0.00025f;
            break;
        case 134: // DVL
        case 135: // EET
            multiplier = 1.0f;
            break;
        default:
            multiplier = 0.001f;
            break;
    }

    // If range_scale is 1000 and multiplier is 0.00025, result is 0.25km
    frame.gate_spacing = actual_range_scale * multiplier;
    frame.first_gate_dist = ntohs(first_bin) * 0.001f;

    bool has_data = false;
    if (frame.ray_count > 0 && frame.gate_count > 0) {
        frame.data.assign(frame.ray_count * frame.gate_count, 0);
        has_data = true;
    }

    struct RawRadial {
        uint16_t bytes_or_rle;
        uint16_t start_angle;
        uint16_t delta_angle;
        std::vector<uint8_t> data;
    };
    std::vector<RawRadial> raw_radials(frame.ray_count);

    for (int r = 0; r < frame.ray_count; ++r) {
        is.read(reinterpret_cast<char*>(&raw_radials[r].bytes_or_rle), 2);
        is.read(reinterpret_cast<char*>(&raw_radials[r].start_angle), 2);
        is.read(reinterpret_cast<char*>(&raw_radials[r].delta_angle), 2);
        raw_radials[r].bytes_or_rle = ntohs(raw_radials[r].bytes_or_rle);
        raw_radials[r].start_angle = ntohs(raw_radials[r].start_angle);
        raw_radials[r].delta_angle = ntohs(raw_radials[r].delta_angle);

        if (has_data) {
            size_t to_read = std::min((size_t)frame.gate_count, (size_t)raw_radials[r].bytes_or_rle);
            raw_radials[r].data.resize(to_read);
            is.read(reinterpret_cast<char*>(raw_radials[r].data.data()), to_read);

            if (raw_radials[r].bytes_or_rle > to_read) {
                is.seekg(raw_radials[r].bytes_or_rle - to_read, std::ios::cur);
            }
        } else {
            is.seekg(raw_radials[r].bytes_or_rle, std::ios::cur);
        }
    }

    if (has_data) {
        std::vector<uint8_t> filled(frame.ray_count, 0);
        std::vector<double> best_error(frame.ray_count, std::numeric_limits<double>::infinity());

        uint8_t mask = 0;
        if (ctx.product_code == 135) {
            mask = static_cast<uint8_t>(ctx.pdb.data_level_thresholds[0]);
            if (mask == 0) mask = 0x7F;
        }

        for (const auto& src : raw_radials) {
            PlaceRadial(frame, src.start_angle, src.delta_angle, src.data,
                        filled, best_error, mask);
        }
    }

    return has_data;
}

bool RleRadialPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 0xAF1F;
}

bool RleRadialPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t first_bin, num_bins, i_center, j_center, range_scale, num_radials;
    is.read(reinterpret_cast<char*>(&first_bin), 2);
    is.read(reinterpret_cast<char*>(&num_bins), 2);
    is.read(reinterpret_cast<char*>(&i_center), 2);
    is.read(reinterpret_cast<char*>(&j_center), 2);
    is.read(reinterpret_cast<char*>(&range_scale), 2);
    is.read(reinterpret_cast<char*>(&num_radials), 2);

    frame.ray_count = ntohs(num_radials);
    frame.gate_count = ntohs(num_bins);

    uint16_t actual_range_scale = ntohs(range_scale);
    float multiplier = 0.001f;

    switch (ctx.product_code) {
        case 94:  // DR/N0Q
        case 99:  // DV/N0U
        case 153: // SDR
        case 154: // SDV
        case 155: // SDW
        case 159: // DZD
        case 161: // DCC
        case 163: // DKD
        case 165: // DHC
        case 176: // IPR
        case 177: // HHC
            multiplier = 0.00025f;
            break;
        case 180: // TDR
        case 182: // TDV
            multiplier = 0.00015f;
            break;
        case 186: // TZL
            multiplier = 0.0003f;
            break;
        case 20:  // N0R (some versions)
        case 25:  // N0Z
            multiplier = 0.00025f;
            break;
        case 134: // DVL
        case 135: // EET
            multiplier = 1.0f;
            break;
        default:
            multiplier = 0.001f;
            break;
    }

    // If range_scale is 1000 and multiplier is 0.00025, result is 0.25km
    frame.gate_spacing = actual_range_scale * multiplier;
    frame.first_gate_dist = ntohs(first_bin) * 0.001f;

    bool has_data = false;
    if (frame.ray_count > 0 && frame.gate_count > 0) {
        frame.data.assign(frame.ray_count * frame.gate_count, 0);
        has_data = true;
    }

    std::vector<std::vector<uint8_t>> radial_data(frame.ray_count);
    std::vector<uint16_t> start_angles(frame.ray_count, 0);
    std::vector<uint16_t> delta_angles(frame.ray_count, 0);

    for (int r = 0; r < frame.ray_count; ++r) {
        uint16_t bytes_or_rle, start_angle, delta_angle;
        is.read(reinterpret_cast<char*>(&bytes_or_rle), 2);
        is.read(reinterpret_cast<char*>(&start_angle), 2);
        is.read(reinterpret_cast<char*>(&delta_angle), 2);
        bytes_or_rle = ntohs(bytes_or_rle);
        start_angle = ntohs(start_angle);
        delta_angle = ntohs(delta_angle);
        start_angles[r] = start_angle;
        delta_angles[r] = delta_angle;
        
        size_t bytes = bytes_or_rle * 2;
        std::vector<uint8_t> rle_data(bytes);
        is.read(reinterpret_cast<char*>(rle_data.data()), bytes);
        
        if (has_data) {
            radial_data[r].assign(frame.gate_count, 0);
            // Packet AF1F: every byte is one run, high nibble = run length,
            // low nibble = 16-level color code (ICD 2620001 Fig. 3-10).
            uint16_t b = 0;
            for (size_t i = 0; i < rle_data.size() && b < frame.gate_count; ++i) {
                const uint8_t run = rle_data[i] >> 4;
                const uint8_t level = rle_data[i] & 0x0F;
                for (int j = 0; j < run && b < frame.gate_count; ++j) {
                    radial_data[r][b++] = level;
                }
            }
        }
    }

    if (has_data) {
        std::vector<uint8_t> filled(frame.ray_count, 0);
        std::vector<double> best_error(frame.ray_count, std::numeric_limits<double>::infinity());
        for (int r = 0; r < frame.ray_count; ++r) {
            PlaceRadial(frame, start_angles[r], delta_angles[r], radial_data[r],
                        filled, best_error, 0);
        }
    }
    return has_data;
}

bool RasterPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 33 || packet_code == 17 || packet_code == 18;
}

bool RasterPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t i_start, j_start, i_scale, j_scale, num_cells, num_rows;
    is.read(reinterpret_cast<char*>(&i_start), 2); 
    is.read(reinterpret_cast<char*>(&j_start), 2);
    is.read(reinterpret_cast<char*>(&i_scale), 2); 
    is.read(reinterpret_cast<char*>(&j_scale), 2);
    is.read(reinterpret_cast<char*>(&num_cells), 2); 
    is.read(reinterpret_cast<char*>(&num_rows), 2);
    
    frame.ray_count = ntohs(num_rows);
    frame.gate_count = ntohs(num_cells);
    frame.gate_spacing = ntohs(i_scale);
    frame.first_gate_dist = 0;
    
    bool has_data = false;
    if (frame.ray_count > 0 && frame.gate_count > 0) {
        frame.data.assign(frame.ray_count * frame.gate_count, 0);
        has_data = true;
    }
    
    for (int r = 0; r < frame.ray_count; ++r) {
        uint16_t bytes_in_row;
        is.read(reinterpret_cast<char*>(&bytes_in_row), 2);
        bytes_in_row = ntohs(bytes_in_row);
        std::vector<uint8_t> row_data(bytes_in_row);
        is.read(reinterpret_cast<char*>(row_data.data()), bytes_in_row);
        
        if (has_data) {
            uint16_t b = 0;
            if (packet_code == 17 || packet_code == 18) {
                for (uint8_t byte : row_data) {
                    uint8_t run = byte >> 4;
                    uint8_t level = byte & 0x0F;
                    for (int i = 0; i < run && b < frame.gate_count; ++i) {
                        frame.data[r * frame.gate_count + b++] = level;
                    }
                }
            } else {
                size_t to_copy = std::min((size_t)frame.gate_count, (size_t)bytes_in_row);
                std::copy(row_data.begin(), row_data.begin() + to_copy, 
                         frame.data.begin() + r * frame.gate_count);
            }
        }
    }
    return has_data;
}

bool RasterDataPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 0xBA07 || packet_code == 0xBA0F;
}

bool RasterDataPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t op_flag[2], i_start, j_start, x_scale_int, x_scale_frac, y_scale_int, y_scale_frac;
    uint16_t num_rows, packaging_desc;
    
    is.read(reinterpret_cast<char*>(op_flag), 4);
    is.read(reinterpret_cast<char*>(&i_start), 2); 
    is.read(reinterpret_cast<char*>(&j_start), 2);
    is.read(reinterpret_cast<char*>(&x_scale_int), 2); 
    is.read(reinterpret_cast<char*>(&x_scale_frac), 2);
    is.read(reinterpret_cast<char*>(&y_scale_int), 2);
    is.read(reinterpret_cast<char*>(&y_scale_frac), 2);
    is.read(reinterpret_cast<char*>(&num_rows), 2); 
    is.read(reinterpret_cast<char*>(&packaging_desc), 2);
    
    op_flag[0] = ntohs(op_flag[0]);
    op_flag[1] = ntohs(op_flag[1]);
    i_start = ntohs(i_start);
    j_start = ntohs(j_start);
    x_scale_int = ntohs(x_scale_int);
    x_scale_frac = ntohs(x_scale_frac);
    y_scale_int = ntohs(y_scale_int);
    y_scale_frac = ntohs(y_scale_frac);
    num_rows = ntohs(num_rows);
    packaging_desc = ntohs(packaging_desc);
    
    frame.ray_count = num_rows;
    frame.gate_count = 0;
    frame.gate_spacing = x_scale_int;
    frame.first_gate_dist = 0;
    
    bool has_data = false;
    if (frame.ray_count > 0) {
        std::vector<std::vector<uint8_t>> rows(frame.ray_count);
        
        for (int r = 0; r < frame.ray_count; ++r) {
            uint16_t bytes_in_row;
            is.read(reinterpret_cast<char*>(&bytes_in_row), 2);
            bytes_in_row = ntohs(bytes_in_row);
            
            if (bytes_in_row > 0) {
                std::vector<uint8_t> row_data(bytes_in_row);
                is.read(reinterpret_cast<char*>(row_data.data()), bytes_in_row);
                if (row_data.back() == 0) row_data.pop_back();
                rows[r] = row_data;
            }
        }
        
        if (!rows.empty() && !rows[0].empty()) {
            uint16_t bin_count = 0;
            for (uint8_t byte : rows[0]) {
                bin_count += (byte >> 4);
            }
            frame.gate_count = bin_count;
            
            if (frame.gate_count > 0) {
                frame.data.assign(frame.ray_count * frame.gate_count, 0);
                has_data = true;
                
                for (int r = 0; r < frame.ray_count; ++r) {
                    uint16_t b = 0;
                    for (uint8_t byte : rows[r]) {
                        uint8_t run = byte >> 4;
                        uint8_t level = byte & 0x0F;
                        for (int i = 0; i < run && b < frame.gate_count; ++i) {
                            frame.data[r * frame.gate_count + b++] = level;
                        }
                    }
                }
            }
        }
    }
    return has_data;
}

bool GenericPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 29;
}

bool GenericPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t reserved, num_cols, num_rows;
    uint32_t length;
    if (!is.read(reinterpret_cast<char*>(&reserved), 2)) return false;
    if (!is.read(reinterpret_cast<char*>(&length), 4)) return false;
    if (!is.read(reinterpret_cast<char*>(&num_cols), 2)) return false;
    if (!is.read(reinterpret_cast<char*>(&num_rows), 2)) return false;
    
    frame.ray_count = ntohs(num_rows);
    frame.gate_count = ntohs(num_cols);
    frame.gate_spacing = 4.0f; 
    
    if (frame.ray_count > 0 && frame.gate_count > 0) {
        frame.data.assign(frame.ray_count * frame.gate_count, 0);
        for (int r = 0; r < frame.ray_count; ++r) {
            uint16_t bytes_in_row;
            if (!is.read(reinterpret_cast<char*>(&bytes_in_row), 2)) break;
            bytes_in_row = ntohs(bytes_in_row);
            
            std::vector<uint8_t> row_data(bytes_in_row);
            if (!is.read(reinterpret_cast<char*>(row_data.data()), bytes_in_row)) break;
            
            // If bytes_in_row is odd, a zero padding byte is appended (ICD 2620001)
            if (bytes_in_row % 2 != 0) {
                is.seekg(1, std::ios::cur);
            }
            
            size_t to_copy = std::min((size_t)frame.gate_count, (size_t)bytes_in_row);
            std::copy(row_data.begin(), row_data.begin() + to_copy, 
                     frame.data.begin() + r * frame.gate_count);
        }
        return true;
    }
    return false;
}

bool DigitalRadialPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 28;
}

namespace {

// Minimal XDR reader for the packet 28 "generic product" payload (ICD
// 2620001 section 3.3.3; field order as decoded by MetPy's Level3XDRParser).
class XdrReader {
public:
    XdrReader(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}
    bool ok() const { return ok_; }
    uint32_t u32() {
        if (end_ - p_ < 4) { ok_ = false; return 0; }
        const uint32_t v = (uint32_t(p_[0]) << 24) | (uint32_t(p_[1]) << 16) |
                           (uint32_t(p_[2]) << 8) | uint32_t(p_[3]);
        p_ += 4;
        return v;
    }
    int32_t i32() { return static_cast<int32_t>(u32()); }
    float f32() { const uint32_t b = u32(); float f; std::memcpy(&f, &b, 4); return f; }
    void skip_string() {
        const uint32_t n = u32();
        const size_t padded = (static_cast<size_t>(n) + 3) / 4 * 4;
        if (static_cast<size_t>(end_ - p_) < padded) { ok_ = false; return; }
        p_ += padded;
    }
    void skip_parameters() {
        const int32_t num = i32();
        u32();  // list pointer
        for (int32_t i = 0; ok_ && i < num; ++i) {
            skip_string();
            skip_string();
            if (i < num - 1) u32();
        }
    }
private:
    const uint8_t* p_;
    const uint8_t* end_;
    bool ok_ = true;
};

} // namespace

// Packet 28: XDR-encoded generic product. Only the radial component (code 1)
// carries a data grid; DPR (176) uses it with 16-bit levels.
bool DigitalRadialPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t reserved;
    uint32_t length;
    if (!is.read(reinterpret_cast<char*>(&reserved), 2)) return false;
    if (!is.read(reinterpret_cast<char*>(&length), 4)) return false;
    length = ntohl(length);
    if (length == 0 || length > 64u * 1024u * 1024u) return false;
    std::vector<uint8_t> payload(length);
    if (!is.read(reinterpret_cast<char*>(payload.data()), length)) return false;

    XdrReader x(payload.data(), payload.size());
    x.skip_string();            // name
    x.skip_string();            // description
    x.i32(); x.i32(); x.u32();  // code, type, product time
    x.skip_string();            // radar name
    x.f32(); x.f32(); x.f32();  // lat, lon, height
    x.u32(); x.u32(); x.f32();  // volume time, elevation time, elevation angle
    x.i32(); x.i32(); x.i32(); x.i32();  // volume, op mode, VCP, elevation number
    x.i32(); x.i32();           // compression, uncompressed size
    x.skip_parameters();
    const int32_t num_components = x.i32();
    x.u32();                    // list pointer
    if (!x.ok() || num_components <= 0) return false;
    const int32_t component_code = x.i32();
    if (component_code != 1) return false;  // text-only (no precipitation) product

    x.skip_string();            // component description
    const float gate_width_m = x.f32();
    const float first_gate_m = x.f32();
    x.skip_parameters();
    const int32_t num_radials = x.i32();
    if (!x.ok() || num_radials <= 0 || num_radials > 4000 || gate_width_m <= 0.0f) return false;

    struct XdrRadial { float azimuth; float width; std::vector<uint16_t> data; };
    std::vector<XdrRadial> radials;
    radials.reserve(num_radials);
    uint32_t max_bins = 0;
    for (int32_t r = 0; r < num_radials && x.ok(); ++r) {
        XdrRadial radial;
        radial.azimuth = x.f32();
        x.f32();                 // elevation
        radial.width = x.f32();
        x.i32();                 // num bins (repeated by the array length)
        x.skip_string();         // attributes
        const uint32_t n = x.u32();
        if (n > 4000) return false;
        radial.data.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t v = x.i32();
            radial.data[i] = static_cast<uint16_t>(std::clamp<int32_t>(v, 0, 65535));
        }
        max_bins = std::max(max_bins, n);
        radials.push_back(std::move(radial));
    }
    if (!x.ok() || radials.empty() || max_bins == 0) return false;

    frame.ray_count = static_cast<uint16_t>(radials.size());
    frame.gate_count = static_cast<uint16_t>(max_bins);
    frame.gate_spacing = gate_width_m / 1000.0f;
    // first_gate is the centre of the first bin; the store wants its start.
    frame.first_gate_dist = std::max(0.0f, (first_gate_m - gate_width_m * 0.5f) / 1000.0f);
    frame.data.assign(static_cast<size_t>(frame.ray_count) * frame.gate_count, 0);

    std::vector<uint8_t> filled(frame.ray_count, 0);
    std::vector<double> best_error(frame.ray_count, std::numeric_limits<double>::infinity());
    const double beam_width = 360.0 / frame.ray_count;
    for (const auto& radial : radials) {
        const double center = std::fmod(radial.azimuth + radial.width * 0.5 + 360.0, 360.0);
        int beam = static_cast<int>(std::floor(center / beam_width)) % frame.ray_count;
        if (beam < 0) beam += frame.ray_count;
        double error = std::fabs(center - (beam + 0.5) * beam_width);
        if (error > 180.0) error = 360.0 - error;
        if (filled[beam] && error >= best_error[beam]) continue;
        filled[beam] = 1;
        best_error[beam] = error;
        std::copy(radial.data.begin(), radial.data.end(),
                  frame.data.begin() + static_cast<size_t>(beam) * frame.gate_count);
    }
    frame.storage_bits = 16;
    return true;
}

bool TextSymbolPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 1 || packet_code == 2 || packet_code == 8;
}

bool TextSymbolPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t text_color;
    is.read(reinterpret_cast<char*>(&text_color), 2);
    
    uint16_t num_strings;
    is.read(reinterpret_cast<char*>(&num_strings), 2);
    num_strings = ntohs(num_strings);
    
    for (int i = 0; i < num_strings; ++i) {
        int16_t i_start, j_start;
        is.read(reinterpret_cast<char*>(&i_start), 2);
        is.read(reinterpret_cast<char*>(&j_start), 2);
        
        uint16_t char_width, char_height;
        is.read(reinterpret_cast<char*>(&char_width), 2);
        is.read(reinterpret_cast<char*>(&char_height), 2);
        
        uint16_t text_length;
        is.read(reinterpret_cast<char*>(&text_length), 2);
        text_length = ntohs(text_length);
        
        std::vector<char> text(text_length);
        is.read(text.data(), text_length);
    }
    return true;
}

bool ContourPacketHandler::CanHandle(uint16_t packet_code) const {
    return packet_code == 0x0E03 || packet_code == 0x3501;
}

bool ContourPacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    uint16_t color_value;
    is.read(reinterpret_cast<char*>(&color_value), 2);
    
    uint16_t num_vectors;
    is.read(reinterpret_cast<char*>(&num_vectors), 2);
    num_vectors = ntohs(num_vectors);
    
    for (int v = 0; v < num_vectors; ++v) {
        int16_t i_start, j_start, i_end, j_end;
        is.read(reinterpret_cast<char*>(&i_start), 2);
        is.read(reinterpret_cast<char*>(&j_start), 2);
        is.read(reinterpret_cast<char*>(&i_end), 2);
        is.read(reinterpret_cast<char*>(&j_end), 2);
    }
    return true;
}

bool GenericBytePacketHandler::CanHandle(uint16_t packet_code) const {
    return true;
}

bool GenericBytePacketHandler::Parse(std::istream& is, uint16_t packet_code, const PacketContext& ctx, RadarFrame& frame) {
    std::streampos start = is.tellg();
    uint16_t reserved;
    uint32_t length_of_block;
    
    if (!is.read(reinterpret_cast<char*>(&reserved), 2)) return false;
    if (!is.read(reinterpret_cast<char*>(&length_of_block), 4)) return false;
    
    length_of_block = ntohl(length_of_block);
    
    if (length_of_block > 0 && length_of_block < 10000000) {
        std::vector<char> data(length_of_block);
        if (!is.read(data.data(), length_of_block)) {
            is.seekg(start);
            return false;
        }
        return true;
    }
    is.seekg(start);
    return false;
}

PacketHandlerRegistry& PacketHandlerRegistry::Instance() {
    static PacketHandlerRegistry instance;
    return instance;
}

PacketHandlerRegistry::PacketHandlerRegistry() {
    handlers_.push_back(std::make_shared<RadialPacketHandler>());
    handlers_.push_back(std::make_shared<RleRadialPacketHandler>());
    handlers_.push_back(std::make_shared<RasterDataPacketHandler>());
    handlers_.push_back(std::make_shared<RasterPacketHandler>());
    handlers_.push_back(std::make_shared<GenericPacketHandler>());
    handlers_.push_back(std::make_shared<DigitalRadialPacketHandler>());
    handlers_.push_back(std::make_shared<TextSymbolPacketHandler>());
    handlers_.push_back(std::make_shared<ContourPacketHandler>());
    handlers_.push_back(std::make_shared<GenericBytePacketHandler>());
}

std::shared_ptr<PacketHandler> PacketHandlerRegistry::GetHandler(uint16_t packet_code) {
    for (auto& handler : handlers_) {
        if (handler->CanHandle(packet_code)) {
            return handler;
        }
    }
    return nullptr;
}

bool PacketHandlerRegistry::ParsePacket(std::istream& is, uint16_t packet_code,
                                       const PacketContext& ctx, RadarFrame& frame) {
    auto handler = GetHandler(packet_code);
    if (handler) {
        return handler->Parse(is, packet_code, ctx, frame);
    }
    return false;
}

} // namespace leveliii
