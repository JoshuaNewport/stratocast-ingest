// l2-convert - convert one Level II volume to .RDA frames with the same
// writer stratoform-l2 uses (one sweep per tilt, dealiased velocity, 16-bit).
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "sci/l2/FrameStorageManager.h"
#include "sci/l2/FrameWriter.h"
#include "sci/l2/RadarParser.h"

using namespace sci::l2;

namespace {

void usage(const char* argv0) {
    std::cerr << "Usage: " << argv0 << " <level2_file> [options]\n"
              << "  --out DIR          output directory (default: ./data)\n"
              << "  --station ID       station id written to the frames (default: TEST)\n"
              << "  --timestamp T      YYYYMMDD_HHMMSS (default: 20260215_000000)\n"
              << "  --products a,b,..  moments (default: all six)\n";
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string item; std::getline(ss, item, ',');) {
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string(argv[1]) == "--help") {
        usage(argv[0]);
        return argc < 2 ? 1 : 0;
    }

    const std::string filename = argv[1];
    std::string out_dir = "./data";
    std::string station = "TEST";
    std::string timestamp = "20260215_000000";
    std::vector<std::string> products = {"reflectivity", "velocity", "spectrum_width",
                                         "differential_reflectivity", "correlation_coefficient",
                                         "differential_phase"};
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (i + 1 >= argc) {
            usage(argv[0]);
            return 1;
        }
        if (arg == "--out") out_dir = argv[++i];
        else if (arg == "--station") station = argv[++i];
        else if (arg == "--timestamp") timestamp = argv[++i];
        else if (arg == "--products") products = split(argv[++i]);
        else {
            usage(argv[0]);
            return 1;
        }
    }

    std::ifstream file(filename, std::ios::binary);
    if (!file) {
        std::cerr << "Could not open " << filename << std::endl;
        return 1;
    }
    std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    auto frames = parse_nexrad_level2_multi(buffer, station, timestamp, products, nullptr, true);
    if (frames.empty()) {
        std::cerr << "Failed to parse " << filename << std::endl;
        return 1;
    }

    FrameStorageManager storage(out_dir);
    int failures = 0;
    for (const auto& product : products) {
        auto it = frames.find(product);
        if (it == frames.end() || !it->second) {
            std::cerr << product << ": not in volume" << std::endl;
            continue;
        }
        const FrameWriteResult result =
            write_rda_frames(storage, *it->second, station, product, timestamp, true, true);
        std::cout << product << ": " << result.tilts << " tilts"
                  << (result.volume ? " + volume" : "") << std::endl;
        if (result.tilts == 0) ++failures;
    }
    for (const auto& product : products) storage.update_index(station, product);
    std::cout << "Wrote " << out_dir << "/" << station << "/<product>/" << timestamp << "/" << std::endl;
    return failures == 0 ? 0 : 1;
}
