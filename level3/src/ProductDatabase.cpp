#include "sci/l3/ProductDatabase.h"

namespace sci::l3 {

ProductDatabase& ProductDatabase::Instance() {
    static ProductDatabase instance;
    return instance;
}

ProductDatabase::ProductDatabase() {
    InitializeProducts();
    BuildAwipsLookup();
}

void ProductDatabase::InitializeProducts() {
    auto add_product = [this](int16_t code, const char* name, const char* desc,
                              const std::vector<const char*>& awips, const char* cat, const char* storage_cat,
                              bool compressed, const std::vector<uint16_t>& packets) {
        ProductInfo info;
        info.code = code;
        info.name = name;
        info.description = desc;
        info.category = cat;
        info.storage_category = storage_cat;
        info.is_compressed = compressed;

        for (int i = 0; i < 9; ++i) {
            info.awips_names[i] = (i < (int)awips.size()) ? awips[i] : "";
        }

        for (int i = 0; i < 8; ++i) {
            info.supported_packet_types[i] = (i < (int)packets.size()) ? packets[i] : 0;
        }

        products_[code] = info;
    };
    //add_product(CODE, NAME, DESC, {AWIPS}, CAT, STORAGE_CAT, compressed, {packets});
    //
    // Only products that the NWS still publishes to the unidata-nexrad-level3
    // bucket are listed: every AWIPS name costs one S3 listing per station per
    // poll, so retired products (N0R/N0V/N0Q/N0U families, NSW, N1P/N3P/NTP,
    // DPA, SPD, DSP, SDW, TRU) were removed after checking the live bucket on
    // 2026-12-08. Legacy NVL (57) and OHA (169) were dropped on 2026-12-11:
    // DVL (134) and DAA (170) carry the same fields at higher resolution. The storage category is the product id StratoForm requests.
    // AWIPS letters: NY = lowest (SAILS) cut, N0 = 0.5, NA = 0.9, N1 = 1.3,
    // NB = 1.8, N2 = 2.4, N3 = 3.1 degrees on most VCPs.
    add_product(37, "NCR", "Composite Reflectivity", {"NCR"}, "reflectivity", "composite_reflectivity", false, {0xBA07});
    add_product(56, "SRM", "Storm Relative Mean Radial Velocity", {"N0S"}, "velocity", "storm_relative_velocity", false, {0xAF1F});
    // Symbology-based (non-grid) storm-cell products. These are stored through
    // FeatureFrame rather than the ray/gate bitmask path. NHI/NTV only appear
    // when the RPG detects hail/TVS, so they are often absent for hours.
    add_product(58, "STI", "Storm Tracking Information", {"NST"}, "storm_tracks", "storm_tracks", false, {2, 6, 9, 15, 23, 24, 25, 8});
    add_product(59, "HI", "Hail Index", {"NHI"}, "hail_index", "hail_index", false, {13, 14, 15, 19, 8, 10});
    add_product(61, "TVS", "Tornado Vortex Signature", {"NTV"}, "tornado", "tornado", false, {12, 15, 20, 26, 8, 10});
    // Digital velocity (99) is only published above the super-res cuts, so it
    // is stored with super-res velocity (154): together they give StratoForm
    // one velocity product with every tilt (0.5-1.3 at 0.5 deg azimuth,
    // 1.8-3.1 at 1 deg). Both use the same 0.5 m/s level scale.
    add_product(99, "DV", "Digital Velocity", {"NBU", "N2U", "N3U"}, "digital_velocity", "super_res_velocity", true, {16});
    add_product(134, "DVL", "Digital Vertically Integrated Liquid", {"DVL"}, "vil", "digital_vil", true, {16});
    add_product(135, "EET", "Enhanced Echo Tops", {"EET"}, "echo_tops", "enhanced_echo_tops", true, {16});
    add_product(153, "SDR", "Super-Resolution Reflectivity", {"NYB", "N0B", "NAB", "N1B", "NBB", "N2B", "N3B"}, "super_res", "super_res_reflectivity", true, {16});
    add_product(154, "SDV", "Super-Resolution Velocity", {"NYG", "N0G", "NAG", "N1G"}, "super_res", "super_res_velocity", true, {16});
    add_product(159, "DZD", "Digital Differential Reflectivity", {"NYX", "N0X", "NAX", "N1X", "NBX", "N2X", "N3X"}, "differential_reflectivity", "differential_reflectivity", true, {16});
    add_product(161, "DCC", "Digital Correlation Coefficient", {"NYC", "N0C", "NAC", "N1C", "NBC", "N2C", "N3C"}, "correlation_coefficient", "correlation_coefficient", true, {16});
    add_product(163, "DKD", "Digital Specific Differential Phase", {"NYK", "N0K", "NAK", "N1K", "NBK", "N2K", "N3K"}, "specific_differential_phase", "specific_differential_phase", true, {16});
    add_product(165, "DHC", "Digital Hydrometeor Classification", {"NYH", "N0H", "NAH", "N1H", "NBH", "N2H", "N3H"}, "hydrometeor_classification", "hydrometeor_classification", true, {16});
    add_product(170, "DAA", "Digital Accumulation Array", {"DAA"}, "digital_acc_array", "digital_acc_array", true, {16});
    add_product(172, "DTA", "Digital Storm Total Accumulation", {"DTA"}, "digital_storm_total_acc", "digital_storm_total_acc", true, {16});
    // DUA is user-selectable; the bucket only carries the 3-hour (DU3) and
    // 24-hour (DU6) runs, which share product code 173. Only DU3 is stored so
    // the code-to-category mapping stays one-to-one.
    add_product(173, "DUA", "Digital 3-Hour Accumulation", {"DU3"}, "precipitation", "three_hour_rainfall", true, {16});
    add_product(176, "DPR", "Digital Instantaneous Precipitation Rate", {"DPR"}, "precipitation", "precip_rate", true, {28});
    add_product(177, "HHC", "Hybrid Hydrometeor Classification", {"HHC"}, "hydrometeor_classification", "hydrometeor_classification", true, {16});
    add_product(180, "TDR", "Digital Reflectivity (Long Range)", {"TZ0", "TZ1", "TZ2"}, "digital_reflectivity_long", "digital_reflectivity_long", true, {16});
    add_product(182, "TDV", "Digital Velocity (Long Range)", {"TV0", "TV1", "TV2"}, "digital_velocity_long", "digital_velocity_long", true, {16});
    // Internal: station precipitation type generated from MRMS consensus.
    add_product(199, "PCT", "Precipitation Type", {}, "precip_type", "precip_type", true, {8});
}

void ProductDatabase::BuildAwipsLookup() {
    for (const auto& pair : products_) {
        const ProductInfo& info = pair.second;
        for (int i = 0; i < 9; ++i) {
            if (info.awips_names[i] && info.awips_names[i][0] != '\0') {
                awips_to_code_[info.awips_names[i]] = info.code;
            }
        }
    }
}

const ProductInfo* ProductDatabase::GetProductInfo(int16_t code) const {
    auto it = products_.find(code);
    if (it != products_.end()) {
        return &it->second;
    }
    return nullptr;
}

const ProductInfo* ProductDatabase::FindByAwipsName(const std::string& awips_name) const {
    auto it = awips_to_code_.find(awips_name);
    if (it != awips_to_code_.end()) {
        return GetProductInfo(it->second);
    }
    return nullptr;
}

const char* ProductDatabase::GetProductName(int16_t code) const {
    const auto* info = GetProductInfo(code);
    return info ? info->name : "Unknown";
}

const char* ProductDatabase::GetProductDescription(int16_t code) const {
    const auto* info = GetProductInfo(code);
    return info ? info->description : "Unknown product";
}

const char* ProductDatabase::GetProductCategory(int16_t code) const {
    const auto* info = GetProductInfo(code);
    return info ? info->category : "unknown";
}

const char* ProductDatabase::GetProductStorageCategory(int16_t code) const {
    const auto* info = GetProductInfo(code);
    return info ? info->storage_category : "unknown";
}

bool ProductDatabase::IsCompressed(int16_t code) const {
    const auto* info = GetProductInfo(code);
    return info ? info->is_compressed : false;
}

bool ProductDatabase::SupportsPacketType(int16_t product_code, uint16_t packet_code) const {
    const auto* info = GetProductInfo(product_code);
    if (!info) return false;

    for (int i = 0; i < 8; ++i) {
        if (info->supported_packet_types[i] == 0) break;
        if (info->supported_packet_types[i] == packet_code) return true;
    }
    return false;
}

std::vector<int16_t> ProductDatabase::GetAllProductCodes() const {
    std::vector<int16_t> codes;
    for (const auto& pair : products_) {
        codes.push_back(pair.first);
    }
    return codes;
}

std::vector<std::string> ProductDatabase::GetAllAwipsNames() const {
    std::vector<std::string> names;
    for (const auto& pair : awips_to_code_) {
        names.push_back(pair.first);
    }
    return names;
}

} // namespace sci::l3
