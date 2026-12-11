#include "sci/l3/LevelIII_Parser.h"
#include "sci/l3/RdaWriter.h"
#include "sci/l3/RdaReader.h"
#include <iostream>
#include <filesystem>
#include <vector>
#include <algorithm>
#include <sstream>
#include <iomanip>

namespace fs = std::filesystem;

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <input_dir_or_file> <output_dir> [options]" << std::endl;
        std::cerr << "Options:" << std::endl;
        std::cerr << "  --bits 8|16          Storage bit depth (default: 8)" << std::endl;
        std::cerr << "  --help               Show this help message" << std::endl;
        return 1;
    }

    std::string input_path = argv[1];
    std::string output_dir = argv[2];
    uint8_t storage_bits = 8;

    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--bits" && i + 1 < argc) {
            storage_bits = static_cast<uint8_t>(std::stoi(argv[++i]));
        } else if (arg == "--model-dir" && i + 1 < argc) {
            ++i;  // The dual-pol classifier was removed; flag kept for old scripts.
            std::cerr << "--model-dir is ignored: the classifier was removed" << std::endl;
        } else if (arg == "--model-code" && i + 1 < argc) {
            ++i;
        } else if (arg == "--help") {
            std::cerr << "Usage: " << argv[0] << " <input_dir_or_file> <output_dir> [options]" << std::endl;
            std::cerr << "Options:" << std::endl;
            std::cerr << "  --bits 8|16          Storage bit depth (default: 8)" << std::endl;
            return 0;
        }
    }

    if (storage_bits != 8 && storage_bits != 16) {
        std::cerr << "Error: bits must be 8 or 16" << std::endl;
        return 1;
    }

    if (!fs::exists(output_dir)) {
        if (!fs::create_directories(output_dir)) {
            std::cerr << "Error: Could not create output directory: " << output_dir << std::endl;
            return 1;
        }
    }

    std::vector<fs::path> files;
    if (fs::is_directory(input_path)) {
        for (const auto& entry : fs::directory_iterator(input_path)) {
            if (entry.is_regular_file()) {
                files.push_back(entry.path());
            }
        }
    } else {
        files.push_back(input_path);
    }

    std::cout << "Processing " << files.size() << " files..." << std::endl;

    int success_count = 0;
    for (const auto& file : files) {
        sci::l3::Parser parser;
        if (parser.LoadFile(file.string())) {
            const int16_t product_code = parser.product_description_block().product_code;
            if (sci::l3::IsFeatureProduct(product_code)) {
                sci::l3::FeatureFrame feature = parser.ExtractFeatureFrame();
                const char* storage_category = sci::l3::GetProductStorageCategory(feature.product_code);

                fs::path feature_dir = fs::path(output_dir) / feature.station_id / storage_category / feature.timestamp;
                if (!fs::exists(feature_dir) && !fs::create_directories(feature_dir)) {
                    std::cerr << "Failed to create feature directory: " << feature_dir << std::endl;
                    continue;
                }

                const fs::path out_path = feature_dir / "0.0.RDA";
                if (sci::l3::RdaWriter::WriteFeature(out_path.string(), feature)) {
                    std::cout << "✓ " << file.filename() << " -> " << feature.station_id << "/"
                              << storage_category << "/" << feature.timestamp << "/0.0.RDA"
                              << " (" << feature.features.size() << " features, "
                              << feature.text_lines.size() << " text lines)" << std::endl;
                    success_count++;
                } else {
                    std::cerr << "Failed to write feature product: " << out_path << std::endl;
                }
                continue;
            }

            sci::l3::RadarFrame frame = parser.ExtractRadarFrame();
            // Native 16-bit products (DPR, DVL) keep their own depth.
            if (!frame.native16) frame.storage_bits = storage_bits;
            
            const char* storage_category = sci::l3::GetProductStorageCategory(frame.product_code);
            const char* product_name = sci::l3::GetProductName(frame.product_code);
            
            fs::path station_dir = fs::path(output_dir) / frame.station_id;
            if (!fs::exists(station_dir)) {
                if (!fs::create_directories(station_dir)) {
                    std::cerr << "Failed to create station directory: " << station_dir << std::endl;
                    continue;
                }
            }
            
            fs::path category_dir = station_dir / storage_category;
            if (!fs::exists(category_dir)) {
                if (!fs::create_directories(category_dir)) {
                    std::cerr << "Failed to create category directory: " << category_dir << std::endl;
                    continue;
                }
            }
            
            fs::path timestamp_dir = category_dir / frame.timestamp;
            if (!fs::exists(timestamp_dir)) {
                if (!fs::create_directories(timestamp_dir)) {
                    std::cerr << "Failed to create timestamp directory: " << timestamp_dir << std::endl;
                    continue;
                }
            }
            
            std::ostringstream elev_str;
            elev_str << std::fixed << std::setprecision(1) << frame.elevation;
            std::string out_name = elev_str.str() + ".RDA";
            fs::path out_path = timestamp_dir / out_name;
            
            if (sci::l3::RdaWriter::Write(out_path.string(), frame)) {
                std::cout << "✓ " << file.filename() << " -> " << frame.station_id << "/" << storage_category << "/" << frame.timestamp << "/" << out_name << std::endl;
                success_count++;
            } else {
                std::cerr << "Failed to write " << out_name << std::endl;
            }
        } else {
            std::cerr << "Failed to parse " << file.filename() << std::endl;
        }
    }

    std::cout << "Finished. Successfully processed " << success_count << "/" << files.size() << " files." << std::endl;

    return 0;
}
