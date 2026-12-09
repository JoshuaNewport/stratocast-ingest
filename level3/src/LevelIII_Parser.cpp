#include "sci/l3/LevelIII_Parser.h"
#include "sci/l3/PacketHandlers.h"
#include <fstream>
#include <sstream>
#include <vector>
#include <set>
#include <cstring>
#include <ctime>
#include <time.h>
#include <zlib.h>
#include <bzlib.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <iostream>

#ifdef _WIN32
#   include <WinSock2.h>
#else
#   include <arpa/inet.h>
#endif

namespace sci::l3 {

static bool get_line_ascii(std::istream& is, std::string& line) {
    line.clear();
    char c;
    while (is.get(c)) {
        if (static_cast<unsigned char>(c) == 0x03) { // ETX
            is.seekg(-1, std::ios::cur);
            return !line.empty();
        }
        if (c == '\r') {
            while (is.peek() == '\r') is.get();
            if (is.peek() == '\n') is.get();
            return true;
        }
        if (c == '\n') return true;
        
        // Strictly ASCII
        if (static_cast<unsigned char>(c) < 32 && c != '\t' && c != 0x01) {
            is.seekg(-1, std::ios::cur);
            return !line.empty();
        }
        line += c;
        if (line.length() > 256) break; // sanity
    }
    return !line.empty();
}

namespace {

int16_t ReadInt16BE(const std::vector<uint8_t>& bytes, size_t offset) {
    if (offset + 2 > bytes.size()) return 0;
    uint16_t raw = 0;
    std::memcpy(&raw, bytes.data() + offset, 2);
    return static_cast<int16_t>(ntohs(raw));
}

std::string ReadAscii(const std::vector<uint8_t>& bytes, size_t offset, size_t max_len) {
    std::string result;
    if (offset >= bytes.size()) return result;
    const size_t end = std::min(bytes.size(), offset + max_len);
    for (size_t i = offset; i < end; ++i) {
        const uint8_t c = bytes[i];
        if (c < 0x20 || c >= 0x7f) break;
        result.push_back(static_cast<char>(c));
    }
    return result;
}

const char* FeatureKind(uint16_t packet_code) {
    switch (packet_code) {
        case 1: return "text";
        case 2: return "symbol";
        case 6: case 9: return "track";
        case 8: return "text";
        case 10: return "vector";
        case 12: return "tvs";
        case 13: return "hail_positive";
        case 14: return "hail_probable";
        case 15: return "storm_id";
        case 19: return "hail_attributes";
        case 20: return "point_feature";
        case 23: case 24: return "track_points";
        case 25: return "storm_position";
        case 26: return "etvs";
        default: return "packet";
    }
}

void ParseFeaturePayload(uint16_t packet_code, const std::vector<uint8_t>& payload,
                         std::vector<FeatureItem>& features) {
    FeatureItem item;
    item.packet_code = packet_code;
    item.kind = FeatureKind(packet_code);

    switch (packet_code) {
        case 1: // Text, no value word
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            item.text = ReadAscii(payload, 4, payload.size() - std::min<size_t>(payload.size(), 4));
            break;
        case 8: // Text with uniform color/value word
            item.attributes.push_back(ReadInt16BE(payload, 0));
            item.i = ReadInt16BE(payload, 2);
            item.j = ReadInt16BE(payload, 4);
            item.text = ReadAscii(payload, 6, payload.size() - std::min<size_t>(payload.size(), 6));
            break;
        case 2: // Special symbol chars (past/current/forecast positions)
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            item.text = ReadAscii(payload, 4, payload.size() - std::min<size_t>(payload.size(), 4));
            break;
        case 6: // Linked vector, no value: first vertex then all end vertices
            for (size_t off = 0; off + 4 <= payload.size(); off += 4) {
                item.points.emplace_back(ReadInt16BE(payload, off), ReadInt16BE(payload, off + 2));
            }
            if (!item.points.empty()) {
                item.i = item.points.front().first;
                item.j = item.points.front().second;
            }
            break;
        case 9: // Linked vector with value word
            item.attributes.push_back(ReadInt16BE(payload, 0));
            for (size_t off = 2; off + 4 <= payload.size(); off += 4) {
                item.points.emplace_back(ReadInt16BE(payload, off), ReadInt16BE(payload, off + 2));
            }
            if (!item.points.empty()) {
                item.i = item.points.front().first;
                item.j = item.points.front().second;
            }
            break;
        case 10: // Unlinked vectors with color/value words
            for (size_t off = 0; off + 4 <= payload.size(); off += 4) {
                item.points.emplace_back(ReadInt16BE(payload, off), ReadInt16BE(payload, off + 2));
            }
            break;
        case 12: // TVS
        case 26: // ETVS
        case 13: // Positive hail
        case 14: // Probable hail
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            break;
        case 15: // Storm ID
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            item.text = ReadAscii(payload, 4, 2);
            break;
        case 19: // HDA hail symbol with attributes
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            for (size_t off = 4; off + 2 <= payload.size(); off += 2) {
                item.attributes.push_back(ReadInt16BE(payload, off));
            }
            break;
        case 20: // Point feature: i, j, feature type, attribute
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            item.attributes.push_back(ReadInt16BE(payload, 4));
            item.attributes.push_back(ReadInt16BE(payload, 6));
            switch (item.attributes[0]) {
                case 5: item.kind = "tvs_extrapolated"; break;
                case 6: item.kind = "etvs_extrapolated"; break;
                case 7: item.kind = "tvs_current"; break;
                case 8: item.kind = "etvs_current"; break;
                default: break;
            }
            break;
        case 25: // STI circle / current storm position
            item.i = ReadInt16BE(payload, 0);
            item.j = ReadInt16BE(payload, 2);
            item.radius = ReadInt16BE(payload, 4);
            break;
        default:
            return;
    }
    features.push_back(std::move(item));
}

void ParseFeaturePackets(const std::vector<uint8_t>& layer_data,
                         std::vector<FeatureItem>& features,
                         int depth) {
    if (depth > 4) return;
    size_t pos = 0;
    while (pos + 4 <= layer_data.size()) {
        uint16_t code = 0;
        uint16_t len = 0;
        std::memcpy(&code, layer_data.data() + pos, 2);
        std::memcpy(&len, layer_data.data() + pos + 2, 2);
        code = ntohs(code);
        len = ntohs(len);
        pos += 4;
        if (len > layer_data.size() - pos) break;

        const std::vector<uint8_t> payload(layer_data.begin() + pos,
                                            layer_data.begin() + pos + len);
        pos += len;

        // SCIT past/forecast containers hold nested symbology packets.
        if (code == 23 || code == 24) {
            ParseFeaturePackets(payload, features, depth + 1);
        } else {
            ParseFeaturePayload(code, payload, features);
        }
    }
}

void AddTextLines(const std::vector<uint8_t>& bytes, std::vector<std::string>& lines) {
    std::string current;
    for (uint8_t raw : bytes) {
        if (raw >= 0x20 && raw < 0x7f) {
            current.push_back(static_cast<char>(raw));
        } else {
            if (current.size() >= 4) lines.push_back(current);
            current.clear();
        }
    }
    if (current.size() >= 4) lines.push_back(current);
}

} // namespace

// NEXRAD Level III products store some floating-point parameters as 16-bit
// halfwords with an exponent bias of 16 (rather than the IEEE-754 half-precision
// bias of 15). DVL scaling fields use this encoding.
static float DecodeLevel3Float16(std::uint16_t hw) {
    const float sign = (hw & 0x8000u) ? -1.0f : 1.0f;
    const int exponent = static_cast<int>((hw >> 10) & 0x1Fu);
    const std::uint16_t fraction = hw & 0x03FFu;

    if (exponent == 0) {
        return sign * 2.0f * (static_cast<float>(fraction) / 1024.0f);
    }
    return sign * std::pow(2.0f, static_cast<float>(exponent - 16)) *
           (1.0f + static_cast<float>(fraction) / 1024.0f);
}

// Quantize decoded VIL (kg/m^2) back into 8-bit levels so the RDA can keep the
// simple linear qmin/qmax model used by the renderer.
static std::uint8_t QuantizeVil(float vil) {
    if (!std::isfinite(vil) || vil <= 0.0f) return 0;
    constexpr float kVilMax = 100.0f;
    return static_cast<std::uint8_t>(std::min(255.0f, std::round(vil * 255.0f / kVilMax)));
}

// Digital VIL (product 134) is logarithmic above HW33 (log start).
// Level -> kg/m^2:
//   level <  logStart : (level - dataOffset) / dataScale
//   level >= logStart : exp((level - logOffset) / logScale)
// where HW31/32 are dataScale/dataOffset and HW34/35 are logScale/logOffset.
static void DecodeDigitalVil(RadarFrame& frame, const ProductDescriptionBlock& pdb) {
    const auto& hw = pdb.data_level_thresholds;
    const float dataScale = DecodeLevel3Float16(hw[0]);
    const float dataOffset = DecodeLevel3Float16(hw[1]);
    const std::uint16_t logStart = hw[2];
    const float logScale = DecodeLevel3Float16(hw[3]);
    const float logOffset = DecodeLevel3Float16(hw[4]);

    const bool linearValid = std::isfinite(dataScale) && dataScale > 0.001f &&
                             std::isfinite(dataOffset);
    const bool logValid = std::isfinite(logScale) && logScale > 0.001f &&
                          std::isfinite(logOffset);

    for (std::uint16_t& stored : frame.data) {
        const std::uint16_t level = stored & 0x00FFu;
        float vil = 0.0f;
        if (level < logStart) {
            if (linearValid) vil = (static_cast<float>(level) - dataOffset) / dataScale;
        } else if (logValid) {
            vil = std::exp((static_cast<float>(level) - logOffset) / logScale);
        }
        stored = QuantizeVil(vil);
    }

    frame.qmin = 0.0f;
    frame.qmax = 100.0f;
}

// Legacy VIL (product 57) uses explicit per-level thresholds in HW31-46 rather
// than a linear scale. HW31 is the "no data" marker; HW32-46 hold kg/m^2 values
// for levels 1-15. Decode those thresholds before storing the frame.
static void DecodeLegacyVil(RadarFrame& frame, const ProductDescriptionBlock& pdb) {
    float thresholds[16] = {};
    for (int i = 0; i < 16; ++i) {
        const std::uint16_t th = pdb.data_level_thresholds[i];
        if (i == 0 || (th & 0x8000u) != 0) {
            thresholds[i] = 0.0f;
            continue;
        }

        float scale = 1.0f;
        if (th & 0x4000u) scale *= 0.01f;
        if (th & 0x2000u) scale *= 0.05f;
        if (th & 0x1000u) scale *= 0.1f;
        if (th & 0x0100u) scale *= -1.0f;
        thresholds[i] = static_cast<float>(th & 0x00FFu) * scale;
    }

    for (std::uint16_t& stored : frame.data) {
        const std::uint16_t level = stored & 0x00FFu;
        stored = QuantizeVil(level < 16 ? thresholds[level] : 0.0f);
    }

    frame.qmin = 0.0f;
    frame.qmax = 100.0f;
}

Parser::Parser() : compressed_(false) {
    std::memset(&message_header_, 0, sizeof(message_header_));
    std::memset(&pdb_, 0, sizeof(pdb_));
    std::memset(&ccb_header_, 0, sizeof(ccb_header_));
}

Parser::~Parser() {}

bool Parser::LoadFile(const std::string& filename) {
    std::ifstream is(filename, std::ios::binary);
    if (!is.is_open()) return false;
    return LoadData(is);
}

bool Parser::LoadData(std::istream& is) {
    // Clear previous parsing state
    symbology_.layers.clear();
    graphic_block_.clear();
    tabular_block_.clear();
    
    // 1. Initial WMO Header
    ParseWmoHeader(is, wmo_header_);

    // 2. Decompression (ZLIB/GZIP). Decompress writes straight into `data`
    //    so we avoid an extra full-buffer copy via a temporary stringstream.
    std::string data;
    bool found_compression = false;
    while (is.peek() == 0x78 || is.peek() == 0x1f) {
        found_compression = true;
        if (!Decompress(is, data)) break;
    }

    if (!found_compression) {
        data.assign(std::istreambuf_iterator<char>(is), std::istreambuf_iterator<char>());
    }

    if (data.empty()) return false;

    // 3. Search for Message Anchor (0xFFFF divider at offset 18 from start of message header)
    size_t divider_pos = std::string::npos;
    for (size_t i = 18; i < data.size() - 14; ++i) {
        if (static_cast<uint8_t>(data[i]) == 0xFF && static_cast<uint8_t>(data[i+1]) == 0xFF) {
            // Verify message header 18 bytes prior
            uint16_t msg_code_raw;
            std::memcpy(&msg_code_raw, &data[i-18], 2);
            uint16_t msg_code = ntohs(msg_code_raw);
            
            // PDB is at offset 18 from message header.
            // product_code in PDB is at offset 12 from start of PDB (i.e. divider_pos + 12)
            uint16_t pdb_prod_code_raw;
            std::memcpy(&pdb_prod_code_raw, &data[i+12], 2);
            uint16_t pdb_prod_code = ntohs(pdb_prod_code_raw);
            
            if (msg_code == pdb_prod_code && msg_code > 0 && msg_code < 300) {
                divider_pos = i;
                break;
            }
        }
    }

    if (divider_pos == std::string::npos) {
        // Fallback: try to find the divider without code matching
        divider_pos = data.find("\xFF\xFF");
        if (divider_pos == std::string::npos || divider_pos < 18) return false;
    }

    // Stream over the existing buffer instead of copying data.substr(...)
    std::stringstream message_ss;
    message_ss.rdbuf()->pubsetbuf(
        const_cast<char*>(data.data()) + (divider_pos - 18),
        static_cast<std::streamsize>(data.size() - (divider_pos - 18)));
    message_ss.seekg(0);
    
    if (!ParseMessageHeader(message_ss)) return false;
    if (!ParseProductDescriptionBlock(message_ss)) return false;
    
    if (IsCompressionEnabled()) {
        size_t message_len = message_header_.length_of_message;
        size_t prefix_len = 18 + 102; // Message Header (18) + PDB (102 bytes)
        size_t compressed_size = (message_len > prefix_len) ? message_len - prefix_len : 0;
        
        std::stringstream bzip2_decompressed;
        if (DecompressBzip2(message_ss, bzip2_decompressed, compressed_size)) {
            CaptureTextBlocks(bzip2_decompressed, true);
            // CaptureTextBlocks moved (and may have failed) the stream, so
            // always return to the symbology block. Offsets count from the
            // message header; the decompressed stream starts after the
            // 120-byte header + PDB.
            const size_t offsetBase = 18 + 102;
            bzip2_decompressed.clear();
            bzip2_decompressed.seekg(pdb_.offset_to_symbology > offsetBase
                                         ? pdb_.offset_to_symbology - offsetBase : 0,
                                     std::ios::beg);
            if (ParseSymbologyBlock(bzip2_decompressed)) {
                return true;
            }
        }
        
        // BZIP2 failed or symbology parsing failed - try uncompressed
        message_ss.clear();
        message_ss.seekg(0, std::ios::beg);
        // Skip past message header and PDB
        message_ss.seekg(18 + 102, std::ios::beg);
        
        if (pdb_.offset_to_symbology > 0) {
            message_ss.seekg(pdb_.offset_to_symbology, std::ios::beg);
        }
        if (ParseSymbologyBlock(message_ss)) {
            return true;
        }
        
        // Even if symbology parsing fails, we have valid header/PDB data
        return true;
    } else {
        CaptureTextBlocks(message_ss, false);
        // Offset to symbology is from start of RPG message (message header).
        // Text capture moved the stream, so always seek back.
        message_ss.clear();
        message_ss.seekg(pdb_.offset_to_symbology > 0 ? pdb_.offset_to_symbology : 120,
                         std::ios::beg);
        if (ParseSymbologyBlock(message_ss)) {
            return true;
        }
        
        // Even if symbology parsing fails, we have valid header/PDB data
        return true;
    }
}

bool Parser::LoadData(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return false;
    // Parse directly from the caller's buffer (the buffer outlives this stream).
    std::stringstream ss;
    ss.rdbuf()->pubsetbuf(
        const_cast<char*>(reinterpret_cast<const char*>(bytes.data())),
        static_cast<std::streamsize>(bytes.size()));
    ss.seekg(0);
    return LoadData(ss);
}

bool Parser::ParseWmoHeader(std::istream& is, WmoHeader& header) {
    bool foundStart = false;
    while (is.peek() != EOF) {
        int c = is.peek();
        if (c == 0x01 || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
            foundStart = true;
            break;
        }
        is.get();
    }
    
    if (!foundStart) return false;

    std::string sohLine, sequenceLine, wmoLine, awipsLine;
    std::streampos headerStart = is.tellg();

    if (is.peek() == 0x01) {
        get_line_ascii(is, sohLine);
        if (sohLine.length() <= 1) {
            get_line_ascii(is, sequenceLine);
            get_line_ascii(is, wmoLine);
        } else {
            sequenceLine = sohLine.substr(1);
            get_line_ascii(is, wmoLine);
        }
    } else {
        get_line_ascii(is, wmoLine);
        if (wmoLine.length() < 18) {
            sequenceLine = wmoLine;
            get_line_ascii(is, wmoLine);
        }
    }

    if (wmoLine.length() < 18) {
        is.seekg(headerStart, std::ios::beg);
        return false;
    }
    
    std::stringstream wmoTokens(wmoLine);
    std::vector<std::string> tokens;
    std::string token;
    while (wmoTokens >> token) tokens.push_back(token);

    if (tokens.size() < 3) {
        is.seekg(headerStart, std::ios::beg);
        return false;
    }

    header.sequence_number = sequenceLine;
    header.data_type = tokens[0].substr(0, 2);
    header.icao = tokens[1];
    header.date_time = tokens[2];
    if (tokens.size() > 3) header.bbb_indicator = tokens[3];

    std::streamoff pos = is.tellg();
    if (get_line_ascii(is, awipsLine)) {
        if (awipsLine.length() == 6) {
            header.product_category = awipsLine.substr(0, 3);
            header.product_designator = awipsLine.substr(3, 3);
        } else {
            is.seekg(pos, std::ios::beg);
        }
    }
    return true;
}

bool Parser::ParseCcbHeader(std::istream& is) {
    uint16_t ccb_len_raw;
    std::streampos start = is.tellg();
    if (!is.read(reinterpret_cast<char*>(&ccb_len_raw), 2)) return false;
    
    ccb_len_raw = ntohs(ccb_len_raw);
    ccb_header_.ccb_length = ccb_len_raw & 0x3FFF;
    ccb_header_.ff = ccb_len_raw >> 14;

    if (ccb_header_.ccb_length < 2 || ccb_header_.ccb_length > 512) {
        is.seekg(start, std::ios::beg);
        return false;
    }

    is.seekg(start + static_cast<std::streamoff>(ccb_header_.ccb_length), std::ios::beg);
    return !is.fail();
}

bool Parser::ParseMessageHeader(std::istream& is) {
    if (!is.read(reinterpret_cast<char*>(&message_header_), 18)) return false;

    message_header_.message_code = ntohs(message_header_.message_code);
    message_header_.date_of_message = ntohs(message_header_.date_of_message);
    message_header_.time_of_message = ntohl(message_header_.time_of_message);
    message_header_.length_of_message = ntohl(message_header_.length_of_message);
    message_header_.source_id = ntohs(message_header_.source_id);
    message_header_.destination_id = ntohs(message_header_.destination_id);
    message_header_.number_blocks = ntohs(message_header_.number_blocks);

    return (message_header_.message_code >= 0 && message_header_.message_code < 500);
}

bool Parser::ParseProductDescriptionBlock(std::istream& is) {
    // ProductDescriptionBlock is 102 halfwords (HW) = 204 bytes in the full ICD
    // But the RPG message format only includes HW 10-60 (102 bytes)
    if (!is.read(reinterpret_cast<char*>(&pdb_), 102)) return false;

    pdb_.block_divider = ntohs(pdb_.block_divider);

    pdb_.latitude_raw = ntohl(pdb_.latitude_raw);
    pdb_.longitude_raw = ntohl(pdb_.longitude_raw);
    pdb_.latitude = pdb_.latitude_raw / 1000.0f;
    pdb_.longitude = pdb_.longitude_raw / 1000.0f;

    pdb_.height = ntohs(pdb_.height);
    pdb_.product_code = ntohs(pdb_.product_code);
    pdb_.operational_mode = ntohs(pdb_.operational_mode);
    pdb_.vcp = ntohs(pdb_.vcp);
    pdb_.sequence_number = ntohs(pdb_.sequence_number);
    pdb_.volume_scan_number = ntohs(pdb_.volume_scan_number);
    pdb_.volume_scan_date = ntohs(pdb_.volume_scan_date);
    pdb_.volume_scan_start_time = ntohl(pdb_.volume_scan_start_time);
    pdb_.generation_date = ntohs(pdb_.generation_date);
    pdb_.generation_time = ntohl(pdb_.generation_time);
    pdb_.product_dependent_27 = ntohs(pdb_.product_dependent_27);
    pdb_.product_dependent_28 = ntohs(pdb_.product_dependent_28);
    pdb_.elevation_number = ntohs(pdb_.elevation_number);
    pdb_.product_dependent_30 = ntohs(pdb_.product_dependent_30);

    for (int i = 0; i < 16; ++i) {
        pdb_.data_level_thresholds[i] = ntohs(pdb_.data_level_thresholds[i]);
    }
    
    pdb_.product_dependent_47 = ntohs(pdb_.product_dependent_47);
    pdb_.product_dependent_48 = ntohs(pdb_.product_dependent_48);
    pdb_.product_dependent_49 = ntohs(pdb_.product_dependent_49);
    pdb_.product_dependent_50 = ntohs(pdb_.product_dependent_50);
    pdb_.product_dependent_51 = ntohs(pdb_.product_dependent_51);
    pdb_.product_dependent_52 = ntohs(pdb_.product_dependent_52);
    pdb_.product_dependent_53 = ntohs(pdb_.product_dependent_53);

    pdb_.offset_to_symbology = ntohl(pdb_.offset_to_symbology) * 2;
    pdb_.offset_to_graphic = ntohl(pdb_.offset_to_graphic) * 2;
    pdb_.offset_to_tabular = ntohl(pdb_.offset_to_tabular) * 2;

    return true;
}

bool Parser::ParseSymbologyBlock(std::istream& is) {
    if (!is.read(reinterpret_cast<char*>(&symbology_.block_divider), 2)) return false;
    is.read(reinterpret_cast<char*>(&symbology_.block_id), 2);
    is.read(reinterpret_cast<char*>(&symbology_.length_of_block), 4);
    is.read(reinterpret_cast<char*>(&symbology_.number_of_layers), 2);

    symbology_.block_divider = ntohs(symbology_.block_divider);
    symbology_.block_id = ntohs(symbology_.block_id);
    symbology_.length_of_block = ntohl(symbology_.length_of_block);
    symbology_.number_of_layers = ntohs(symbology_.number_of_layers);

    if (symbology_.block_divider != -1) return false;

    symbology_.layers.clear();
    for (uint16_t i = 0; i < symbology_.number_of_layers; ++i) {
        SymbologyLayer layer;
        if (!is.read(reinterpret_cast<char*>(&layer.layer_divider), 2)) break;
        if (!is.read(reinterpret_cast<char*>(&layer.length_of_layer), 4)) break;
        
        layer.layer_divider = ntohs(layer.layer_divider);
        layer.length_of_layer = ntohl(layer.length_of_layer);
        
        if (layer.length_of_layer == 0 || layer.length_of_layer > 10000000) {
            return symbology_.layers.size() > 0;
        }
        
        layer.data.resize(layer.length_of_layer);
        if (!is.read(reinterpret_cast<char*>(layer.data.data()), layer.length_of_layer)) {
            return symbology_.layers.size() > 0;
        }
        
        symbology_.layers.push_back(std::move(layer));
    }

    return symbology_.layers.size() > 0;
}

void Parser::CaptureTextBlocks(std::istream& is, bool compressed) {
    auto capture = [&](uint32_t offset, std::vector<uint8_t>& out) {
        out.clear();
        if (offset == 0) return;

        // Compressed messages have their 120-byte message/PDB prefix stripped
        // before bzip2 decompression; the PDB offsets still refer to the full
        // RPG message.
        uint32_t adjusted = offset;
        if (compressed && adjusted >= 120) adjusted -= 120;

        is.clear();
        is.seekg(adjusted, std::ios::beg);
        char header[8];
        if (!is.read(header, sizeof(header))) return;

        uint32_t block_length = 0;
        std::memcpy(&block_length, header + 4, 4);
        block_length = ntohl(block_length);
        if (block_length <= 8 || block_length > 1000000) return;

        out.resize(block_length - 8);
        if (!is.read(reinterpret_cast<char*>(out.data()), out.size())) out.clear();
    };

    capture(pdb_.offset_to_graphic, graphic_block_);
    capture(pdb_.offset_to_tabular, tabular_block_);
}

// IEEE-754 float split across two big-endian halfwords of the PDB.
static float PdbFloat(std::uint16_t hi, std::uint16_t lo) {
    const std::uint32_t bits = (static_cast<std::uint32_t>(hi) << 16) | lo;
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// One HW31-46 threshold of a legacy 16-level product (ICD 2620001 Table V;
// same rules as MetPy's LegacyMapper). Returns false for special codes such
// as ND/TH/RF, which carry no value.
static bool LegacyThresholdValue(std::uint16_t th, float& value) {
    const std::uint16_t codes = th >> 8;
    float v = static_cast<float>(th & 0xFFu);
    if (codes & 0x80u) return false;
    if (codes & 0x40u) v *= 0.01f;
    else if (codes & 0x20u) v *= 0.05f;
    else if (codes & 0x10u) v *= 0.1f;
    if (codes & 0x01u) v = -v;
    value = v;
    return true;
}

// Re-quantize a legacy 16-level frame onto the linear 8-bit scale already set
// in frame.qmin/qmax. unit converts the threshold unit (e.g. knots -> m/s).
static void RequantizeLegacy(RadarFrame& frame, const ProductDescriptionBlock& pdb, float unit) {
    std::uint16_t lut[16] = {};
    const float step = (frame.qmax - frame.qmin) / 255.0f;
    for (int i = 0; i < 16; ++i) {
        float v = 0.0f;
        if (step <= 0.0f || !LegacyThresholdValue(pdb.data_level_thresholds[i], v)) {
            lut[i] = 0;
            continue;
        }
        const float level = std::round((v * unit - frame.qmin) / step);
        lut[i] = static_cast<std::uint16_t>(std::clamp(level, 2.0f, 255.0f));
    }
    for (std::uint16_t& stored : frame.data) {
        stored = stored < 16 ? lut[stored] : 0;
    }
}

// Raster products (NCR, NVL) are radar-centred Cartesian grids, row 0 north.
// The store and renderer are polar, so resample once here: 360 one-degree
// rays and gates half a grid cell long, each taking the cell under its centre.
static void RasterToPolar(RadarFrame& frame) {
    const int rows = frame.ray_count;
    const int cols = frame.gate_count;
    const float cell = frame.gate_spacing > 0.0f ? frame.gate_spacing : 1.0f;
    if (rows <= 0 || cols <= 0) return;
    const float gate = cell * 0.5f;
    const float max_range = 0.5f * static_cast<float>(std::min(rows, cols)) * cell;
    const int gates = static_cast<int>(std::floor(max_range / gate));
    const int rays = 360;
    std::vector<std::uint16_t> polar(static_cast<size_t>(rays) * gates, 0);
    for (int r = 0; r < rays; ++r) {
        const double az = (r + 0.5) * M_PI / 180.0;
        const double sa = std::sin(az), ca = std::cos(az);
        for (int g = 0; g < gates; ++g) {
            const double range = (g + 0.5) * gate;
            const int col = static_cast<int>(std::floor(range * sa / cell + cols * 0.5));
            const int row = static_cast<int>(std::floor(rows * 0.5 - range * ca / cell));
            if (col < 0 || col >= cols || row < 0 || row >= rows) continue;
            polar[static_cast<size_t>(r) * gates + g] =
                frame.data[static_cast<size_t>(row) * cols + col];
        }
    }
    frame.data.swap(polar);
    frame.ray_count = rays;
    frame.gate_count = static_cast<uint16_t>(gates);
    frame.gate_spacing = gate;
    frame.first_gate_dist = 0.0f;
}

RadarFrame Parser::ExtractRadarFrame() const {
    RadarFrame frame;
    frame.station_id = wmo_header_.icao;
    frame.product_code = pdb_.product_code;
    frame.timestamp = FormatTimestamp(pdb_.volume_scan_date, pdb_.volume_scan_start_time);
    
    frame.elevation = (int16_t)pdb_.product_dependent_30 * 0.1f;

    // VIL and Digital VIL are volume-integrated composite products, not a
    // single antenna tilt. The elevation-like value in the PDB is not a real
    // tilt, so normalize it before storage to avoid bogus 6.4/19.5-style file
    // names and metadata. This matches the 0.0-only tilt exposed by consumers.
    switch (pdb_.product_code) {
        // Volume/composite products have no antenna tilt; HW30 holds other
        // product-dependent data for them. Store them all as the 0.0 sweep.
        case 32: case 37: case 57: case 134: case 135: case 169: case 170:
        case 172: case 173: case 176: case 177:
            frame.elevation = 0.0f;
            break;
        default:
            break;
    }

    frame.latitude = pdb_.latitude;
    frame.longitude = pdb_.longitude;
    frame.height = pdb_.height;
    frame.qmin = 0.0f;
    frame.qmax = 0.0f;
    
    // Quantization. Every stored frame is linear over levels 0..255 (or
    // 0..65535 for 16-bit frames): value(level) = qmin + level*(qmax-qmin)/max.
    // Levels 0 and 1 are flags (below threshold / no data / range folded) and
    // are never stored. Each product family below was checked gate-by-gate
    // against MetPy's Level III decoder (ICD 2620001).
    const auto& hw = pdb_.data_level_thresholds;
    const int16_t pc = pdb_.product_code;
    switch (pc) {
        case 94: case 99: case 153: case 154: case 155: case 180: case 182: case 186:
        case 32: {
            // Digital base data: value = HW31/10 + (level - 2) * HW32/10.
            const float min_val = static_cast<int16_t>(hw[0]) / 10.0f;
            const float inc_val = static_cast<int16_t>(hw[1]) / 10.0f;
            if (inc_val > 0.0f && inc_val <= 1000.0f) {
                frame.qmin = min_val - 2.0f * inc_val;
                frame.qmax = min_val + 253.0f * inc_val;
            } else if (pc == 99 || pc == 154 || pc == 182) {
                frame.qmin = -64.5f; frame.qmax = 63.0f;
            } else {
                frame.qmin = -33.0f; frame.qmax = 94.5f;
            }
            break;
        }
        case 159: case 161: case 163:
        case 170: case 172: case 173: case 174: case 175: {
            // Generic digital mapper: value = (level - offset) / scale with
            // IEEE floats in HW31-32 (scale) and HW33-34 (offset). Rainfall
            // accumulations come out in hundredths of an inch; store inches.
            const float scale_val = PdbFloat(hw[0], hw[1]);
            const float offset_val = PdbFloat(hw[2], hw[3]);
            const float unit = (pc >= 170) ? 0.01f : 1.0f;
            if (std::isfinite(scale_val) && std::isfinite(offset_val) &&
                std::fabs(scale_val) > 1e-6f) {
                frame.qmin = (0.0f - offset_val) / scale_val * unit;
                frame.qmax = (255.0f - offset_val) / scale_val * unit;
            }
            break;
        }
        case 165: case 177:
            // Hydrometeor classification: the level is the class code
            // (10 biological ... 140 unknown, 150 range folded). Store it as is.
            frame.qmin = 0.0f;
            frame.qmax = 255.0f;
            break;
        case 135: {
            // Enhanced echo tops: kft = (level & mask) / scale - offset. The
            // radial handler already strips the "topped" bit (HW34).
            float scale_val = static_cast<float>(hw[1]);
            float offset_val = static_cast<float>(hw[2]);
            if (scale_val <= 0.0f) scale_val = 1.0f;
            if (hw[2] == 0) offset_val = 2.0f;
            frame.qmin = (0.0f / scale_val) - offset_val;
            frame.qmax = (255.0f / scale_val) - offset_val;
            break;
        }
        case 176:
            // Digital instantaneous precipitation rate: 16-bit levels,
            // inches/hour = level / scale (HW31-32 float, normally 1000).
            {
                float scale_val = PdbFloat(hw[0], hw[1]);
                if (!std::isfinite(scale_val) || scale_val <= 0.0f) scale_val = 1000.0f;
                frame.qmin = 0.0f;
                frame.qmax = 65535.0f / scale_val;
                frame.storage_bits = 16;
            }
            break;
        case 56:
            // Legacy 16-level SRM is re-quantized below onto the digital
            // velocity scale (0.5 m/s steps) so it shares the velocity palette.
            frame.qmin = -64.5f; frame.qmax = 63.0f;
            break;
        case 37:
            // Legacy 16-level composite reflectivity, re-quantized below onto
            // the digital reflectivity scale (0.5 dBZ steps).
            frame.qmin = -33.0f; frame.qmax = 94.5f;
            break;
        case 169: case 78: case 79: case 80:
            // Legacy 16-level rainfall, re-quantized below to 0.05 in steps.
            frame.qmin = -0.10f; frame.qmax = -0.10f + 255.0f * 0.05f;
            break;
        case 134: case 57:
            // VIL products are decoded to kg/m^2 below.
            frame.qmin = 0.0f; frame.qmax = 100.0f;
            break;
        case 30:
            frame.qmin = 0.0f; frame.qmax = 64.0f;
            break;
        default:
            break;
    }

    frame.ray_count = 0;
    frame.gate_count = 0;
    frame.gate_spacing = 0.0f;
    frame.first_gate_dist = 0.0f;

    if (symbology_.layers.empty()) {
        return frame;
    }

    PacketContext ctx{pdb_.product_code, pdb_};
    auto& registry = PacketHandlerRegistry::Instance();
    
    for (const auto& layer : symbology_.layers) {
        std::stringstream ss;
        ss.rdbuf()->pubsetbuf(
            const_cast<char*>(reinterpret_cast<const char*>(layer.data.data())),
            static_cast<std::streamsize>(layer.data.size()));
        ss.seekg(0);
        
        while (ss.peek() != EOF) {
            uint16_t packet_code;
            if (!ss.read(reinterpret_cast<char*>(&packet_code), 2)) break;
            packet_code = ntohs(packet_code);

            registry.ParsePacket(ss, packet_code, ctx, frame);
            
            if (frame.ray_count > 0 && frame.gate_count > 0) {
                break;
            }
        }
        if (frame.ray_count > 0 && frame.gate_count > 0) {
            break;
        }
    }

    if (frame.ray_count > 0 && frame.gate_count > 0 && !frame.data.empty()) {
        const bool raster = (pc == 37 || pc == 57);
        if (raster) RasterToPolar(frame);
        if (pc == 134) {
            DecodeDigitalVil(frame, pdb_);
        } else if (pc == 57) {
            DecodeLegacyVil(frame, pdb_);
        } else if (pc == 56) {
            RequantizeLegacy(frame, pdb_, 0.514444f);   // knots -> m/s
        } else if (pc == 37 || pc == 169 || pc == 78 || pc == 79 || pc == 80) {
            RequantizeLegacy(frame, pdb_, 1.0f);
        }
    }

    return frame;
}

FeatureFrame Parser::ExtractFeatureFrame() const {
    FeatureFrame frame;
    frame.station_id = wmo_header_.icao;
    frame.product_code = pdb_.product_code;
    frame.product_name = GetProductName(pdb_.product_code);
    frame.timestamp = FormatTimestamp(pdb_.volume_scan_date, pdb_.volume_scan_start_time);
    frame.elevation = 0.0f; // Storm-cell products are not antenna tilts.
    frame.latitude = pdb_.latitude;
    frame.longitude = pdb_.longitude;

    for (const auto& layer : symbology_.layers) {
        ParseFeaturePackets(layer.data, frame.features, 0);
    }

    AddTextLines(graphic_block_, frame.text_lines);
    AddTextLines(tabular_block_, frame.text_lines);
    return frame;
}

bool Parser::Decompress(std::istream& is, std::string& out) {
    // Reuse one inflate stream per thread; init/end allocate the inflate
    // state and are expensive per message.
    thread_local z_stream strm{};
    thread_local bool strm_inited = false;
    if (!strm_inited) {
        strm.zalloc = Z_NULL; strm.zfree = Z_NULL; strm.opaque = Z_NULL;
        strm.avail_in = 0; strm.next_in = Z_NULL;
        if (inflateInit2(&strm, 15 + 32) != Z_OK) return false;
        strm_inited = true;
    } else {
        inflateReset(&strm);
        strm.avail_in = 0;
        strm.next_in = Z_NULL;
    }
    thread_local unsigned char in[16384], out_chunk[65536];
    int ret = Z_OK;
    do {
        is.read(reinterpret_cast<char*>(in), sizeof(in));
        strm.avail_in = (uInt)is.gcount();
        if (strm.avail_in == 0) break;
        strm.next_in = in;
        do {
            strm.avail_out = sizeof(out_chunk); strm.next_out = out_chunk;
            ret = inflate(&strm, Z_NO_FLUSH);
            if (ret < 0 && ret != Z_BUF_ERROR) {
                // Reset for next use; stream is reused across messages.
                inflateReset(&strm);
                return false;
            }
            out.append(reinterpret_cast<char*>(out_chunk), sizeof(out_chunk) - strm.avail_out);
        } while (strm.avail_out == 0);
        if (ret == Z_STREAM_END && !is.eof()) {
            int next;
            while ((next = is.peek()) != EOF && next != 0x78 && next != 0x1f) is.get();
            if (is.peek() != EOF) { inflateReset(&strm); ret = Z_OK; }
        }
    } while (ret != Z_STREAM_END && !is.eof());
    return ret == Z_STREAM_END || ret == Z_OK;
}

bool Parser::IsCompressionEnabled() const {
    static const std::set<int> compressedProducts = {
       32,  94,  99,  113, 134, 135, 138, 149, 152, 153, 154, 155, 159,
       161, 163, 165, 167, 168, 170, 172, 173, 174, 175, 176, 177, 178,
       179, 180, 182, 186, 189, 190, 191, 192, 193, 195, 197, 202};
    if (compressedProducts.find(pdb_.product_code) != compressedProducts.end()) {
        // ICD Table V: HW 51 is the Compression Indicator for modern digital products
        return (pdb_.product_dependent_51 == 1);
    }
    return false;
}

bool Parser::DecompressBzip2(std::istream& is, std::ostream& os, size_t compressed_size) {
    if (compressed_size == 0) return true;
    std::vector<char> compressed_data(compressed_size);
    if (!is.read(compressed_data.data(), compressed_size)) return false;
    
    bz_stream strm;
    strm.bzalloc = NULL; strm.bzfree = NULL; strm.opaque = NULL;
    strm.next_in = compressed_data.data(); strm.avail_in = (unsigned int)compressed_size;
    int ret = BZ2_bzDecompressInit(&strm, 0, 0);
    if (ret != BZ_OK) return false;
    
    const size_t OUT_CHUNK = 65536;
    char out[OUT_CHUNK];
    do {
        strm.next_out = out; strm.avail_out = OUT_CHUNK;
        ret = BZ2_bzDecompress(&strm);
        if (ret != BZ_OK && ret != BZ_STREAM_END) {
            BZ2_bzDecompressEnd(&strm);
            return false;
        }
        os.write(out, OUT_CHUNK - strm.avail_out);
    } while (ret != BZ_STREAM_END);
    BZ2_bzDecompressEnd(&strm);
    return true;
}

std::string Parser::FormatTimestamp(uint16_t volume_scan_date, uint32_t volume_scan_start_time) const {
    static const std::time_t NEXRAD_EPOCH_SECONDS = -86400;
    
    std::time_t days_since_epoch = static_cast<std::time_t>(volume_scan_date);
    // ICD 2620001AD: PDB HW 22-23 are seconds after midnight GMT, not ms.
    std::time_t seconds_of_day = static_cast<std::time_t>(volume_scan_start_time);
    
    std::time_t epoch_seconds = NEXRAD_EPOCH_SECONDS + (days_since_epoch * 86400) + seconds_of_day;
    
    struct tm* tm_info = std::gmtime(&epoch_seconds);
    
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y%m%d_%H%M%S", tm_info);
    
    return std::string(buffer);
}

} // namespace sci::l3
