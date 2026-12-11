// MRMS -> lightweight RDA processor.
//
// This tool fetches real NOAA/NCEP MRMS GRIB2 products, resamples them into a
// polar pseudo-station geometry, and writes .RDA files that StratoCast can load
// exactly like an individual NEXRAD station. It deliberately reuses the
// Level III (sci::l3) RDA writer/reader so the binary layout and quantization
// metadata stay identical to the existing pipeline.

#include "sci/mrms/MrmsProcessor.h"
#include "sci/core/DataRoot.h"
#include "sci/core/Env.h"
#include "sci/l3/RdaReader.h"
#include "sci/l3/RdaWriter.h"
#include "sci/l3/LevelIII_Types.h"
#include "sci/aws/S3.h"
#include "sci/aws/Sdk.h"

#include <curl/curl.h>
#include <eccodes.h>
#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace sci::mrms {

// The pseudo-station frames are written with the Level III RDA types.
using namespace sci::l3;

namespace {

// Every MRMS tuning variable is read as SC_MRMS_<NAME>; the pre-merge name
// MRMS_<NAME> still works as a deprecated fallback. Callers pass the legacy
// name so the many A/B switches below keep their documented spelling.
const char* mrmsEnv(const char* legacyName) {
    const std::string name = std::string("SC_") + legacyName;
    return sci::core::getenv_compat(name.c_str(), legacyName);
}

constexpr const char* kStation = "MRMS";
// Use the national raw composite (max-reflectivity) product. The old
// MergedReflectivityQC URL is a 3-D mosaic with one CAPPIS level per file, so
// its valid cells only appear inside individual radar coverage. The composite
// fills the CONUS mosaic instead of rendering as radar-site circles.
constexpr const char* kReflectivityUrl =
    "https://mrms.ncep.noaa.gov/2D/MergedReflectivityComposite/"
    "MRMS_MergedReflectivityComposite.latest.grib2.gz";
constexpr const char* kPrecipFlagUrl =
    "https://mrms.ncep.noaa.gov/2D/PrecipFlag/"
    "MRMS_PrecipFlag.latest.grib2.gz";
// The same products on the public NOAA MRMS bucket (sci::aws::kMrmsBucket),
// read through the shared S3 code used by the Level II/III daemons. Keys are
// CONUS/<product>/<YYYYMMDD>/MRMS_<product>_<YYYYMMDD-HHMMSS>.grib2.gz. The NCEP
// .latest URLs above are the fallback when S3 is unreachable.
constexpr const char* kReflectivityS3Product = "MergedReflectivityComposite_00.50";
constexpr const char* kPrecipFlagS3Product = "PrecipFlag_00.00";

constexpr int16_t kReflectivityProductCode = 110;  // category: reflectivity
constexpr int16_t kPrecipProductCode = 177;        // category: hydrometeor_classification

// MRMS PrecipFlag is a pure categorical overlay. The RDA value carries only
// the type: 1 = empty, 2 = rain, 3 = snow, 4 = sleet, 5 = freezing rain.
// Operational MRMS PrecipFlag has no native sleet/freezing-rain category. The
// default map uses real HRRR categorical fields (CRAIN/CSNOW/CICEP/CFRZR) as
// the authoritative base, with real MRMS flags and recent METAR present weather
// still casting weighted votes. MRMS and METAR cast one vote per native cell;
// HRRR casts two. MRMS snow wins wherever HRRR does not show snow. A recent
// METAR temperature/dewpoint fact-check rejects HRRR frozen classes when the
// wet-bulb band is warm, and rejects HRRR rain when the station reports frozen
// precipitation in a near-freezing band. The temperature check is suppressed
// where real HRRR orography shows the station is far below the target cell, so
// warm valley stations do not veto mountain snow. HRRR snow also receives one
// extra vote where nearby real MRMS/HRRR snow supports it. Remaining ties resolve
// MRMS > HRRR > METAR, and no class is written where no real source votes.
// MRMS_HRRR_AUTHORITATIVE=0 restores the weighted consensus baseline;
// MRMS_PRECIP_CONSENSUS=0 restores the reverted MRMS/HRRR gated baseline.
// --hrrr-only or MRMS_HRRR_ONLY=1 keeps only real HRRR classes and is the
// explicit HRRR-only mode. Intensity/color comes from the collocated
// reflectivity frame, never from the type overlay, and a cell is written only
// where that displayed reflectivity is visible.
constexpr uint16_t kPrecipTypeEmpty = 1;
constexpr uint16_t kPrecipTypeRain = 2;
constexpr uint16_t kPrecipTypeSnow = 3;
constexpr uint16_t kPrecipTypeSleet = 4;
constexpr uint16_t kPrecipTypeFreezingRain = 5;
// HrrrTypes is a separate full-grid array: 0 means no HRRR category, while
// 2..5 use the same overlay IDs as the MRMS precip-type field.
constexpr uint8_t kHrrrTypeEmpty = 0;
constexpr double kPrecipMinVisibleDbz = -20.0;  // mirrors the default render range

// Real HRRR categorical fields, fetched through the NOMADS GRIB2 subset
// service so each cycle transfers only the surface fields over the MRMS domain
// instead of the full ~150 MB CONUS file.
constexpr const char* kHrrrFilterUrl =
    "https://nomads.ncep.noaa.gov/cgi-bin/filter_hrrr_sub.pl";
constexpr int kHrrrMaxValidityOffsetMinutes = 45;

// HRRR pressure-level temperatures come from the hourly wrfprsf files. The
// .idx inventory plus HTTP byte ranges keep this to the nine real temperature
// messages from 1000 mb through 700 mb instead of the full ~400 MB file.
constexpr const char* kHrrrPressureBaseUrl =
    "https://nomads.ncep.noaa.gov/pub/data/nccf/com/hrrr/prod/hrrr.";
constexpr int kProfileLevels[] = {1000, 975, 950, 925, 900, 850, 800, 750, 700};
constexpr size_t kProfileLevelCount = sizeof(kProfileLevels) / sizeof(kProfileLevels[0]);
constexpr long kParamTmp2m = 167;
constexpr long kParamDpt2m = 168;
constexpr long kParamTmpPressure = 130;
// Real HRRR 850 and 700 mb winds, fetched with the temperature profile. Their
// layer mean is the steering wind that carries falling precipitation away from
// where the radar beam sampled it; single-site precip type corrects for that.
constexpr long kParamUWind = 131;
constexpr long kParamVWind = 132;
constexpr int kSteeringLevels[] = {850, 700};
constexpr double kSteeringGridStepDeg = 0.1;
constexpr size_t kRangeUWindBase = 100;
constexpr size_t kRangeVWindBase = 200;
constexpr long kParamHrrrSnow = 260032;
// HRRR surface orography ("orog") from the same NOMADS subset response. It is
// real model terrain height in metres, used only to compare METAR station
// elevation before applying a surface temperature fact-check.
constexpr long kParamHrrrOrography = 228002;
constexpr int16_t kMissingTemp = std::numeric_limits<int16_t>::min();
constexpr int16_t kMissingTerrain = std::numeric_limits<int16_t>::min();
constexpr int16_t kMissingElevation = std::numeric_limits<int16_t>::min();
constexpr int kDefaultMetarElevationMatchM = 300;

// Real HRRR rain fills native MRMS "no precipitation" cells; MRMS observed
// rain stays authoritative and is never changed to HRRR snow by the snow
// correction. Real HRRR sleet/freezing rain may override either observed
// class only where the real surface-to-700mb profile supports that phase.
// The A/B env switches remain available to reproduce the old behavior.
constexpr bool kDefaultHrrrRainFill = true;
constexpr bool kDefaultHrrrSnowFill = false;

// Raw sentinels injected only into the in-memory MRMS flag grid. They map to
// the existing type-only overlay IDs, so polar and Cartesian samplers need no
// changes and the written RDA still contains only 1..5.
constexpr double kRawHrrrRain = 200.0;
constexpr double kRawHrrrSnow = 203.0;
constexpr double kRawHrrrSleet = 201.0;
constexpr double kRawHrrrFreezingRain = 202.0;

// Real-source weights used by the authoritative-base consensus. HRRR has the
// base authority; MRMS snow and recent METAR fact-checks are explicit above it.
constexpr int kMrmsVoteWeight = 1;
constexpr int kHrrrVoteWeight = 2;
constexpr int kMetarVoteWeight = 1;
constexpr int kSnowSupportBonus = 1;

struct PolarGeometry {
    uint16_t rayCount = 1440;
    uint16_t gateCount = 6000;
    double gateSpacingKm = 0.5;
    double radiusKm = 3000.0;
};

struct Options {
    fs::path dataDir = sci::core::resolve_data_dir("mrms");
    bool dataDirFromCli = false;
    bool once = false;
    bool validate = false;
    bool hrrrOnly = false;
    int intervalSeconds = 120;
    int maxFrames = 180;
    double centerLat = 39.5;
    double centerLon = -98.5;

    // Cartesian output keeps MRMS's native east/down grid instead of
    // resampling it into pseudo-radar polar bins. 0.02 degrees is a 2x
    // downsample of the ~0.01-degree source grid.
    bool useGrid = true;
    double gridStepDeg = 0.02;

    // Real HRRR categorical extension. It can be disabled for A/B testing
    // without changing the MRMS station/product contract.
    bool useHrrr = true;

    // Polar fallback geometry, used only with --polar. Half-kilometer gates
    // oversample the ~1 km source slightly; a quarter-degree azimuth keeps
    // both products aligned across the full 3000 km national radius.
    PolarGeometry reflectivityGeometry{1440, 6000, 0.5, 3000.0};

    // Precipitation type uses the same polar geometry so its encoded type and
    // collocated reflectivity intensity line up exactly.
    PolarGeometry precipGeometry{1440, 6000, 0.5, 3000.0};
};

struct GribGrid {
    long ni = 0;
    long nj = 0;
    double latFirst = 0.0;
    double lonFirst = 0.0;
    double latLast = 0.0;
    double lonLast = 0.0;
    double di = 0.0;
    double dj = 0.0;
    long scanningMode = 0;
};

struct GribData {
    std::string timestamp;
    GribGrid grid;
    std::vector<double> values;
};

// HRRR categorical types resampled onto the observed MRMS grid. Values are
// already overlay IDs: 0 = none, 2 = rain, 3 = snow, 4 = sleet, 5 = freezing rain.
struct HrrrTypes {
    std::string timestamp;  // validity time of the selected HRRR messages
    long nlat = 0;
    long nlon = 0;
    double latMax = 0.0;
    double lonWest = 0.0;
    double stepDeg = 0.0;
    std::vector<uint8_t> data;
    std::vector<int16_t> terrainM;  // real HRRR orography on the same grid
};

// Real HRRR temperatures on the MRMS grid. Values are Celsius * 10 in int16_t
// to keep the full surface-to-700 mb profile affordable at national grid size.
// kMissingTemp marks cells the model does not cover at that level.
struct HrrrProfile {
    std::string timestamp;
    long nlat = 0;
    long nlon = 0;
    double latMax = 0.0;
    double lonWest = 0.0;
    double stepDeg = 0.0;
    bool has2m = false;
    bool has2mDew = false;
    std::vector<int16_t> t2mC;
    std::vector<int16_t> t2mDewC;
    std::array<std::vector<int16_t>, kProfileLevelCount> levelC;
    std::array<bool, kProfileLevelCount> levelValid{};
    // Index into kProfileLevels of the lowest pressure level that lies above
    // the real HRRR terrain at each cell (kProfileLevelCount when none does).
    // Over high terrain the 1000..850 mb levels are underground and HRRR fills
    // them by downward extrapolation, so they must not be read as a warm layer
    // aloft. Empty when terrain is unavailable: every level is then treated as
    // above ground, which is the old sea-level behaviour.
    std::vector<uint8_t> firstLevelAboveGround;

    // Earth-relative 850-700 mb mean wind (m/s) on a coarse grid covering the
    // same domain. Optional: the type product works without it.
    struct SteeringWind {
        long nlat = 0;
        long nlon = 0;
        double latMax = 0.0;
        double lonWest = 0.0;  // same 0..360 space as the MRMS grid
        double stepDeg = 0.0;
        std::vector<float> u;
        std::vector<float> v;
        bool valid = false;
    } wind;

    bool valid() const {
        if (!has2m || !has2mDew || t2mC.empty() ||
            t2mDewC.size() != t2mC.size()) {
            return false;
        }
        size_t available = 0;
        for (bool ok : levelValid) {
            if (ok) ++available;
        }
        // Require a genuinely full low-level profile, not just one layer.
        return available == kProfileLevelCount;
    }
};

struct ProductSpec {
    const char* id;
    const char* url;        // NCEP fallback
    const char* s3Product;  // product directory on the MRMS bucket
    const char* metadataProduct;
    int16_t productCode;
    float qmin;
    float qmax;
};

const ProductSpec kReflectivitySpec = {
    "reflectivity", kReflectivityUrl, kReflectivityS3Product, "reflectivity",
    kReflectivityProductCode, -33.0f, 94.5f
};

const ProductSpec kPrecipSpec = {
    "precipitation_type", kPrecipFlagUrl, kPrecipFlagS3Product, "hydrometeor_classification",
    kPrecipProductCode, 0.0f, 255.0f
};

// Internal full-domain consensus grid. It is not a display product: the
// single-site sampler reads it and writes each station's polar overlay. Unlike
// the MRMS pseudo-station product it is not gated by the MRMS precip footprint
// or by national reflectivity.
const ProductSpec kPrecipFullSpec = {
    "precipitation_type_full", kPrecipFlagUrl, kPrecipFlagS3Product, "hydrometeor_classification",
    kPrecipProductCode, 0.0f, 255.0f
};

bool isPrecipSpec(const ProductSpec& spec) {
    return std::strcmp(spec.id, "precipitation_type") == 0 ||
           std::strcmp(spec.id, "precipitation_type_full") == 0;
}

bool isFullPrecipSpec(const ProductSpec& spec) {
    return std::strcmp(spec.id, "precipitation_type_full") == 0;
}

std::string logPrefix() {
    using clock = std::chrono::system_clock;
    const std::time_t now = clock::to_time_t(clock::now());
    std::tm tm{};
    localtime_r(&now, &tm);
    std::ostringstream ss;
    ss << std::put_time(&tm, "[%Y-%m-%d %H:%M:%S] ");
    return ss.str();
}

void logInfo(const std::string& message) {
    std::cout << logPrefix() << message << std::endl;
}

void logError(const std::string& message) {
    std::cerr << logPrefix() << "ERROR: " << message << std::endl;
}

bool parseIntArg(const std::string& arg, int& out) {
    try {
        size_t used = 0;
        long value = std::stol(arg, &used);
        if (used != arg.size()) return false;
        out = static_cast<int>(value);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseDoubleArg(const std::string& arg, double& out) {
    try {
        size_t used = 0;
        double value = std::stod(arg, &used);
        if (used != arg.size()) return false;
        out = value;
        return true;
    } catch (...) {
        return false;
    }
}

void printUsage(const char* program) {
    std::cout
        << "Usage: " << program << " [options]\n"
        << "\n"
        << "Fetch real MRMS GRIB2 products and write lightweight RDA frames for\n"
        << "the pseudo-station MRMS.\n"
        << "\n"
        << "Options:\n"
        << "  --data-dir PATH       MRMS data directory (default: $SC_DATA_ROOT/mrms,\n"
        << "                        without SC_DATA_ROOT: /srv/stratocast/data if writable,\n"
        << "                        else ~/.local/share/stratocast-ingest)\n"
        << "  --once                Run one fetch/process cycle and exit\n"
        << "  --interval N          Seconds between cycles when not --once (default: 120)\n"
        << "  --validate            Read back each RDA file and report metadata/coverage\n"
        << "  --max-frames N        MRMS frames to retain per product (default: 180)\n"
        << "  --grid-step-deg DEG   Cartesian grid spacing (default: 0.02)\n"
        << "  --polar               Use polar RDA output instead of Cartesian\n"
        << "  --no-hrrr             Disable the real HRRR categorical overlay extension\n"
        << "  --hrrr-only           Keep only real HRRR classes (same as SC_MRMS_HRRR_ONLY=1)\n"
        << "  --center-lat DEG      Polar center latitude (default: 39.5)\n"
        << "  --center-lon DEG      Polar center longitude (default: -98.5)\n"
        << "  --rays N              Reflectivity ray count, polar only (default: 1440)\n"
        << "  --gates N             Reflectivity gate count, polar only (default: 6000)\n"
        << "  --gate-size-km KM     Polar gate spacing in km (default: 0.5)\n"
        << "  --radius-km KM        Polar radius in km (default: 3000)\n"
        << "  --precip-rays N       Precipitation ray count, polar only (default: 1440)\n"
        << "  --precip-gates N      Precipitation gate count, polar only (default: 6000)\n"
        << "  --precip-gate-size-km KM  Polar precip spacing in km (default: 0.5)\n"
        << "  --precip-radius-km KM Polar precip radius in km (default: 3000)\n"
        << "  --help                Show this help message\n";
}

bool parseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help") {
            printUsage(argv[0]);
            return false;
        }
        if (arg == "--once") {
            options.once = true;
            continue;
        }
        if (arg == "--validate") {
            options.validate = true;
            continue;
        }
        auto next = [&](const char* name, std::string& value) -> bool {
            if (i + 1 >= argc) {
                logError(std::string("Missing value for ") + name);
                return false;
            }
            value = argv[++i];
            return true;
        };
        if (arg == "--polar") {
            options.useGrid = false;
            continue;
        }
        if (arg == "--no-hrrr") {
            options.useHrrr = false;
            continue;
        }
        if (arg == "--hrrr-only") {
            options.hrrrOnly = true;
            continue;
        }
        if (arg == "--data-dir") {
            std::string value;
            if (!next("--data-dir", value)) return false;
            options.dataDir = value;
            options.dataDirFromCli = true;
        } else if (arg == "--interval") {
            std::string value;
            if (!next("--interval", value)) return false;
            if (!parseIntArg(value, options.intervalSeconds) || options.intervalSeconds < 10) {
                logError("--interval must be an integer >= 10");
                return false;
            }
        } else if (arg == "--max-frames") {
            std::string value;
            if (!next("--max-frames", value)) return false;
            if (!parseIntArg(value, options.maxFrames) || options.maxFrames < 1) {
                logError("--max-frames must be a positive integer");
                return false;
            }
        } else if (arg == "--grid-step-deg") {
            std::string value;
            if (!next("--grid-step-deg", value)) return false;
            double parsed = 0.0;
            if (!parseDoubleArg(value, parsed) || parsed <= 0.0 || parsed > 1.0) {
                logError("--grid-step-deg must be between 0 and 1");
                return false;
            }
            options.gridStepDeg = parsed;
        } else if (arg == "--center-lat") {
            std::string value;
            if (!next("--center-lat", value)) return false;
            if (!parseDoubleArg(value, options.centerLat)) {
                logError("--center-lat must be a number");
                return false;
            }
        } else if (arg == "--center-lon") {
            std::string value;
            if (!next("--center-lon", value)) return false;
            if (!parseDoubleArg(value, options.centerLon)) {
                logError("--center-lon must be a number");
                return false;
            }
        } else if (arg == "--rays" || arg == "--precip-rays") {
            const bool precip = arg == "--precip-rays";
            std::string value;
            if (!next(arg.c_str(), value)) return false;
            int parsed = 0;
            if (!parseIntArg(value, parsed) || parsed < 16 || parsed > 65535) {
                logError(arg + " must be between 16 and 65535");
                return false;
            }
            if (precip) options.precipGeometry.rayCount = static_cast<uint16_t>(parsed);
            else options.reflectivityGeometry.rayCount = static_cast<uint16_t>(parsed);
        } else if (arg == "--gates" || arg == "--precip-gates") {
            const bool precip = arg == "--precip-gates";
            std::string value;
            if (!next(arg.c_str(), value)) return false;
            int parsed = 0;
            if (!parseIntArg(value, parsed) || parsed < 16 || parsed > 65535) {
                logError(arg + " must be between 16 and 65535");
                return false;
            }
            if (precip) options.precipGeometry.gateCount = static_cast<uint16_t>(parsed);
            else options.reflectivityGeometry.gateCount = static_cast<uint16_t>(parsed);
        } else if (arg == "--gate-size-km" || arg == "--precip-gate-size-km") {
            const bool precip = arg == "--precip-gate-size-km";
            std::string value;
            if (!next(arg.c_str(), value)) return false;
            double parsed = 0.0;
            if (!parseDoubleArg(value, parsed) || parsed <= 0.0) {
                logError(arg + " must be positive");
                return false;
            }
            if (precip) options.precipGeometry.gateSpacingKm = parsed;
            else options.reflectivityGeometry.gateSpacingKm = parsed;
        } else if (arg == "--radius-km" || arg == "--precip-radius-km") {
            const bool precip = arg == "--precip-radius-km";
            std::string value;
            if (!next(arg.c_str(), value)) return false;
            double parsed = 0.0;
            if (!parseDoubleArg(value, parsed) || parsed <= 0.0) {
                logError(arg + " must be positive");
                return false;
            }
            if (precip) options.precipGeometry.radiusKm = parsed;
            else options.reflectivityGeometry.radiusKm = parsed;
        } else {
            logError("Unknown option: " + arg);
            return false;
        }
    }
    if (options.hrrrOnly && !options.useHrrr) {
        logError("--hrrr-only cannot be combined with --no-hrrr");
        return false;
    }
    if (options.hrrrOnly) setenv("MRMS_HRRR_ONLY", "1", 1);
    return true;
}

size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t bytes = size * nmemb;
    auto* buffer = static_cast<std::string*>(userdata);
    buffer->append(ptr, bytes);
    return bytes;
}

bool downloadUrl(const std::string& url, std::string& out) {
    constexpr int kAttempts = 3;
    std::string lastError;

    for (int attempt = 1; attempt <= kAttempts; ++attempt) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            logError("curl_easy_init failed");
            return false;
        }

        out.clear();
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "StratoCast-MRMS/1.0");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);

        const CURLcode result = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);

        if (result == CURLE_OK && status == 200 && !out.empty()) {
            return true;
        }

        lastError = "curl=" + std::string(curl_easy_strerror(result)) +
                    ", http=" + std::to_string(status);
        if (attempt < kAttempts) {
            logInfo("Retry " + std::to_string(attempt) + "/2 for " + url + " (" +
                    lastError + ")");
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }

    logError("Download failed for " + url + " (" + lastError + ")");
    return false;
}

// Fetch one exact byte range from a GRIB2 file. The HRRR pressure-level files
// are hundreds of MB, but the .idx inventory identifies the nine TMP messages
// we need, usually only ~5 MB total.
bool downloadUrlRange(const std::string& url, size_t start, size_t end,
                      std::string& out) {
    constexpr int kAttempts = 3;
    const size_t expected = end - start + 1;
    char rangeBuf[64];
    std::snprintf(rangeBuf, sizeof(rangeBuf), "%zu-%zu", start, end);
    std::string lastError;

    for (int attempt = 1; attempt <= kAttempts; ++attempt) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            logError("curl_easy_init failed");
            return false;
        }

        out.clear();
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "StratoCast-MRMS/1.0");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_RANGE, rangeBuf);
        // If a server ever ignores Range, fail fast instead of buffering a
        // full multi-hundred-MB HRRR pressure file.
        curl_easy_setopt(curl, CURLOPT_MAXFILESIZE,
                         static_cast<curl_off_t>(expected + 4096));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);

        const CURLcode result = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);

        if (result == CURLE_OK && status == 206 && out.size() == expected) {
            return true;
        }

        lastError = "curl=" + std::string(curl_easy_strerror(result)) +
                    ", http=" + std::to_string(status) +
                    ", bytes=" + std::to_string(out.size()) +
                    "/" + std::to_string(expected);
        if (attempt < kAttempts) {
            logInfo("Retry " + std::to_string(attempt) + "/2 for byte range " +
                    rangeBuf + " (" + lastError + ")");
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }

    logError("Byte-range download failed for " + url + " [" + rangeBuf +
             "] (" + lastError + ")");
    return false;
}

// A just-started HRRR cycle often has no .idx yet. That 404 is an expected
// "not published" signal, so the profile fetch tries the previous cycle
// instead of logging three retries for a file that cannot exist yet.
bool downloadUrlOnceQuiet404(const std::string& url, std::string& out) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        logError("curl_easy_init failed");
        return false;
    }

    out.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "StratoCast-MRMS/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);

    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);

    if (status == 404) return false;
    if (result == CURLE_OK && status == 200 && !out.empty()) return true;
    logError("Download failed for " + url + " (curl=" +
             std::string(curl_easy_strerror(result)) +
             ", http=" + std::to_string(status) + ")");
    return false;
}

bool inflateGzip(const std::string& compressed, std::string& out,
                 bool logFailure) {
    out.clear();
    const auto* bytes = reinterpret_cast<const unsigned char*>(compressed.data());
    if (compressed.size() < 2 || bytes[0] != 0x1f || bytes[1] != 0x8b) {
        if (logFailure) logError("gzip header missing from downloaded payload");
        return false;
    }

    z_stream stream{};
    if (inflateInit2(&stream, 15 + 16) != Z_OK) {
        if (logFailure) logError("inflateInit2 failed");
        return false;
    }

    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    stream.avail_in = static_cast<uInt>(compressed.size());

    std::vector<char> chunk(65536);
    int status = Z_OK;
    do {
        stream.next_out = reinterpret_cast<Bytef*>(chunk.data());
        stream.avail_out = static_cast<uInt>(chunk.size());
        status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) {
            break;
        }
        const size_t written = chunk.size() - stream.avail_out;
        if (written) out.append(chunk.data(), written);
        // Z_BUF_ERROR with no input left means a truncated gzip stream. The
        // upstream MRMS cache is rewritten while running, so a fresh payload
        // can occasionally be cut short. Callers retry rather than fail a cycle.
        if (status == Z_BUF_ERROR && stream.avail_in == 0) break;
    } while (status != Z_STREAM_END);

    inflateEnd(&stream);
    if (status != Z_STREAM_END || out.empty()) {
        if (logFailure) {
            logError("gzip decompression failed (status=" +
                     std::to_string(status) + ", compressed-bytes=" +
                     std::to_string(compressed.size()) + ")");
        }
        return false;
    }
    return true;
}

bool gunzip(const std::string& compressed, std::string& out) {
    return inflateGzip(compressed, out, true);
}

// Download and fully validate one compressed feed. A curl success with a
// truncated/in-progress .gz is still a failed payload, so retry the payload
// itself instead of letting one partial response abort the whole MRMS cycle.
bool fetchCompressedUrl(const std::string& url, std::string& out) {
    constexpr int kPayloadAttempts = 3;
    for (int attempt = 1; attempt <= kPayloadAttempts; ++attempt) {
        std::string compressed;
        if (!downloadUrl(url, compressed)) continue;
        if (inflateGzip(compressed, out, false)) return true;

        if (attempt < kPayloadAttempts) {
            logInfo("Retry " + std::to_string(attempt) + "/2 for gzip payload " +
                    url + " (bytes=" + std::to_string(compressed.size()) + ")");
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    logError("Valid gzip payload unavailable after " +
             std::to_string(kPayloadAttempts) + " attempts for " + url);
    return false;
}

// ---------------------------------------------------------------------------
// Public NOAA buckets through the shared sci::aws code. run() creates the
// client after taking an SDK reference and clears it before releasing it.
// SC_MRMS_NCEP_ONLY=1 skips S3 and reads only the NCEP/NOMADS HTTPS servers.
std::shared_ptr<Aws::S3::S3Client> g_s3;

Aws::S3::S3Client* noaaS3() {
    if (mrmsEnv("MRMS_NCEP_ONLY") != nullptr) return nullptr;
    return g_s3.get();
}

std::string utcDate(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

// Newest key of one MRMS product on the bucket. The last key seen per product
// is the next listing's start-after, so steady-state polls list only new files.
bool latestMrmsKey(Aws::S3::S3Client& s3, const std::string& product,
                   std::string& key) {
    static std::mutex mutex;
    static std::map<std::string, std::string> lastKey;
    std::lock_guard<std::mutex> lock(mutex);

    std::string& known = lastKey[product];
    const std::time_t now = std::time(nullptr);
    // Yesterday too, for a fresh start just after 00 UTC.
    for (std::time_t day : {now, now - 86400}) {
        sci::aws::ListOptions options;
        options.start_after = known;
        const std::string prefix = "CONUS/" + product + "/" + utcDate(day) + "/";
        const auto listing = sci::aws::list_objects(s3, sci::aws::kMrmsBucket, prefix, options);
        if (!listing.ok) {
            logError("MRMS listing failed for " +
                     sci::aws::s3_uri(sci::aws::kMrmsBucket, prefix) + ": " + listing.error);
            return false;
        }
        for (const auto& obj : listing.objects) {
            if (obj.key.size() > 9 && obj.key.compare(obj.key.size() - 9, 9, ".grib2.gz") == 0 &&
                obj.key > known) {
                known = obj.key;
            }
        }
        if (!known.empty()) break;
    }
    if (known.empty()) return false;
    key = known;
    return true;
}

// Newest MRMS GRIB2 for `product` from the bucket, gunzipped into `out`.
bool fetchMrmsFromS3(const std::string& product, std::string& out) {
    Aws::S3::S3Client* s3 = noaaS3();
    if (!s3) return false;
    std::string key;
    if (!latestMrmsKey(*s3, product, key)) return false;

    constexpr int kAttempts = 3;
    for (int attempt = 1; attempt <= kAttempts; ++attempt) {
        std::string compressed;
        std::string error;
        if (sci::aws::get_object(*s3, sci::aws::kMrmsBucket, key, compressed, &error)) {
            if (inflateGzip(compressed, out, false)) return true;
            error = "invalid gzip payload (bytes=" + std::to_string(compressed.size()) + ")";
        }
        if (attempt < kAttempts) {
            logInfo("Retry " + std::to_string(attempt) + "/2 for " +
                    sci::aws::s3_uri(sci::aws::kMrmsBucket, key) + " (" + error + ")");
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    return false;
}

// HRRR wrfprs objects on the bucket mirror the NOMADS layout:
// hrrr.<YYYYMMDD>/conus/hrrr.t<HH>z.wrfprsf<FF>.grib2 (+ .idx).
bool getHrrrObject(const std::string& key, std::string& out,
                   const sci::aws::GetOptions& options = {}) {
    Aws::S3::S3Client* s3 = noaaS3();
    if (!s3) return false;
    return sci::aws::get_object(*s3, sci::aws::kHrrrBucket, key, out, nullptr, options);
}

bool getLongValue(codes_handle* handle, const char* key, long& value) {
    const int err = codes_get_long(handle, key, &value);
    if (err) {
        logError(std::string("GRIB key '") + key + "': " + codes_get_error_message(err));
        return false;
    }
    return true;
}

bool getDoubleValue(codes_handle* handle, const char* key, double& value) {
    const int err = codes_get_double(handle, key, &value);
    if (err) {
        logError(std::string("GRIB key '") + key + "': " + codes_get_error_message(err));
        return false;
    }
    return true;
}

bool decodeGrib(const std::string& grib, GribData& out) {
    FILE* file = fmemopen(const_cast<char*>(grib.data()), grib.size(), "rb");
    if (!file) {
        logError("fmemopen failed for GRIB payload");
        return false;
    }
    int err = 0;
    codes_handle* handle = codes_grib_handle_new_from_file(nullptr, file, &err);
    std::fclose(file);
    if (!handle) {
        logError(std::string("codes_grib_handle_new_from_file: ") +
                 (err ? codes_get_error_message(err) : "no handle"));
        return false;
    }

    bool ok = true;
    long year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    ok = ok && getLongValue(handle, "year", year);
    ok = ok && getLongValue(handle, "month", month);
    ok = ok && getLongValue(handle, "day", day);
    ok = ok && getLongValue(handle, "hour", hour);
    ok = ok && getLongValue(handle, "minute", minute);
    ok = ok && getLongValue(handle, "second", second);
    ok = ok && getLongValue(handle, "Ni", out.grid.ni);
    ok = ok && getLongValue(handle, "Nj", out.grid.nj);
    ok = ok && getDoubleValue(handle, "latitudeOfFirstGridPointInDegrees", out.grid.latFirst);
    ok = ok && getDoubleValue(handle, "longitudeOfFirstGridPointInDegrees", out.grid.lonFirst);
    ok = ok && getDoubleValue(handle, "latitudeOfLastGridPointInDegrees", out.grid.latLast);
    ok = ok && getDoubleValue(handle, "longitudeOfLastGridPointInDegrees", out.grid.lonLast);
    ok = ok && getDoubleValue(handle, "iDirectionIncrementInDegrees", out.grid.di);
    ok = ok && getDoubleValue(handle, "jDirectionIncrementInDegrees", out.grid.dj);
    if (!getLongValue(handle, "scanningMode", out.grid.scanningMode)) ok = false;

    size_t count = 0;
    if (ok) {
        err = codes_get_size(handle, "values", &count);
        if (err) {
            logError(std::string("codes_get_size(values): ") + codes_get_error_message(err));
            ok = false;
        }
    }
    if (ok) {
        const size_t expected = static_cast<size_t>(out.grid.ni) *
                                static_cast<size_t>(out.grid.nj);
        if (count != expected) {
            logError("GRIB value count " + std::to_string(count) +
                     " does not match grid " + std::to_string(expected));
            ok = false;
        }
    }
    if (ok) {
        out.values.resize(count);
        err = codes_get_double_array(handle, "values", out.values.data(), &count);
        if (err) {
            logError(std::string("codes_get_double_array(values): ") +
                     codes_get_error_message(err));
            ok = false;
        }
    }

    codes_handle_delete(handle);
    if (!ok) return false;

    std::ostringstream ts;
    ts << std::setfill('0') << std::setw(4) << year
       << std::setw(2) << month << std::setw(2) << day << "_"
       << std::setw(2) << hour << std::setw(2) << minute << std::setw(2) << second;
    out.timestamp = ts.str();

    if (out.grid.ni <= 0 || out.grid.nj <= 0 || out.grid.di <= 0.0 || out.grid.dj <= 0.0) {
        logError("Invalid MRMS grid geometry");
        return false;
    }
    if (out.grid.scanningMode != 0) {
        logError("Unexpected MRMS scanningMode=" + std::to_string(out.grid.scanningMode) +
                 "; expected north-to-south rows and west-to-east columns");
        return false;
    }
    return true;
}

double normalizeLon(double lon) {
    while (lon > 180.0) lon -= 360.0;
    while (lon < -180.0) lon += 360.0;
    return lon;
}

bool parseTimestamp(const std::string& ts, std::time_t& out) {
    if (ts.size() != 15 || ts[8] != '_') return false;
    auto digits = [&ts](size_t pos, size_t count) -> int {
        int value = 0;
        for (size_t i = 0; i < count; ++i) {
            if (ts[pos + i] < '0' || ts[pos + i] > '9') return -1;
            value = value * 10 + (ts[pos + i] - '0');
        }
        return value;
    };
    const int year = digits(0, 4);
    const int month = digits(4, 2);
    const int day = digits(6, 2);
    const int hour = digits(9, 2);
    const int minute = digits(11, 2);
    const int second = digits(13, 2);
    if (year < 1900 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    out = timegm(&tm);
    return out != static_cast<std::time_t>(-1);
}

std::string formatTimestamp(std::time_t value) {
    std::tm tm{};
    gmtime_r(&value, &tm);
    std::ostringstream ss;
    ss << std::setfill('0') << std::setw(4) << (tm.tm_year + 1900)
       << std::setw(2) << (tm.tm_mon + 1) << std::setw(2) << tm.tm_mday << "_"
       << std::setw(2) << tm.tm_hour << std::setw(2) << tm.tm_min
       << std::setw(2) << tm.tm_sec;
    return ss.str();
}

// HRRR GRIB messages carry a forecast reference time in year/month/day/hour
// and the actual validity in validityDate/validityTime (HHMM).
bool gribValidity(codes_handle* handle, std::time_t& out) {
    long date = 0;
    long hhmm = 0;
    if (!getLongValue(handle, "validityDate", date) ||
        !getLongValue(handle, "validityTime", hhmm)) {
        return false;
    }
    const int year = static_cast<int>(date / 10000);
    const int month = static_cast<int>((date / 100) % 100);
    const int day = static_cast<int>(date % 100);
    const int hour = static_cast<int>(hhmm / 100);
    const int minute = static_cast<int>(hhmm % 100);
    if (year < 1900 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59) {
        return false;
    }
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    out = timegm(&tm);
    return out != static_cast<std::time_t>(-1);
}

template <typename Fn>
bool forEachGribMessage(const std::string& grib, Fn fn) {
    FILE* file = fmemopen(const_cast<char*>(grib.data()), grib.size(), "rb");
    if (!file) {
        logError("fmemopen failed for HRRR GRIB payload");
        return false;
    }
    codes_context* context = codes_context_get_default();
    int err = 0;
    bool ok = true;
    while (true) {
        codes_handle* handle = codes_grib_handle_new_from_file(context, file, &err);
        if (!handle) break;
        if (!fn(handle)) ok = false;
        codes_handle_delete(handle);
        if (!ok) break;
    }
    std::fclose(file);
    return ok;
}

bool isHrrrCategory(long paramId) {
    return paramId == kParamHrrrSnow || paramId == 260029 ||
           paramId == 260030 || paramId == 260031;
}

int hrrrTypeRank(uint8_t type) {
    // Where fields overlap, CFRZR > CICEP > CRAIN > CSNOW. This is only a
    // tie-break for the same HRRR grid cell; MRMS still supplies observed type.
    if (type == kPrecipTypeFreezingRain) return 4;
    if (type == kPrecipTypeSleet) return 3;
    if (type == kPrecipTypeRain) return 2;
    if (type == kPrecipTypeSnow) return 1;
    return 0;
}

// Range-fill ties must not let a rain seed outrank a real snow seed.
int hrrrCoverageRank(uint8_t type) {
    if (type == kPrecipTypeFreezingRain) return 4;
    if (type == kPrecipTypeSleet) return 3;
    if (type == kPrecipTypeSnow) return 2;
    if (type == kPrecipTypeRain) return 1;
    return 0;
}

// Decode real HRRR categorical fields into the observed MRMS grid geometry.
// codes_grib_get_data handles the Lambert conformal projection directly, so no
// synthetic reprojection or invented values are introduced.
bool decodeHrrrCategorical(const std::string& grib, const GribGrid& mrmsGrid,
                           std::time_t target, HrrrTypes& out) {
    std::time_t best = 0;
    long bestDiff = std::numeric_limits<long>::max();
    bool haveBest = false;
    forEachGribMessage(grib, [&](codes_handle* handle) {
        long paramId = 0;
        if (!getLongValue(handle, "paramId", paramId) || !isHrrrCategory(paramId)) {
            return true;
        }
        std::time_t valid = 0;
        if (!gribValidity(handle, valid)) return true;
        const long diff = static_cast<long>(
            std::llabs(static_cast<long long>(valid) - static_cast<long long>(target)));
        if (diff <= static_cast<long>(kHrrrMaxValidityOffsetMinutes) * 60L &&
            diff < bestDiff) {
            bestDiff = diff;
            best = valid;
            haveBest = true;
        }
        return true;
    });
    if (!haveBest) {
        logError("HRRR payload has no categorical message near the MRMS time");
        return false;
    }

    const size_t nlat = static_cast<size_t>(mrmsGrid.nj);
    const size_t nlon = static_cast<size_t>(mrmsGrid.ni);
    out.timestamp = formatTimestamp(best);
    out.nlat = mrmsGrid.nj;
    out.nlon = mrmsGrid.ni;
    out.latMax = mrmsGrid.latFirst;
    out.lonWest = mrmsGrid.lonFirst;
    out.stepDeg = mrmsGrid.di;
    out.data.assign(nlat * nlon, 0);

    const bool mrmsLon360 = mrmsGrid.lonFirst > 180.0 || mrmsGrid.lonLast > 180.0;
    long crainCount = 0;
    long csnowCount = 0;
    long cicepCount = 0;
    long cfrzrCount = 0;
    bool decoded = false;

    forEachGribMessage(grib, [&](codes_handle* handle) {
        long paramId = 0;
        if (!getLongValue(handle, "paramId", paramId) || !isHrrrCategory(paramId)) {
            return true;
        }
        std::time_t valid = 0;
        if (!gribValidity(handle, valid) || valid != best) return true;

        uint8_t type = 0;
        long* count = nullptr;
        switch (paramId) {
            case 260029: type = kPrecipTypeRain; count = &crainCount; break;
            case kParamHrrrSnow: type = kPrecipTypeSnow; count = &csnowCount; break;
            case 260030: type = kPrecipTypeFreezingRain; count = &cfrzrCount; break;
            case 260031: type = kPrecipTypeSleet; count = &cicepCount; break;
            default: return true;
        }

        long ni = 0;
        long nj = 0;
        if (!getLongValue(handle, "Ni", ni) || !getLongValue(handle, "Nj", nj) ||
            ni <= 0 || nj <= 0) {
            return true;
        }
        const size_t pointCount = static_cast<size_t>(ni) * static_cast<size_t>(nj);
        std::vector<double> lats(pointCount);
        std::vector<double> lons(pointCount);
        std::vector<double> values(pointCount);
        const int err = codes_grib_get_data(handle, lats.data(), lons.data(),
                                            values.data());
        if (err) {
            logError(std::string("codes_grib_get_data(HRRR): ") +
                     codes_get_error_message(err));
            return true;
        }

        for (size_t i = 0; i < pointCount; ++i) {
            if (values[i] < 0.5) continue;
            double lon = lons[i];
            if (mrmsLon360) {
                if (lon < 0.0) lon += 360.0;
            } else if (lon > 180.0) {
                lon -= 360.0;
            }
            const long col = static_cast<long>(
                std::lround((lon - mrmsGrid.lonFirst) / mrmsGrid.di));
            const long row = static_cast<long>(
                std::lround((mrmsGrid.latFirst - lats[i]) / mrmsGrid.dj));
            if (col < 0 || row < 0 || col >= mrmsGrid.ni || row >= mrmsGrid.nj) {
                continue;
            }
            const size_t index = static_cast<size_t>(row) * nlon +
                                 static_cast<size_t>(col);
            if (hrrrTypeRank(type) > hrrrTypeRank(out.data[index])) {
                out.data[index] = type;
            }
            ++*count;
        }
        decoded = true;
        return true;
    });

    if (!decoded) return false;
    logInfo("HRRR categorical valid=" + out.timestamp +
            " crain=" + std::to_string(crainCount) +
            " csnow=" + std::to_string(csnowCount) +
            " cicep=" + std::to_string(cicepCount) +
            " cfrzr=" + std::to_string(cfrzrCount));
    return true;
}

bool hrrrGridIndex(double lat, double lon, const GribGrid& grid, bool lon360,
                   size_t& out) {
    if (lon360 && lon < 0.0) lon += 360.0;
    if (!lon360 && lon > 180.0) lon -= 360.0;
    const long col = static_cast<long>(
        std::lround((lon - grid.lonFirst) / grid.di));
    const long row = static_cast<long>(
        std::lround((grid.latFirst - lat) / grid.dj));
    if (col < 0 || row < 0 || col >= grid.ni || row >= grid.nj) return false;
    out = static_cast<size_t>(row) * static_cast<size_t>(grid.ni) +
          static_cast<size_t>(col);
    return true;
}

// Decode one real HRRR 2 m field (temperature or dewpoint) carried in the same
// subset response as the categorical surface fields. Both are resampled
// directly onto the MRMS grid; no value is synthesized.
bool decodeHrrr2mField(const std::string& grib, const GribGrid& grid,
                       std::time_t target, long paramId, const char* label,
                       std::vector<int16_t>& valuesOut, std::string& timestamp) {
    std::time_t best = 0;
    long bestDiff = std::numeric_limits<long>::max();
    bool haveBest = false;
    forEachGribMessage(grib, [&](codes_handle* handle) {
        long messageParam = 0;
        if (!getLongValue(handle, "paramId", messageParam) ||
            messageParam != paramId) {
            return true;
        }
        std::time_t valid = 0;
        if (!gribValidity(handle, valid)) return true;
        const long diff = static_cast<long>(
            std::llabs(static_cast<long long>(valid) - static_cast<long long>(target)));
        if (diff <= static_cast<long>(kHrrrMaxValidityOffsetMinutes) * 60L &&
            diff < bestDiff) {
            bestDiff = diff;
            best = valid;
            haveBest = true;
        }
        return true;
    });
    if (!haveBest) return false;

    const size_t pointCount = static_cast<size_t>(grid.ni) *
                              static_cast<size_t>(grid.nj);
    valuesOut.assign(pointCount, kMissingTemp);
    const bool lon360 = grid.lonFirst > 180.0 || grid.lonLast > 180.0;
    long sampleCount = 0;

    bool decoded = false;
    forEachGribMessage(grib, [&](codes_handle* handle) {
        long messageParam = 0;
        if (!getLongValue(handle, "paramId", messageParam) ||
            messageParam != paramId) {
            return true;
        }
        std::time_t valid = 0;
        if (!gribValidity(handle, valid) || valid != best) return true;

        long ni = 0;
        long nj = 0;
        if (!getLongValue(handle, "Ni", ni) || !getLongValue(handle, "Nj", nj) ||
            ni <= 0 || nj <= 0) {
            return true;
        }
        const size_t messagePoints = static_cast<size_t>(ni) * static_cast<size_t>(nj);
        std::vector<double> lats(messagePoints);
        std::vector<double> lons(messagePoints);
        std::vector<double> values(messagePoints);
        const int err = codes_grib_get_data(handle, lats.data(), lons.data(),
                                            values.data());
        if (err) {
            logError(std::string("codes_grib_get_data(HRRR 2m ") + label +
                     "): " + codes_get_error_message(err));
            return true;
        }
        for (size_t i = 0; i < messagePoints; ++i) {
            const double value = values[i];
            if (value < 150.0 || value > 400.0) continue;
            size_t index = 0;
            if (!hrrrGridIndex(lats[i], lons[i], grid, lon360, index)) continue;
            const long scaled = std::lround((value - 273.15) * 10.0);
            valuesOut[index] = static_cast<int16_t>(
                std::clamp(scaled,
                           static_cast<long>(kMissingTemp) + 1,
                           static_cast<long>(std::numeric_limits<int16_t>::max())));
            ++sampleCount;
        }
        decoded = true;
        return true;
    });

    if (!decoded || sampleCount == 0) return false;
    if (timestamp.empty()) timestamp = formatTimestamp(best);
    return true;
}

// Both real 2 m fields are required: wet-bulb temperature is derived from the
// real HRRR temperature and dewpoint, never from an invented class.
// A METAR elevation is reinterpreted as feet only when, read as metres, it
// misses the HRRR terrain at the station by more than this.
constexpr double kMetarFeetMismatchM = 300.0;

bool decodeHrrr2mTemperature(const std::string& grib, const GribGrid& grid,
                             std::time_t target, HrrrProfile& out) {
    const bool haveTemp = decodeHrrr2mField(grib, grid, target, kParamTmp2m,
                                            "TMP", out.t2mC, out.timestamp);
    if (haveTemp) out.has2m = true;
    const bool haveDew = decodeHrrr2mField(grib, grid, target, kParamDpt2m,
                                           "DPT", out.t2mDewC, out.timestamp);
    if (haveDew) out.has2mDew = true;
    return haveTemp;
}

// Orography is static, so no validity-time match is needed. HRRR's real
// surface height lets us tell whether a METAR station is in a valley relative
// to the target grid cell before its temperature is allowed to veto HRRR snow.
bool decodeHrrrTerrain(const std::string& grib, const GribGrid& grid,
                       std::vector<int16_t>& out) {
    const size_t pointCount = static_cast<size_t>(grid.ni) *
                              static_cast<size_t>(grid.nj);
    out.assign(pointCount, kMissingTerrain);
    const bool lon360 = grid.lonFirst > 180.0 || grid.lonLast > 180.0;
    long messages = 0;
    long samples = 0;
    long filledCells = 0;

    forEachGribMessage(grib, [&](codes_handle* handle) {
        long messageParam = 0;
        if (!getLongValue(handle, "paramId", messageParam) ||
            messageParam != kParamHrrrOrography) {
            return true;
        }
        long ni = 0;
        long nj = 0;
        if (!getLongValue(handle, "Ni", ni) || !getLongValue(handle, "Nj", nj) ||
            ni <= 0 || nj <= 0) {
            return true;
        }
        const size_t messagePoints = static_cast<size_t>(ni) * static_cast<size_t>(nj);
        std::vector<double> lats(messagePoints);
        std::vector<double> lons(messagePoints);
        std::vector<double> values(messagePoints);
        const int err = codes_grib_get_data(handle, lats.data(), lons.data(),
                                            values.data());
        if (err) {
            logError(std::string("codes_grib_get_data(HRRR orography): ") +
                     codes_get_error_message(err));
            return true;
        }
        ++messages;
        for (size_t i = 0; i < messagePoints; ++i) {
            const double heightM = values[i];
            if (!std::isfinite(heightM) || heightM < -500.0 || heightM > 6000.0) {
                continue;
            }
            size_t index = 0;
            if (!hrrrGridIndex(lats[i], lons[i], grid, lon360, index)) continue;
            if (out[index] == kMissingTerrain) ++filledCells;
            out[index] = static_cast<int16_t>(std::lround(heightM));
            ++samples;
        }
        return true;
    });

    if (messages == 0 || samples == 0) return false;
    logInfo("HRRR terrain height: messages=" + std::to_string(messages) +
            " samples=" + std::to_string(samples) +
            " cells=" + std::to_string(filledCells));
    return true;
}

struct HrrrByteRange {
    size_t start = 0;
    size_t end = 0;
    size_t levelIndex = 0;
};

bool parseHrrrProfileRanges(const std::string& inventory,
                            std::vector<HrrrByteRange>& ranges) {
    std::vector<std::string> lines;
    std::istringstream stream(inventory);
    std::string line;
    while (std::getline(stream, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (!line.empty()) lines.push_back(line);
    }

    ranges.clear();
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        std::vector<std::string> fields;
        std::istringstream fieldsStream(lines[i]);
        std::string field;
        while (std::getline(fieldsStream, field, ':')) fields.push_back(field);
        if (fields.size() < 5) continue;
        size_t levelIndex = 0;
        bool matched = false;
        if (fields[3] == "TMP") {
            for (; levelIndex < kProfileLevelCount; ++levelIndex) {
                const std::string levelField =
                    std::to_string(kProfileLevels[levelIndex]) + " mb";
                if (fields[4] == levelField) {
                    matched = true;
                    break;
                }
            }
        } else if (fields[3] == "UGRD" || fields[3] == "VGRD") {
            const size_t base =
                fields[3] == "UGRD" ? kRangeUWindBase : kRangeVWindBase;
            for (size_t w = 0; w < std::size(kSteeringLevels); ++w) {
                if (fields[4] == std::to_string(kSteeringLevels[w]) + " mb") {
                    levelIndex = base + w;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) continue;

        std::vector<std::string> nextFields;
        std::istringstream nextStream(lines[i + 1]);
        while (std::getline(nextStream, field, ':')) nextFields.push_back(field);
        if (nextFields.size() < 2) continue;

        try {
            size_t used = 0;
            const size_t start = std::stoull(fields[1], &used);
            if (used != fields[1].size()) continue;
            const size_t nextStart = std::stoull(nextFields[1], &used);
            if (used != nextFields[1].size() || nextStart <= start) continue;
            ranges.push_back({start, nextStart - 1, levelIndex});
        } catch (...) {
            continue;
        }
    }

    std::sort(ranges.begin(), ranges.end(), [](const HrrrByteRange& a,
                                               const HrrrByteRange& b) {
        return a.start < b.start;
    });
    // All nine temperature levels are required; the steering winds are
    // optional and are dropped unless every component/level is present.
    size_t tempRanges = 0;
    size_t windRanges = 0;
    std::set<size_t> seen;
    for (const HrrrByteRange& range : ranges) {
        if (!seen.insert(range.levelIndex).second) return false;
        if (range.levelIndex < kProfileLevelCount) {
            ++tempRanges;
        } else {
            ++windRanges;
        }
    }
    if (tempRanges != kProfileLevelCount) return false;
    if (windRanges != 2 * std::size(kSteeringLevels)) {
        ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                    [](const HrrrByteRange& range) {
                                        return range.levelIndex >=
                                               kProfileLevelCount;
                                    }),
                     ranges.end());
    }
    return true;
}

// Decode the real HRRR 850/700 mb U and V winds into a coarse earth-relative
// layer-mean grid. HRRR pressure winds are grid-relative on its Lambert
// conformal grid, so each point is rotated by cone * (lon - LoV).
void decodeHrrrSteeringWind(const std::string& grib, const GribGrid& grid,
                            const std::string& validTimestamp,
                            HrrrProfile::SteeringWind& out) {
    out = HrrrProfile::SteeringWind{};
    std::time_t wantValid = 0;
    if (!parseTimestamp(validTimestamp, wantValid)) return;
    const double latSpan = grid.latFirst - grid.latLast;
    const double lonSpan = grid.lonLast - grid.lonFirst;
    out.stepDeg = kSteeringGridStepDeg;
    out.latMax = grid.latFirst;
    out.lonWest = grid.lonFirst;
    out.nlat = static_cast<long>(std::ceil(latSpan / out.stepDeg)) + 1;
    out.nlon = static_cast<long>(std::ceil(lonSpan / out.stepDeg)) + 1;
    if (out.nlat < 2 || out.nlon < 2 || out.nlat > 4000 || out.nlon > 8000) {
        out = HrrrProfile::SteeringWind{};
        return;
    }
    const size_t cells = static_cast<size_t>(out.nlat) * static_cast<size_t>(out.nlon);
    // Accumulate per level so the layer mean weights 850 and 700 equally.
    std::array<std::vector<double>, 2> sumU;
    std::array<std::vector<double>, 2> sumV;
    std::array<std::vector<uint32_t>, 2> countU;
    std::array<std::vector<uint32_t>, 2> countV;
    for (size_t w = 0; w < 2; ++w) {
        sumU[w].assign(cells, 0.0);
        sumV[w].assign(cells, 0.0);
        countU[w].assign(cells, 0);
        countV[w].assign(cells, 0);
    }
    const bool lon360 = grid.lonFirst > 180.0 || grid.lonLast > 180.0;

    // U and V must be combined point by point before rotation. Each component
    // is held only until its partner at the same level arrives, then the pair
    // is accumulated and released, so at most two decoded fields are in memory.
    struct Component {
        std::vector<double> lats, lons, values;
        double cone = 0.0;
        double lovDeg = 0.0;
        bool gridRelative = false;
        bool present = false;
    };
    std::array<Component, 2> uComp;
    std::array<Component, 2> vComp;
    size_t levelsDecoded = 0;
    bool anyRotated = false;

    auto accumulateLevel = [&](size_t w) {
        Component& u = uComp[w];
        Component& v = vComp[w];
        if (u.values.size() == v.values.size()) {
            ++levelsDecoded;
            if (u.gridRelative) anyRotated = true;
            for (size_t i = 0; i < u.values.size(); ++i) {
                const double ug = u.values[i];
                const double vg = v.values[i];
                if (!std::isfinite(ug) || !std::isfinite(vg) ||
                    std::abs(ug) > 150.0 || std::abs(vg) > 150.0) {
                    continue;
                }
                double ue = ug;
                double ve = vg;
                if (u.gridRelative) {
                    double dLon = u.lons[i] - u.lovDeg;
                    while (dLon > 180.0) dLon -= 360.0;
                    while (dLon < -180.0) dLon += 360.0;
                    const double angle = u.cone * dLon * M_PI / 180.0;
                    const double c = std::cos(angle);
                    const double s = std::sin(angle);
                    ue = c * ug + s * vg;
                    ve = -s * ug + c * vg;
                }
                double lon = u.lons[i];
                if (lon360 && lon < 0.0) lon += 360.0;
                if (!lon360 && lon > 180.0) lon -= 360.0;
                const long col = std::lround((lon - out.lonWest) / out.stepDeg);
                const long row = std::lround((out.latMax - u.lats[i]) / out.stepDeg);
                if (col < 0 || row < 0 || col >= out.nlon || row >= out.nlat) {
                    continue;
                }
                const size_t index =
                    static_cast<size_t>(row) * static_cast<size_t>(out.nlon) +
                    static_cast<size_t>(col);
                sumU[w][index] += ue;
                sumV[w][index] += ve;
                ++countU[w][index];
                ++countV[w][index];
            }
        }
        u = Component{};
        v = Component{};
    };

    forEachGribMessage(grib, [&](codes_handle* handle) {
        long paramId = 0;
        long level = 0;
        if (!getLongValue(handle, "paramId", paramId) ||
            (paramId != kParamUWind && paramId != kParamVWind) ||
            !getLongValue(handle, "level", level)) {
            return true;
        }
        size_t w = 0;
        for (; w < std::size(kSteeringLevels); ++w) {
            if (level == kSteeringLevels[w]) break;
        }
        if (w >= std::size(kSteeringLevels)) return true;
        std::time_t valid = 0;
        if (!gribValidity(handle, valid) || valid != wantValid) return true;
        long ni = 0;
        long nj = 0;
        if (!getLongValue(handle, "Ni", ni) || !getLongValue(handle, "Nj", nj) ||
            ni <= 0 || nj <= 0) {
            return true;
        }
        Component& comp = paramId == kParamUWind ? uComp[w] : vComp[w];
        const size_t points = static_cast<size_t>(ni) * static_cast<size_t>(nj);
        comp.lats.resize(points);
        comp.lons.resize(points);
        comp.values.resize(points);
        if (codes_grib_get_data(handle, comp.lats.data(), comp.lons.data(),
                                comp.values.data()) != 0) {
            comp = Component{};
            return true;
        }
        long relative = 0;
        comp.gridRelative =
            getLongValue(handle, "uvRelativeToGrid", relative) && relative != 0;
        double latin1 = 0.0;
        double lov = 0.0;
        if (getDoubleValue(handle, "Latin1InDegrees", latin1) &&
            getDoubleValue(handle, "LoVInDegrees", lov)) {
            comp.cone = std::sin(latin1 * M_PI / 180.0);
            comp.lovDeg = lov;
        } else if (comp.gridRelative) {
            // Cannot rotate without the projection; do not use this field.
            comp = Component{};
            return true;
        }
        comp.present = true;
        if (uComp[w].present && vComp[w].present) accumulateLevel(w);
        return true;
    });

    if (levelsDecoded != std::size(kSteeringLevels)) {
        logInfo("HRRR steering wind unavailable (levels decoded=" +
                std::to_string(levelsDecoded) + ")");
        out = HrrrProfile::SteeringWind{};
        return;
    }
    out.u.assign(cells, std::numeric_limits<float>::quiet_NaN());
    out.v.assign(cells, std::numeric_limits<float>::quiet_NaN());
    size_t filled = 0;
    for (size_t i = 0; i < cells; ++i) {
        double u = 0.0;
        double v = 0.0;
        size_t used = 0;
        for (size_t w = 0; w < std::size(kSteeringLevels); ++w) {
            if (countU[w][i] == 0) continue;
            u += sumU[w][i] / countU[w][i];
            v += sumV[w][i] / countV[w][i];
            ++used;
        }
        if (used == 0) continue;
        out.u[i] = static_cast<float>(u / used);
        out.v[i] = static_cast<float>(v / used);
        ++filled;
    }
    out.valid = filled > 0;
    logInfo("HRRR steering wind 850-700mb valid=" + validTimestamp + " cells=" +
            std::to_string(filled) + "/" + std::to_string(cells) +
            (anyRotated ? " rotated-from-grid" : " earth-relative"));
}

// Decode the nine real HRRR pressure-level temperatures (1000..700 mb) that
// gate HRRR sleet/freezing-rain overrides. Each message is resampled directly
// onto the observed MRMS grid by ecCodes; no temperature is synthesized.
bool decodeHrrrPressureProfile(const std::string& grib, const GribGrid& grid,
                               std::time_t target, HrrrProfile& out) {
    std::time_t best = 0;
    long bestDiff = std::numeric_limits<long>::max();
    bool haveBest = false;
    forEachGribMessage(grib, [&](codes_handle* handle) {
        long paramId = 0;
        long level = 0;
        if (!getLongValue(handle, "paramId", paramId) ||
            paramId != kParamTmpPressure ||
            !getLongValue(handle, "level", level)) {
            return true;
        }
        bool wanted = false;
        for (int pressure : kProfileLevels) {
            if (level == pressure) {
                wanted = true;
                break;
            }
        }
        if (!wanted) return true;

        std::time_t valid = 0;
        if (!gribValidity(handle, valid)) return true;
        const long diff = static_cast<long>(
            std::llabs(static_cast<long long>(valid) - static_cast<long long>(target)));
        if (diff <= 60L * 60L && diff < bestDiff) {
            bestDiff = diff;
            best = valid;
            haveBest = true;
        }
        return true;
    });
    if (!haveBest) return false;

    const size_t pointCount = static_cast<size_t>(grid.ni) *
                              static_cast<size_t>(grid.nj);
    out.nlat = grid.nj;
    out.nlon = grid.ni;
    out.latMax = grid.latFirst;
    out.lonWest = grid.lonFirst;
    out.stepDeg = grid.di;
    for (size_t level = 0; level < kProfileLevelCount; ++level) {
        out.levelC[level].assign(pointCount, kMissingTemp);
        out.levelValid[level] = false;
    }
    out.timestamp = formatTimestamp(best);
    const bool lon360 = grid.lonFirst > 180.0 || grid.lonLast > 180.0;
    std::array<long, kProfileLevelCount> samples{};
    samples.fill(0);

    forEachGribMessage(grib, [&](codes_handle* handle) {
        long paramId = 0;
        long level = 0;
        if (!getLongValue(handle, "paramId", paramId) ||
            paramId != kParamTmpPressure ||
            !getLongValue(handle, "level", level)) {
            return true;
        }
        std::time_t valid = 0;
        if (!gribValidity(handle, valid) || valid != best) return true;

        size_t levelIndex = 0;
        bool matched = false;
        for (; levelIndex < kProfileLevelCount; ++levelIndex) {
            if (level == kProfileLevels[levelIndex]) {
                matched = true;
                break;
            }
        }
        if (!matched) return true;

        long ni = 0;
        long nj = 0;
        if (!getLongValue(handle, "Ni", ni) || !getLongValue(handle, "Nj", nj) ||
            ni <= 0 || nj <= 0) {
            return true;
        }
        const size_t messagePoints = static_cast<size_t>(ni) * static_cast<size_t>(nj);
        std::vector<double> lats(messagePoints);
        std::vector<double> lons(messagePoints);
        std::vector<double> values(messagePoints);
        const int err = codes_grib_get_data(handle, lats.data(), lons.data(),
                                            values.data());
        if (err) {
            logError(std::string("codes_grib_get_data(HRRR pressure TMP): ") +
                     codes_get_error_message(err));
            return true;
        }
        for (size_t i = 0; i < messagePoints; ++i) {
            const double value = values[i];
            if (value < 150.0 || value > 350.0) continue;
            size_t index = 0;
            if (!hrrrGridIndex(lats[i], lons[i], grid, lon360, index)) continue;
            const long scaled = std::lround((value - 273.15) * 10.0);
            out.levelC[levelIndex][index] = static_cast<int16_t>(
                std::clamp(scaled,
                           static_cast<long>(kMissingTemp) + 1,
                           static_cast<long>(std::numeric_limits<int16_t>::max())));
            ++samples[levelIndex];
        }
        return true;
    });

    for (size_t level = 0; level < kProfileLevelCount; ++level) {
        out.levelValid[level] = samples[level] > 0;
    }
    const bool fullProfile = out.valid();
    std::string sampleInfo;
    for (size_t level = 0; level < kProfileLevelCount; ++level) {
        if (level) sampleInfo += ",";
        sampleInfo += std::to_string(kProfileLevels[level]) + "=" +
                      std::to_string(samples[level]);
    }
    logInfo("HRRR temperature profile valid=" + out.timestamp + " 2m=" +
            std::to_string(out.has2m) + " dew2m=" +
            std::to_string(out.has2mDew) + " " + sampleInfo +
            (fullProfile ? " complete" : " incomplete"));
    return true;
}

bool fetchHrrrTemperatureProfile(const GribGrid& grid, std::time_t target,
                                 HrrrProfile& out) {
    if (mrmsEnv("MRMS_SKIP_HRRR_PROFILE") != nullptr) return false;

    std::tm tm{};
    gmtime_r(&target, &tm);
    tm.tm_min = 0;
    tm.tm_sec = 0;
    const std::time_t hourStart = timegm(&tm);

    static std::string cachedKey;
    static std::string cachedGrib;

    for (int hoursBack = 0; hoursBack <= 2; ++hoursBack) {
        const std::time_t cycle = hourStart - static_cast<time_t>(hoursBack) * 3600;
        std::tm cycleTm{};
        gmtime_r(&cycle, &cycleTm);
        const int fileIndex = hoursBack;

        char dateBuf[16];
        char keyBuf[40];
        std::snprintf(dateBuf, sizeof(dateBuf), "%04d%02d%02d",
                      cycleTm.tm_year + 1900, cycleTm.tm_mon + 1, cycleTm.tm_mday);
        std::snprintf(keyBuf, sizeof(keyBuf), "profile_%s_%02d_f%02d", dateBuf,
                      cycleTm.tm_hour, fileIndex);

        std::string grib;
        if (!cachedKey.empty() && cachedKey == keyBuf && !cachedGrib.empty()) {
            grib = cachedGrib;
        } else {
            std::ostringstream fileName;
            fileName << "hrrr.t" << std::setfill('0') << std::setw(2) << cycleTm.tm_hour
                     << "z.wrfprsf" << std::setw(2) << fileIndex << ".grib2";
            const std::string s3Key =
                std::string("hrrr.") + dateBuf + "/conus/" + fileName.str();
            const std::string gribUrl =
                std::string(kHrrrPressureBaseUrl) + dateBuf + "/conus/" + fileName.str();

            // Inventory and byte ranges come from the same source: the S3
            // bucket first, NOMADS when the cycle is not there yet.
            std::string inventory;
            bool fromS3 = getHrrrObject(s3Key + ".idx", inventory);
            if (!fromS3 && !downloadUrlOnceQuiet404(gribUrl + ".idx", inventory)) continue;

            std::vector<HrrrByteRange> ranges;
            if (!parseHrrrProfileRanges(inventory, ranges)) {
                logError("Cannot locate all nine TMP levels in " +
                         (fromS3 ? sci::aws::s3_uri(sci::aws::kHrrrBucket, s3Key) : gribUrl) +
                         ".idx");
                continue;
            }

            std::string payload;
            bool ok = true;
            for (const HrrrByteRange& range : ranges) {
                std::string part;
                bool got = false;
                if (fromS3) {
                    sci::aws::GetOptions options;
                    options.range = std::make_pair(static_cast<std::uint64_t>(range.start),
                                                   static_cast<std::uint64_t>(range.end));
                    got = getHrrrObject(s3Key, part, options);
                } else {
                    got = downloadUrlRange(gribUrl, range.start, range.end, part);
                }
                if (!got) {
                    ok = false;
                    break;
                }
                payload.append(part);
            }
            if (!ok || payload.empty()) continue;
            cachedKey = keyBuf;
            cachedGrib = payload;
            grib = std::move(payload);
        }

        // Preserve the already decoded 2 m field while trying each pressure
        // cycle; replacing out wholesale would discard the near-surface end.
        HrrrProfile candidate = out;
        if (!decodeHrrrPressureProfile(grib, grid, target, candidate)) continue;
        if (!candidate.valid()) continue;
        decodeHrrrSteeringWind(grib, grid, candidate.timestamp, candidate.wind);
        out = std::move(candidate);
        return true;
    }

    logError("Real HRRR surface-to-700mb temperature profile unavailable; "
             "skipping gated HRRR types");
    return false;
}

bool envFlagEnabled(const char* name, bool fallback);

// US Standard Atmosphere heights (m MSL) of kProfileLevels. HRRR pressure
// levels are not terrain-following; this maps each level to an approximate
// height so it can be compared with the real HRRR orography.
constexpr int kProfileLevelStdHeightM[kProfileLevelCount] = {
    111, 323, 540, 762, 988, 1457, 1949, 2466, 3012};
static_assert(sizeof(kProfileLevelStdHeightM) / sizeof(kProfileLevelStdHeightM[0]) ==
                  kProfileLevelCount,
              "one standard height per profile level");
// A level counts as above ground only when its standard height clears the
// terrain by this margin. Cold winter air lowers real pressure-level heights
// by 100-200 m, so the margin errs toward calling a marginal level underground.
constexpr int kDefaultProfileAboveGroundMarginM = 150;
// Depth searched for a warm nose over elevated terrain, measured up from the
// lowest above-ground level. It spans two or three levels, like the 925-850 mb
// layer the sea-level test reads, and reaches about 1.5-2 km above ground.
constexpr int kWarmNoseLayerDepthM = 1400;

int profileAboveGroundMarginM() {
    const char* value = mrmsEnv("MRMS_PROFILE_ABOVE_GROUND_MARGIN_M");
    if (value == nullptr || *value == '\0') return kDefaultProfileAboveGroundMarginM;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > 1000) {
        return kDefaultProfileAboveGroundMarginM;
    }
    return static_cast<int>(parsed);
}

// HRRR fields are scattered from the native 3 km grid onto the 0.01-degree
// MRMS grid one native point per cell, so only about one cell in thirteen
// gets a value. Every per-cell profile check then fails on missing data
// rather than on the real column. Give each empty cell the 2 m temperature,
// dewpoint, pressure-level temperatures and terrain of the nearest cell that
// has HRRR data, all from that one cell, within MRMS_HRRR_PROFILE_FILL_CELLS
// (Chebyshev distance; 0 disables). Cells that already have a value keep it.
constexpr int kDefaultHrrrProfileFillCells = 4;

int hrrrProfileFillCells() {
    const char* value = mrmsEnv("MRMS_HRRR_PROFILE_FILL_CELLS");
    if (value == nullptr || *value == '\0') return kDefaultHrrrProfileFillCells;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > 50) {
        return kDefaultHrrrProfileFillCells;
    }
    return static_cast<int>(parsed);
}

void fillHrrrProfileGaps(const GribGrid& grid, std::vector<int16_t>& terrainM,
                         HrrrProfile& profile) {
    const int radius = hrrrProfileFillCells();
    if (radius <= 0) {
        logInfo("HRRR profile gap fill: off (MRMS_HRRR_PROFILE_FILL_CELLS=0)");
        return;
    }
    const long ni = grid.ni;
    const long nj = grid.nj;
    if (ni <= 0 || nj <= 0) return;
    const size_t count = static_cast<size_t>(ni) * static_cast<size_t>(nj);

    std::vector<std::vector<int16_t>*> fields;
    std::vector<int16_t> missing;
    auto addField = [&](std::vector<int16_t>& field, int16_t missingValue) {
        if (field.size() == count) {
            fields.push_back(&field);
            missing.push_back(missingValue);
        }
    };
    addField(profile.t2mC, kMissingTemp);
    addField(profile.t2mDewC, kMissingTemp);
    for (auto& level : profile.levelC) addField(level, kMissingTemp);
    addField(terrainM, kMissingTerrain);
    if (fields.empty()) return;

    // Two-pass Chebyshev distance transform that carries the index of the
    // nearest seed cell, the same propagation the HRRR coverage fill uses.
    constexpr uint8_t kFar = 255;
    std::vector<uint8_t> distance(count, kFar);
    std::vector<uint32_t> source(count, 0);
    size_t seeds = 0;
    for (size_t i = 0; i < count; ++i) {
        for (size_t f = 0; f < fields.size(); ++f) {
            if ((*fields[f])[i] != missing[f]) {
                distance[i] = 0;
                source[i] = static_cast<uint32_t>(i);
                ++seeds;
                break;
            }
        }
    }
    if (seeds == 0) return;
    auto relax = [&](size_t i, size_t from) {
        if (distance[from] < kFar && distance[from] + 1 < distance[i]) {
            distance[i] = static_cast<uint8_t>(distance[from] + 1);
            source[i] = source[from];
        }
    };
    const size_t stride = static_cast<size_t>(ni);
    for (long row = 0; row < nj; ++row) {
        for (long col = 0; col < ni; ++col) {
            const size_t i = static_cast<size_t>(row) * stride + static_cast<size_t>(col);
            if (row > 0) {
                if (col > 0) relax(i, i - stride - 1);
                relax(i, i - stride);
                if (col < ni - 1) relax(i, i - stride + 1);
            }
            if (col > 0) relax(i, i - 1);
        }
    }
    for (long row = nj - 1; row >= 0; --row) {
        for (long col = ni - 1; col >= 0; --col) {
            const size_t i = static_cast<size_t>(row) * stride + static_cast<size_t>(col);
            if (row < nj - 1) {
                if (col < ni - 1) relax(i, i + stride + 1);
                relax(i, i + stride);
                if (col > 0) relax(i, i + stride - 1);
            }
            if (col < ni - 1) relax(i, i + 1);
        }
    }

    size_t filledCells = 0;
    for (size_t i = 0; i < count; ++i) {
        if (distance[i] == 0 || distance[i] > radius) continue;
        ++filledCells;
        const size_t from = source[i];
        for (size_t f = 0; f < fields.size(); ++f) {
            std::vector<int16_t>& field = *fields[f];
            if (field[i] == missing[f]) field[i] = field[from];
        }
    }
    logInfo("HRRR profile gap fill: radius=" + std::to_string(radius) +
            " seed-cells=" + std::to_string(seeds) +
            " filled-cells=" + std::to_string(filledCells));
}

// Fills HrrrProfile::firstLevelAboveGround from the real HRRR orography.
// MRMS_PROFILE_TERRAIN=0 skips it and restores the terrain-blind profile gate.
void assignFirstLevelAboveGround(const std::vector<int16_t>& terrainM,
                                 HrrrProfile& profile) {
    profile.firstLevelAboveGround.clear();
    if (!envFlagEnabled("MRMS_PROFILE_TERRAIN", true)) {
        logInfo("HRRR profile terrain masking: off (MRMS_PROFILE_TERRAIN=0)");
        return;
    }
    if (terrainM.empty() || terrainM.size() != profile.t2mC.size()) {
        logError("HRRR terrain does not match the temperature profile grid; "
                 "profile gate will read every pressure level");
        return;
    }
    const int marginM = profileAboveGroundMarginM();
    profile.firstLevelAboveGround.assign(terrainM.size(), 0);
    std::array<uint32_t, kProfileLevelCount + 1> cellsByLevel{};
    for (size_t i = 0; i < terrainM.size(); ++i) {
        uint8_t first = 0;
        if (terrainM[i] != kMissingTerrain) {
            const int ground = static_cast<int>(terrainM[i]) + marginM;
            while (first < kProfileLevelCount &&
                   kProfileLevelStdHeightM[first] < ground) {
                ++first;
            }
        }
        profile.firstLevelAboveGround[i] = first;
        ++cellsByLevel[first];
    }
    std::string info;
    for (size_t level = 0; level <= kProfileLevelCount; ++level) {
        if (level) info += ",";
        info += (level < kProfileLevelCount
                     ? std::to_string(kProfileLevels[level])
                     : std::string("none")) +
                "=" + std::to_string(cellsByLevel[level]);
    }
    logInfo("HRRR profile terrain masking: margin=" + std::to_string(marginM) +
            "m lowest-level-above-ground " + info);
}

// Real HRRR cycles lag the observation hour. Try the previous cycle first,
// then the current one, then two hours back. The NOMADS subset keeps the
// transfer small enough for the normal two-minute MRMS cadence.
bool fetchHrrrTypes(const GribGrid& grid, const std::string& mrmsTimestamp,
                    bool enabled, HrrrTypes& out, HrrrProfile& profile) {
    if (!enabled || mrmsEnv("MRMS_SKIP_HRRR") != nullptr) return false;

    std::time_t target = 0;
    if (!parseTimestamp(mrmsTimestamp, target)) {
        logError("Cannot parse MRMS timestamp for HRRR matching: " + mrmsTimestamp);
        return false;
    }

    static std::string cachedKey;
    static std::string cachedGrib;

    std::tm tm{};
    gmtime_r(&target, &tm);
    tm.tm_min = 0;
    tm.tm_sec = 0;
    const std::time_t hourStart = timegm(&tm);
    const std::time_t offsets[3] = {-3600, 0, -7200};

    for (std::time_t offset : offsets) {
        const std::time_t cycle = hourStart + offset;
        std::tm cycleTm{};
        gmtime_r(&cycle, &cycleTm);
        const int stepMinutes = static_cast<int>(
            std::lround(static_cast<double>(target - cycle) / 60.0 / 15.0)) * 15;
        const int fileIndex = stepMinutes <= 0 ? 0 : (stepMinutes + 45) / 60;

        char dateBuf[16];
        char keyBuf[32];
        std::snprintf(dateBuf, sizeof(dateBuf), "%04d%02d%02d",
                      cycleTm.tm_year + 1900, cycleTm.tm_mon + 1, cycleTm.tm_mday);
        std::snprintf(keyBuf, sizeof(keyBuf), "%s_%02d_%02d", dateBuf,
                      cycleTm.tm_hour, fileIndex);

        std::string grib;
        if (!cachedKey.empty() && cachedKey == keyBuf && !cachedGrib.empty()) {
            grib = cachedGrib;
        } else {
            std::ostringstream url;
            url << kHrrrFilterUrl
                << "?file=hrrr.t" << std::setfill('0') << std::setw(2)
                << cycleTm.tm_hour << "z.wrfsubhf" << std::setw(2) << fileIndex
                << ".grib2"
                << "&lev_surface=on&lev_2_m_above_ground=on"
                << "&var_CRAIN=on&var_CSNOW=on&var_CFRZR=on&var_CICEP=on"
                << "&var_TMP=on&var_DPT=on&var_HGT=on"
                << "&subregion=&leftlon=-131&rightlon=-59&toplat=56&bottomlat=18"
                << "&dir=/hrrr." << dateBuf << "/conus";
            if (!downloadUrl(url.str(), grib)) continue;
            cachedKey = keyBuf;
            cachedGrib = grib;
        }

        HrrrTypes candidate;
        if (!decodeHrrrCategorical(grib, grid, target, candidate)) continue;
        if (!decodeHrrrTerrain(grib, grid, candidate.terrainM)) {
            logError("HRRR terrain height unavailable; METAR elevation "
                     "matching will be skipped");
        }

        HrrrProfile candidateProfile;
        if (!decodeHrrr2mTemperature(grib, grid, target, candidateProfile)) {
            logError("HRRR 2 m temperature unavailable for this categorical cycle");
        }
        if (!fetchHrrrTemperatureProfile(grid, target, candidateProfile)) {
            logError("HRRR temperature gate unavailable; HRRR types will be held back");
        }
        fillHrrrProfileGaps(grid, candidate.terrainM, candidateProfile);
        assignFirstLevelAboveGround(candidate.terrainM, candidateProfile);
        out = std::move(candidate);
        profile = std::move(candidateProfile);
        return true;
    }

    logError("Real HRRR categorical fields unavailable; keeping MRMS-only types");
    return false;
}

uint16_t precipType(double flag);

double profileTempC(const std::vector<int16_t>& values, size_t index) {
    if (index >= values.size() || values[index] == kMissingTemp) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return values[index] / 10.0;
}

// Stull (2011) wet-bulb approximation from the real HRRR 2 m temperature and
// dewpoint. Wet-bulb is the physically appropriate phase threshold near 0 C:
// evaporative cooling can keep hydrometeors frozen even when the 2 m dry-bulb
// temperature is a little above freezing.
double wetBulbC(double tempC, double dewC) {
    const double es = 6.112 * std::exp(17.67 * tempC / (tempC + 243.5));
    const double e = 6.112 * std::exp(17.67 * dewC / (dewC + 243.5));
    const double rh = std::clamp(100.0 * e / es, 0.0, 100.0);
    return tempC * std::atan(0.151977 * std::sqrt(rh + 8.313659)) +
           std::atan(tempC + rh) -
           std::atan(rh - 1.676331) +
           0.00391838 * std::pow(rh, 1.5) * std::atan(0.023101 * rh) -
           4.686035;
}

// Real METAR present weather and surface temperature/dewpoint from the same
// aviationweather.gov cache StratoCast already displays. One nearest, recent
// station vote is placed on the native MRMS grid; dense station clusters do
// not receive extra weight.
constexpr const char* kMetarCacheUrl =
    "https://aviationweather.gov/data/cache/metars.cache.csv.gz";
constexpr int kMetarMaxValidityOffsetMinutes = 90;
// Present-weather votes use a wider radius; the temperature fact-check is kept
// local so a distant valley station cannot veto snow over a mountain. Votes
// keep full weight out to kMetarFullWeightCells and fade to zero at the radius.
constexpr int kMetarMaxGridCells = 50;
constexpr int kMetarFullWeightCells = 10;
constexpr int kDefaultMetarFactCheckCells = 12;
constexpr double kMetarLapseRateCPerKm = 6.5;
constexpr double kMetarNearFreezingWetBulbMaxC = 1.0;
constexpr uint8_t kMetarTempBandUnknown = 0;
constexpr uint8_t kMetarTempBandFrozenSupport = 1;
constexpr uint8_t kMetarTempBandWarm = 2;
// The AviationWeather cache labels this column elevation_m, but some stations
// actually report feet. Resolve the unit against real HRRR terrain at the
// station itself instead of trusting the column name.
constexpr double kMetarElevationSentinel = 9999.0;
constexpr double kFeetPerMeter = 3.280839895;

struct MetarTypeGrid {
    std::string timestamp;
    long ni = 0;
    long nj = 0;
    std::vector<uint8_t> data;         // overlay IDs: 1 empty, 2 rain, 3 snow, 4 sleet, 5 FR
    std::vector<uint8_t> nearFreezing; // 1 where the nearest station wet-bulb <= 1 C
    std::vector<uint8_t> temperatureBand; // nearest station fact-check band
    // Present-weather vote strength, 0..255 for 0..1. Full strength near the
    // station, tapering linearly to zero at the vote radius, so a station tens
    // of kilometres away no longer counts as much as one on the spot.
    std::vector<uint8_t> voteWeight;
};

bool envFlagEnabled(const char* name, bool fallback) {
    const char* value = mrmsEnv(name);
    if (value == nullptr || *value == '\0') return fallback;
    return std::strcmp(value, "0") != 0 && std::strcmp(value, "off") != 0 &&
           std::strcmp(value, "OFF") != 0 && std::strcmp(value, "Off") != 0 &&
           std::strcmp(value, "no") != 0 && std::strcmp(value, "NO") != 0 &&
           std::strcmp(value, "false") != 0 &&
           std::strcmp(value, "FALSE") != 0;
}

bool consensusEnabled() {
    return envFlagEnabled("MRMS_PRECIP_CONSENSUS", true);
}

// Explicit HRRR-only mode. It can be reached from the command line with
// --hrrr-only or from the service environment with MRMS_HRRR_ONLY=1.
bool hrrrOnlyEnabled() {
    return envFlagEnabled("MRMS_HRRR_ONLY", false);
}

// HRRR is the authoritative base by default. MRMS snow and recent METAR
// fact-checks are still consulted above it; MRMS_HRRR_AUTHORITATIVE=0 restores
// the older weighted consensus. HRRR-only mode always keeps authority.
bool hrrrAuthoritativeEnabled() {
    return hrrrOnlyEnabled() ||
           envFlagEnabled("MRMS_HRRR_AUTHORITATIVE", true);
}

// In authoritative mode, require this many native snow cells in the real block
// collapsed into one output cell before writing snow. Default 1 preserves the
// correct HRRR snow even when it is the only snow vote in a fence block; 2+ is
// an optional stricter experiment and can discard real isolated snow.
int hrrrAuthoritativeSnowBlockMin() {
    const char* value =
        mrmsEnv("MRMS_HRRR_AUTHORITATIVE_SNOW_BLOCK_MIN");
    if (value == nullptr || *value == '\0') return 1;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > 4) return 1;
    return static_cast<int>(parsed);
}

// Authoritative HRRR range fill. A cell with no direct HRRR class takes the
// nearest real HRRR class within this square radius. Ties prefer frozen and
// snow classes over rain. 0 disables range fill and keeps only direct HRRR
// categorical cells.
long hrrrAuthoritativeCoverageCells() {
    const char* value = mrmsEnv("MRMS_HRRR_AUTH_COVERAGE_CELLS");
    if (value == nullptr || *value == '\0') return 25;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > 250) return 25;
    return parsed;
}

// A METAR temperature cannot fact-check a cell whose real HRRR terrain is far
// above the station. 300 m keeps valley stations from vetoing snow over nearby
// mountains; 0 disables all elevation handling, including lapse adjustment.
int metarElevationMatchMaxM() {
    const char* value = mrmsEnv("MRMS_METAR_ELEVATION_MATCH_M");
    if (value == nullptr || *value == '\0') return kDefaultMetarElevationMatchM;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > 3000) {
        return kDefaultMetarElevationMatchM;
    }
    return static_cast<int>(parsed);
}

// Grid-cell radius for METAR temperature fact-checks. 0 disables the fact-check
// while leaving present-weather votes intact.
int metarFactCheckMaxCells() {
    const char* value = mrmsEnv("MRMS_METAR_FACTCHECK_MAX_CELLS");
    if (value == nullptr || *value == '\0') return kDefaultMetarFactCheckCells;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0 || parsed > kMetarMaxGridCells) {
        return kDefaultMetarFactCheckCells;
    }
    return static_cast<int>(parsed);
}

std::vector<std::string> splitCsvLine(const std::string& line) {
    std::vector<std::string> fields;
    std::string current;
    bool quoted = false;
    for (char c : line) {
        if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            fields.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    fields.push_back(current);
    return fields;
}

bool parseMetarObservationTime(const std::string& text, std::time_t& out) {
    if (text.size() < 19) return false;
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (std::sscanf(text.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day,
                    &hour, &minute, &second) != 6) {
        return false;
    }
    std::tm value{};
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = hour;
    value.tm_min = minute;
    value.tm_sec = second;
    out = timegm(&value);
    return true;
}

double csvDouble(const std::string& text) {
    if (text.empty()) return std::numeric_limits<double>::quiet_NaN();
    try {
        size_t used = 0;
        const double value = std::stod(text, &used);
        if (used != text.size()) return std::numeric_limits<double>::quiet_NaN();
        return value;
    } catch (...) {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

// Present weather carries the observed phase; surface temperature/dewpoint
// resolves liquid reports at or below wet-bulb freezing as freezing rain.
uint16_t metarPrecipType(const std::string& wxString, double tempC, double dewC) {
    if (wxString.empty()) return kPrecipTypeEmpty;
    std::string wx;
    for (unsigned char c : wxString) wx.push_back(static_cast<char>(std::toupper(c)));
    auto has = [&wx](const char* code) {
        return wx.find(code) != std::string::npos;
    };
    if (has("FZRA") || has("FZDZ")) return kPrecipTypeFreezingRain;
    if (has("PL") || has("PE")) return kPrecipTypeSleet;
    if (has("SN") || has("SG") || has("IC")) return kPrecipTypeSnow;
    if (has("RA") || has("DZ") || has("SH")) {
        if (std::isfinite(tempC) && std::isfinite(dewC) &&
            wetBulbC(tempC, dewC) <= 0.0) {
            return kPrecipTypeFreezingRain;
        }
        return kPrecipTypeRain;
    }
    return kPrecipTypeEmpty;
}

bool gridLocationForLatLon(const GribGrid& grid, double latDeg, double lonDeg,
                           double& colF, double& rowF) {
    double gridLon = lonDeg;
    if (grid.lonFirst > 180.0 && gridLon < 0.0) gridLon += 360.0;
    if (grid.lonFirst < 0.0 && gridLon > 180.0) gridLon -= 360.0;
    const double latSign = grid.latLast >= grid.latFirst ? 1.0 : -1.0;
    const double lonSign = grid.lonLast >= grid.lonFirst ? 1.0 : -1.0;
    colF = (gridLon - grid.lonFirst) / (lonSign * grid.di);
    rowF = (latDeg - grid.latFirst) / (latSign * grid.dj);
    return colF >= -kMetarMaxGridCells && rowF >= -kMetarMaxGridCells &&
           colF < grid.ni + kMetarMaxGridCells &&
           rowF < grid.nj + kMetarMaxGridCells;
}

struct MetarStationVote {
    double colF = 0.0;
    double rowF = 0.0;
    long long ageSeconds = std::numeric_limits<long long>::max();
    uint8_t type = kPrecipTypeEmpty;
    bool nearFreezing = false;
    uint8_t temperatureBand = kMetarTempBandUnknown;
    int16_t elevationM = kMissingElevation;
    double elevationRaw = std::numeric_limits<double>::quiet_NaN();
    bool hasFactTemp = false;
    double factTempC = std::numeric_limits<double>::quiet_NaN();
};

bool fetchMetarTypes(const GribGrid& grid, const std::string& mrmsTimestamp,
                     const std::vector<int16_t>* hrrrTerrainM,
                     MetarTypeGrid& out) {
    if (hrrrTerrainM != nullptr &&
        hrrrTerrainM->size() !=
            static_cast<size_t>(grid.ni) * static_cast<size_t>(grid.nj)) {
        hrrrTerrainM = nullptr;
    }
    const int elevationMatchMaxM = metarElevationMatchMaxM();
    const int factCheckRadius = metarFactCheckMaxCells();
    const std::string cacheKey =
        mrmsTimestamp + "|elev" + std::to_string(elevationMatchMaxM) +
        "|fact" + std::to_string(factCheckRadius) +
        (hrrrTerrainM != nullptr ? "|terrain" : "|no-terrain");
    out.timestamp = mrmsTimestamp;
    out.ni = grid.ni;
    out.nj = grid.nj;
    out.data.assign(static_cast<size_t>(grid.ni) * static_cast<size_t>(grid.nj),
                    kPrecipTypeEmpty);
    out.nearFreezing.assign(
        static_cast<size_t>(grid.ni) * static_cast<size_t>(grid.nj), 0);
    out.temperatureBand.assign(
        static_cast<size_t>(grid.ni) * static_cast<size_t>(grid.nj),
        kMetarTempBandUnknown);
    out.voteWeight.assign(
        static_cast<size_t>(grid.ni) * static_cast<size_t>(grid.nj), 0);
    if (mrmsEnv("MRMS_SKIP_METAR") != nullptr) return false;

    std::time_t target = 0;
    if (!parseTimestamp(mrmsTimestamp, target)) {
        logError("Cannot parse MRMS timestamp for METAR matching: " + mrmsTimestamp);
        return false;
    }

    static std::string cachedKey;
    static MetarTypeGrid cached;
    if (cachedKey == cacheKey && cached.ni == grid.ni && cached.nj == grid.nj &&
        cached.data.size() == out.data.size() &&
        cached.nearFreezing.size() == out.nearFreezing.size() &&
        cached.temperatureBand.size() == out.temperatureBand.size() &&
        cached.voteWeight.size() == out.voteWeight.size()) {
        out = cached;
        return true;
    }

    std::string csv;
    if (!fetchCompressedUrl(kMetarCacheUrl, csv)) {
        logError("Real METAR cache unavailable; consensus will omit surface obs");
        return false;
    }

    // Keep only the newest qualifying report per station. One station therefore
    // casts at most one vote in any native cell, regardless of station density.
    std::map<std::string, MetarStationVote> stations;
    std::istringstream input(csv);
    std::string line;
    if (!std::getline(input, line)) return false;  // header
    const std::vector<std::string> header = splitCsvLine(line);
    std::size_t elevationColumn = std::string::npos;
    for (std::size_t i = 0; i < header.size(); ++i) {
        if (header[i] == "elevation_m") {
            elevationColumn = i;
            break;
        }
    }
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        const std::vector<std::string> fields = splitCsvLine(line);
        if (fields.size() < 22) continue;

        std::time_t observed = 0;
        if (!parseMetarObservationTime(fields[2], observed)) continue;
        const long long ageSeconds = std::llabs(
            static_cast<long long>(observed) - static_cast<long long>(target));
        if (ageSeconds >
            static_cast<long long>(kMetarMaxValidityOffsetMinutes) * 60LL) {
            continue;
        }

        const double lat = csvDouble(fields[3]);
        const double lon = csvDouble(fields[4]);
        if (!std::isfinite(lat) || !std::isfinite(lon)) continue;
        const double tempC = csvDouble(fields[5]);
        const double dewC = csvDouble(fields[6]);
        const double elevationRaw =
            elevationColumn != std::string::npos &&
                    fields.size() > elevationColumn
                ? csvDouble(fields[elevationColumn])
                : std::numeric_limits<double>::quiet_NaN();
        const uint16_t type = metarPrecipType(fields[21], tempC, dewC);
        // A missing dewpoint still leaves the real dry-bulb temperature usable
        // for the HRRR fact-check. Present weather remains a separate vote.
        const bool haveTemp = std::isfinite(tempC);
        const double factCheckTempC =
            haveTemp ? (std::isfinite(dewC) ? wetBulbC(tempC, dewC) : tempC)
                     : std::numeric_limits<double>::quiet_NaN();
        const bool nearFreezing =
            haveTemp && factCheckTempC <= kMetarNearFreezingWetBulbMaxC;
        const uint8_t temperatureBand =
            !haveTemp ? kMetarTempBandUnknown
                      : (nearFreezing ? kMetarTempBandFrozenSupport
                                      : kMetarTempBandWarm);
        // A station with no present weather can still fact-check HRRR phase, so
        // keep it without casting a categorical METAR vote.
        if (type == kPrecipTypeEmpty &&
            temperatureBand == kMetarTempBandUnknown) {
            continue;
        }

        double colF = 0.0;
        double rowF = 0.0;
        if (!gridLocationForLatLon(grid, lat, lon, colF, rowF)) continue;

        const std::string stationId = fields[1];
        auto it = stations.find(stationId);
        if (it != stations.end() && it->second.ageSeconds <= ageSeconds) continue;
        stations[stationId] = MetarStationVote{
            colF, rowF, ageSeconds, static_cast<uint8_t>(type), nearFreezing,
            temperatureBand, kMissingElevation, elevationRaw, haveTemp,
            factCheckTempC};
    }

    // Resolve the cache's mixed elevation units against real HRRR orography at
    // each station. A value is treated as feet only when it misses the model
    // terrain at that station by more than kMetarFeetMismatchM as metres and
    // converting it to metres at least halves that miss.
    uint32_t elevationFeetConvertedStations = 0;
    for (auto& entry : stations) {
        MetarStationVote& station = entry.second;
        if (!std::isfinite(station.elevationRaw) ||
            station.elevationRaw >= kMetarElevationSentinel ||
            station.elevationRaw < -500.0) {
            continue;
        }
        double elevationM = station.elevationRaw;
        const double feetAsMetres = elevationM / kFeetPerMeter;
        bool usedTerrain = false;
        if (hrrrTerrainM != nullptr) {
            const long stationCol = std::lround(station.colF);
            const long stationRow = std::lround(station.rowF);
            if (stationCol >= 0 && stationRow >= 0 && stationCol < grid.ni &&
                stationRow < grid.nj) {
                const size_t stationIndex =
                    static_cast<size_t>(stationRow) * static_cast<size_t>(grid.ni) +
                    static_cast<size_t>(stationCol);
                const int16_t terrainM = (*hrrrTerrainM)[stationIndex];
                if (terrainM != kMissingTerrain) {
                    const double terrain = static_cast<double>(terrainM);
                    usedTerrain = true;
                    // Only a reading that is far off as metres and clearly
                    // closer as feet is converted. HRRR terrain is a 3 km
                    // average, so a small mismatch says nothing about units,
                    // and a correct metre value near sea level must stay.
                    const double metreMissM = std::abs(elevationM - terrain);
                    const double feetMissM = std::abs(feetAsMetres - terrain);
                    if (metreMissM > kMetarFeetMismatchM &&
                        feetMissM < 0.5 * metreMissM) {
                        elevationM = feetAsMetres;
                        ++elevationFeetConvertedStations;
                    }
                }
            }
        }
        if (!usedTerrain && elevationM > 5000.0) {
            // Even without terrain coverage, values this large cannot be metres
            // at a real METAR station.
            elevationM = feetAsMetres;
            ++elevationFeetConvertedStations;
        }
        station.elevationM = static_cast<int16_t>(std::clamp(
            std::lround(elevationM),
            static_cast<long>(kMissingElevation) + 1, 32767L));
    }

    const size_t count = out.data.size();
    const double radius = static_cast<double>(kMetarMaxGridCells);

    // Present-weather votes use the wider station radius.
    std::vector<double> bestDistance(count, std::numeric_limits<double>::max());
    std::vector<long long> bestAge(
        count, std::numeric_limits<long long>::max());
    for (const auto& entry : stations) {
        const MetarStationVote& station = entry.second;
        const long minCol = std::max(
            0L, static_cast<long>(std::floor(station.colF - radius)));
        const long maxCol = std::min(
            grid.ni - 1, static_cast<long>(std::ceil(station.colF + radius)));
        const long minRow = std::max(
            0L, static_cast<long>(std::floor(station.rowF - radius)));
        const long maxRow = std::min(
            grid.nj - 1, static_cast<long>(std::ceil(station.rowF + radius)));
        for (long row = minRow; row <= maxRow; ++row) {
            for (long col = minCol; col <= maxCol; ++col) {
                const double distance = std::hypot(
                    station.colF - static_cast<double>(col),
                    station.rowF - static_cast<double>(row));
                if (distance > radius) continue;
                const size_t index = static_cast<size_t>(row) *
                                         static_cast<size_t>(grid.ni) +
                                     static_cast<size_t>(col);
                if (distance > bestDistance[index] ||
                    (distance == bestDistance[index] &&
                     station.ageSeconds >= bestAge[index])) {
                    continue;
                }
                bestDistance[index] = distance;
                bestAge[index] = station.ageSeconds;
                out.data[index] = station.type;
                const double fade =
                    distance <= kMetarFullWeightCells
                        ? 1.0
                        : (radius - distance) /
                              (radius - static_cast<double>(kMetarFullWeightCells));
                out.voteWeight[index] = static_cast<uint8_t>(
                    std::lround(255.0 * std::clamp(fade, 0.0, 1.0)));
            }
        }
    }

    // Temperature fact-checks use a shorter radius and adjust the station's
    // real wet-bulb/dry-bulb temperature upward terrain using the standard
    // lapse rate. A warm valley station therefore stops vetoing HRRR snow when
    // the target cell is high enough to be genuinely colder.
    uint32_t elevationComparedCells = 0;
    uint32_t elevationLapseAdjustedCells = 0;
    uint32_t elevationMismatchCells = 0;
    int maxAbsElevationDiffM = 0;
    const double factRadius = static_cast<double>(factCheckRadius);
    if (factCheckRadius > 0) {
        std::vector<double> bestFactDistance(
            count, std::numeric_limits<double>::max());
        std::vector<long long> bestFactAge(
            count, std::numeric_limits<long long>::max());
        for (const auto& entry : stations) {
            const MetarStationVote& station = entry.second;
            if (!station.hasFactTemp) continue;
            const long minCol = std::max(
                0L, static_cast<long>(std::floor(station.colF - factRadius)));
            const long maxCol = std::min(
                grid.ni - 1,
                static_cast<long>(std::ceil(station.colF + factRadius)));
            const long minRow = std::max(
                0L, static_cast<long>(std::floor(station.rowF - factRadius)));
            const long maxRow = std::min(
                grid.nj - 1,
                static_cast<long>(std::ceil(station.rowF + factRadius)));
            for (long row = minRow; row <= maxRow; ++row) {
                for (long col = minCol; col <= maxCol; ++col) {
                    const double distance = std::hypot(
                        station.colF - static_cast<double>(col),
                        station.rowF - static_cast<double>(row));
                    if (distance > factRadius) continue;
                    const size_t index =
                        static_cast<size_t>(row) * static_cast<size_t>(grid.ni) +
                        static_cast<size_t>(col);
                    if (distance > bestFactDistance[index] ||
                        (distance == bestFactDistance[index] &&
                         station.ageSeconds >= bestFactAge[index])) {
                        continue;
                    }
                    bestFactDistance[index] = distance;
                    bestFactAge[index] = station.ageSeconds;

                    double effectiveTempC = station.factTempC;
                    bool hardSuppressed = false;
                    if (station.elevationM != kMissingElevation &&
                        hrrrTerrainM != nullptr &&
                        (*hrrrTerrainM)[index] != kMissingTerrain) {
                        const int targetAboveStationM =
                            static_cast<int>((*hrrrTerrainM)[index]) -
                            static_cast<int>(station.elevationM);
                        ++elevationComparedCells;
                        maxAbsElevationDiffM = std::max(
                            maxAbsElevationDiffM,
                            std::abs(targetAboveStationM));
                        if (elevationMatchMaxM > 0 && targetAboveStationM > 0) {
                            effectiveTempC -=
                                kMetarLapseRateCPerKm *
                                static_cast<double>(targetAboveStationM) /
                                1000.0;
                            ++elevationLapseAdjustedCells;
                        }
                        if (elevationMatchMaxM > 0 &&
                            targetAboveStationM > elevationMatchMaxM) {
                            hardSuppressed = true;
                            ++elevationMismatchCells;
                        }
                    }
                    const bool effectiveNearFreezing =
                        !hardSuppressed &&
                        effectiveTempC <= kMetarNearFreezingWetBulbMaxC;
                    out.nearFreezing[index] = effectiveNearFreezing ? 1 : 0;
                    out.temperatureBand[index] =
                        hardSuppressed
                            ? kMetarTempBandUnknown
                            : (effectiveNearFreezing
                                   ? kMetarTempBandFrozenSupport
                                   : kMetarTempBandWarm);
                }
            }
        }
    }

    uint32_t votingStations = 0;
    uint32_t nearFreezingStations = 0;
    uint32_t warmStations = 0;
    uint32_t elevationStations = 0;
    for (const auto& entry : stations) {
        if (entry.second.type != kPrecipTypeEmpty) ++votingStations;
        if (entry.second.temperatureBand == kMetarTempBandFrozenSupport) {
            ++nearFreezingStations;
        }
        if (entry.second.temperatureBand == kMetarTempBandWarm) ++warmStations;
        if (entry.second.elevationM != kMissingElevation) ++elevationStations;
    }
    uint32_t cellVotes = 0;
    uint32_t nearFreezingCells = 0;
    uint32_t warmCells = 0;
    std::array<uint32_t, 6> byType{};
    for (size_t i = 0; i < out.data.size(); ++i) {
        const uint8_t type = out.data[i];
        if (type != kPrecipTypeEmpty) {
            ++cellVotes;
            if (type < byType.size()) ++byType[type];
        }
        if (out.temperatureBand[i] == kMetarTempBandFrozenSupport) {
            ++nearFreezingCells;
        }
        if (out.temperatureBand[i] == kMetarTempBandWarm) ++warmCells;
    }
    logInfo("METAR consensus votes: max-age-min=" +
            std::to_string(kMetarMaxValidityOffsetMinutes) +
            " factcheck-radius-cells=" + std::to_string(factCheckRadius) +
            " elevation-match-m=" + std::to_string(elevationMatchMaxM) +
            " elevation-stations=" + std::to_string(elevationStations) +
            " elevation-feet-converted-stations=" +
            std::to_string(elevationFeetConvertedStations) +
            " elevation-compared-cells=" +
            std::to_string(elevationComparedCells) +
            " elevation-lapse-adjusted-cells=" +
            std::to_string(elevationLapseAdjustedCells) +
            " elevation-mismatch-cells=" +
            std::to_string(elevationMismatchCells) +
            " elevation-max-diff-m=" + std::to_string(maxAbsElevationDiffM) +
            " stations=" + std::to_string(votingStations) +
            " near-freezing-stations=" + std::to_string(nearFreezingStations) +
            " warm-stations=" + std::to_string(warmStations) +
            " cells=" + std::to_string(cellVotes) +
            " near-freezing-cells=" + std::to_string(nearFreezingCells) +
            " warm-factcheck-cells=" + std::to_string(warmCells) +
            " rain/snow/sleet/fr=" +
            std::to_string(byType[kPrecipTypeRain]) + "/" +
            std::to_string(byType[kPrecipTypeSnow]) + "/" +
            std::to_string(byType[kPrecipTypeSleet]) + "/" +
            std::to_string(byType[kPrecipTypeFreezingRain]));
    cachedKey = cacheKey;
    cached = out;
    return true;
}

// Warmest real HRRR temperature in the layer that can melt falling snow.
// Where 925 and 850 mb both lie above the terrain this is exactly the old
// sea-level test, max(T925, T850). Over higher terrain those levels are
// underground and carry extrapolated, unrealistically warm values, so the
// layer is instead every pressure level from the lowest one above ground up
// to kWarmNoseLayerDepthM above that level. Where no pressure level clears
// the terrain at all, nothing aloft is observed and -infinity is returned:
// the surface wet-bulb alone then decides the phase.
double profileWarmNoseC(const HrrrProfile& profile, size_t index) {
    constexpr size_t k925 = 3;  // kProfileLevels = 1000,975,950,925,900,850,800,750,700
    constexpr size_t k850 = 5;
    const size_t first = index < profile.firstLevelAboveGround.size()
                             ? profile.firstLevelAboveGround[index]
                             : 0;
    if (first <= k925) {
        const double t925 = profileTempC(profile.levelC[k925], index);
        const double t850 = profileTempC(profile.levelC[k850], index);
        if (!std::isfinite(t925) || !std::isfinite(t850)) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        return std::max(t925, t850);
    }
    if (first >= kProfileLevelCount) {
        return -std::numeric_limits<double>::infinity();
    }
    const int top = kProfileLevelStdHeightM[first] + kWarmNoseLayerDepthM;
    double warmest = std::numeric_limits<double>::quiet_NaN();
    for (size_t level = first; level < kProfileLevelCount; ++level) {
        if (level > first && kProfileLevelStdHeightM[level] > top) break;
        const double t = profileTempC(profile.levelC[level], index);
        if (!std::isfinite(t)) return std::numeric_limits<double>::quiet_NaN();
        warmest = std::isfinite(warmest) ? std::max(warmest, t) : t;
    }
    return warmest;
}

// The sleet refreeze layer must also be above ground. Where 700 mb is
// underground nothing aloft can refreeze, so sleet is not supported.
double profileT700C(const HrrrProfile& profile, size_t index) {
    constexpr size_t k700 = 8;
    if (index < profile.firstLevelAboveGround.size() &&
        profile.firstLevelAboveGround[index] > k700) {
        return std::numeric_limits<double>::infinity();
    }
    return profileTempC(profile.levelC[k700], index);
}

// The frozen-phase gate uses the real HRRR surface-to-700 mb column. Wet-bulb
// <= 0 C is the surface phase criterion; freezing rain also needs a warm nose,
// and sleet needs that warm nose plus a cold upper layer to refreeze melted
// hydrometeors. Both are allowed next to MRMS rain or MRMS snow because the
// column, not the surrounding observed type, decides the phase. Opt-in rain and
// snow fills keep their dry-bulb checks so they cannot contradict the model.
bool profileSupportsType(const HrrrProfile& profile, uint8_t type, size_t index) {
    if (!profile.valid() || index >= profile.t2mC.size() ||
        index >= profile.t2mDewC.size()) {
        return false;
    }
    const double surface = profileTempC(profile.t2mC, index);
    const double dew = profileTempC(profile.t2mDewC, index);
    if (!std::isfinite(surface) || !std::isfinite(dew)) return false;
    const double wetBulb = wetBulbC(surface, dew);

    const double warmNose = profileWarmNoseC(profile, index);
    const double t700 = profileT700C(profile, index);
    if (std::isnan(warmNose) || std::isnan(t700)) return false;

    switch (type) {
        case kPrecipTypeRain:
            return surface >= 0.5;
        case kPrecipTypeSnow:
            return surface <= 0.5 && warmNose <= 1.0;
        case kPrecipTypeFreezingRain:
            return wetBulb <= 0.0 && warmNose >= 0.5;
        case kPrecipTypeSleet:
            return wetBulb <= 0.0 && warmNose >= 0.5 && t700 <= -2.0;
        default:
            return false;
    }
}

struct SnowCorrectionThresholds {
    // Near-freezing wet-bulb and a shallow warm nose still support wet snow at
    // the surface in real HRRR soundings. This is the tested middle setting;
    // 0.0/0.5 is the conservative A/B and 1.0/1.0 is the loose A/B.
    double wetBulbMaxC = 0.5;
    double warmNoseMaxC = 1.0;
};

// The 0.02-degree output drops three of every four native MRMS cells. Real
// HRRR snow corrections often land on those dropped cells, so recover them
// with a narrow real-class check instead of losing them. Enabled by default;
// MRMS_PRECIP_2X2_SNOW=0 restores the old nearest/top-left behavior for A/B.
bool precipSnowRecoveryEnabled() {
    const char* value = mrmsEnv("MRMS_PRECIP_2X2_SNOW");
    return value == nullptr || (std::strcmp(value, "0") != 0 &&
                                std::strcmp(value, "off") != 0 &&
                                std::strcmp(value, "OFF") != 0);
}

SnowCorrectionThresholds snowCorrectionThresholdsFromEnv() {
    SnowCorrectionThresholds thresholds;
    auto read = [](const char* name, double fallback, double low, double high) {
        const char* value = mrmsEnv(name);
        if (value == nullptr || *value == '\0') return fallback;
        char* end = nullptr;
        const double parsed = std::strtod(value, &end);
        if (end == value || parsed < low || parsed > high ||
            !std::isfinite(parsed)) {
            return fallback;
        }
        return parsed;
    };
    thresholds.wetBulbMaxC =
        read("MRMS_HRRR_SNOW_TW_MAX_C", thresholds.wetBulbMaxC, -2.0, 2.0);
    thresholds.warmNoseMaxC =
        read("MRMS_HRRR_SNOW_WARMNOSE_MAX_C", thresholds.warmNoseMaxC, -1.0, 2.0);
    return thresholds;
}

// Snow correction for the known MRMS rain bias in warm-surface winter events.
// HRRR microphysics must actually say snow; the real 2 m wet-bulb and the real
// 925/850 mb warm nose must stay within configurable cold-side limits. The
// default is a tested near-freezing/shallow-warm-nose setting; env knobs keep
// the stricter and looser real-profile A/B tests available.
bool profileSupportsSnowCorrection(const HrrrProfile& profile, size_t index,
                                   const SnowCorrectionThresholds& thresholds) {
    if (!profile.valid() || index >= profile.t2mC.size() ||
        index >= profile.t2mDewC.size()) {
        return false;
    }
    const double surface = profileTempC(profile.t2mC, index);
    const double dew = profileTempC(profile.t2mDewC, index);
    if (!std::isfinite(surface) || !std::isfinite(dew)) return false;

    const double warmNose = profileWarmNoseC(profile, index);
    if (std::isnan(warmNose)) return false;

    return wetBulbC(surface, dew) <= thresholds.wetBulbMaxC &&
           warmNose <= thresholds.warmNoseMaxC;
}

double rawForHrrrType(uint8_t type) {
    switch (type) {
        case kPrecipTypeRain: return kRawHrrrRain;
        case kPrecipTypeSnow: return kRawHrrrSnow;
        case kPrecipTypeSleet: return kRawHrrrSleet;
        case kPrecipTypeFreezingRain: return kRawHrrrFreezingRain;
        default: return 0.0;
    }
}

// Real HRRR sleet/freezing rain and a conservative HRRR snow correction are
// applied by default. Frozen phases can override MRMS rain or snow wherever
// the real profile supports them. HRRR snow correction only fills a native
// MRMS "no precipitation" cell; it never relabels observed MRMS rain. Real
// HRRR rain fills other empty cells, and every written cell is still masked by
// observed reflectivity.
bool mergeHrrrTypes(GribData& precip, const HrrrTypes& hrrr,
                    const HrrrProfile& profile, uint32_t& added,
                    uint32_t& overridden, uint32_t& gated) {
    added = 0;
    overridden = 0;
    gated = 0;
    std::array<uint32_t, 6> filledByType{};
    std::array<uint32_t, 6> overrodeByType{};
    std::array<uint32_t, 6> gatedByType{};
    if (hrrr.nlat != precip.grid.nj || hrrr.nlon != precip.grid.ni) {
        logError("HRRR categorical grid does not match the MRMS PrecipFlag grid");
        return false;
    }
    auto envOff = [](const char* name) {
        const char* value = mrmsEnv(name);
        return value != nullptr &&
               (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0 ||
                std::strcmp(value, "OFF") == 0);
    };
    auto envEnabled = [&envOff](const char* name, bool fallback) {
        const char* value = mrmsEnv(name);
        if (value == nullptr || *value == '\0') return fallback;
        return !envOff(name);
    };
    const bool profileAvailable = profile.valid();
    const bool restoreBoth =
        mrmsEnv("MRMS_HRRR_RAIN_SNOW_FILL") != nullptr;
    const bool allowRainFill =
        restoreBoth || envEnabled("MRMS_HRRR_RAIN_FILL", kDefaultHrrrRainFill);
    // MRMS_HRRR_SNOW_FILL=1 restores the old snow-only fill for A/B tests.
    const bool allowSnowFill =
        restoreBoth || kDefaultHrrrSnowFill ||
        mrmsEnv("MRMS_HRRR_SNOW_FILL") != nullptr;
    const bool allowSnowCorrection = !envOff("MRMS_HRRR_SNOW_CORRECTION");
    // Default final behavior observed in the A/B cycles. Setting 0 restores
    // the old snow-correction path that could relabel MRMS rain as snow.
    const bool snowFillOnly = envEnabled("MRMS_HRRR_SNOW_FILL_ONLY", true);
    const SnowCorrectionThresholds snowThresholds =
        snowCorrectionThresholdsFromEnv();
    for (size_t i = 0; i < precip.values.size() && i < hrrr.data.size(); ++i) {
        const uint8_t hrrrType = hrrr.data[i];
        if (hrrrType == 0) continue;
        const uint16_t mrmsType = precipType(precip.values[i]);

        if (!allowRainFill && hrrrType == kPrecipTypeRain) continue;

        bool snowCorrectionPath = false;
        if (hrrrType == kPrecipTypeSnow && !allowSnowFill) {
            if (!allowSnowCorrection) continue;
            if (!profileAvailable ||
                !profileSupportsSnowCorrection(profile, i, snowThresholds)) {
                ++gated;
                ++gatedByType[hrrrType];
                continue;
            }
            snowCorrectionPath = true;
        } else if (!profileAvailable ||
                   !profileSupportsType(profile, hrrrType, i)) {
            ++gated;
            ++gatedByType[hrrrType];
            continue;
        }

        const bool frozenOverride = hrrrType == kPrecipTypeSleet ||
                                    hrrrType == kPrecipTypeFreezingRain;
        // Frozen phases can sit beside MRMS rain or MRMS snow. Snow correction
        // is deliberately narrower: it only fixes MRMS's warm-surface rain bias
        // where HRRR says snow and the column is genuinely cold.
        const bool canWrite = snowCorrectionPath
            ? (mrmsType == kPrecipTypeEmpty ||
               (!snowFillOnly && mrmsType == kPrecipTypeRain))
            : (mrmsType == kPrecipTypeEmpty ||
               (frozenOverride && (mrmsType == kPrecipTypeRain ||
                                   mrmsType == kPrecipTypeSnow)));
        if (!canWrite || mrmsType == hrrrType) continue;

        const double raw = rawForHrrrType(hrrrType);
        if (raw <= 0.0) continue;
        precip.values[i] = raw;
        if (mrmsType == kPrecipTypeEmpty) {
            ++added;
            ++filledByType[hrrrType];
        } else {
            ++overridden;
            ++overrodeByType[hrrrType];
        }
    }
    logInfo("HRRR temperature gate: rain-fill=" +
            std::string(allowRainFill ? "on" : "off") +
            " snow-fill=" + std::string(allowSnowFill ? "on" : "off") +
            " snow-correction=" +
            std::string(allowSnowCorrection && !allowSnowFill ? "on" : "off") +
            " snow-tw-max=" + std::to_string(snowThresholds.wetBulbMaxC) +
            " snow-warmnose-max=" + std::to_string(snowThresholds.warmNoseMaxC) +
            " filled=" + std::to_string(added) +
            " overrode=" + std::to_string(overridden) +
            " rejected=" + std::to_string(gated));
    logInfo("HRRR gate by type rain/snow/sleet/fr: filled=" +
            std::to_string(filledByType[kPrecipTypeRain]) + "/" +
            std::to_string(filledByType[kPrecipTypeSnow]) + "/" +
            std::to_string(filledByType[kPrecipTypeSleet]) + "/" +
            std::to_string(filledByType[kPrecipTypeFreezingRain]) +
            " overrode=" + std::to_string(overrodeByType[kPrecipTypeRain]) + "/" +
            std::to_string(overrodeByType[kPrecipTypeSnow]) + "/" +
            std::to_string(overrodeByType[kPrecipTypeSleet]) + "/" +
            std::to_string(overrodeByType[kPrecipTypeFreezingRain]) +
            " rejected=" + std::to_string(gatedByType[kPrecipTypeRain]) + "/" +
            std::to_string(gatedByType[kPrecipTypeSnow]) + "/" +
            std::to_string(gatedByType[kPrecipTypeSleet]) + "/" +
            std::to_string(gatedByType[kPrecipTypeFreezingRain]));
    return true;
}

// Weighted real-source consensus with an authoritative HRRR base. MRMS casts
// one vote, real HRRR categorical coverage casts two, and the nearest recent
// METAR casts one. HRRR snow gains one more vote only where a short-radius
// cluster of real MRMS/HRRR snow supports it. In authoritative mode a real HRRR
// class wins unless MRMS reports snow or a recent METAR fact-check contradicts
// it; weighted voting remains the fallback where no HRRR class is in range.
// The MRMS PrecipFlag footprint defines which cells are valid precipitation:
// HRRR chooses the type inside that footprint and never expands it. Direct HRRR
// cells always outrank nearest-class range fill. Ties resolve MRMS > HRRR >
// METAR. No cell is written unless a real source votes, and the reflectivity
// mask still decides what is drawn. An optional full-domain result is produced
// from the same votes without the MRMS footprint gate so single-site radars can
// apply the identical consensus to every locally visible pixel.
// --hrrr-only suppresses the MRMS and METAR votes and lets HRRR supply both the
// footprint and the type.
bool buildConsensusPrecipTypes(GribData& precip, const HrrrTypes* hrrr,
                               const HrrrProfile* profile,
                               const MetarTypeGrid* metar,
                               std::vector<uint8_t>* fullResolvedOut = nullptr) {
    if (hrrr != nullptr &&
        (hrrr->nlat != precip.grid.nj || hrrr->nlon != precip.grid.ni ||
         hrrr->data.size() != precip.values.size())) {
        logError("HRRR consensus grid does not match MRMS PrecipFlag grid; "
                 "omitting HRRR votes");
        hrrr = nullptr;
    }
    if (metar != nullptr &&
        (metar->nj != precip.grid.nj || metar->ni != precip.grid.ni ||
         metar->data.size() != precip.values.size() ||
         metar->nearFreezing.size() != precip.values.size() ||
         metar->temperatureBand.size() != precip.values.size() ||
         metar->voteWeight.size() != precip.values.size())) {
        logError("METAR consensus grid does not match MRMS PrecipFlag grid; "
                 "omitting METAR votes and fact-checks");
        metar = nullptr;
    }

    auto envOff = [](const char* name) {
        const char* value = mrmsEnv(name);
        return value != nullptr &&
               (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0 ||
                std::strcmp(value, "OFF") == 0);
    };
    auto envEnabled = [&envOff](const char* name, bool fallback) {
        const char* value = mrmsEnv(name);
        if (value == nullptr || *value == '\0') return fallback;
        return !envOff(name);
    };
    const bool restoreBoth = mrmsEnv("MRMS_HRRR_RAIN_SNOW_FILL") != nullptr;
    const bool allowRainFill =
        restoreBoth || envEnabled("MRMS_HRRR_RAIN_FILL", kDefaultHrrrRainFill);
    const bool allowSnowFill =
        restoreBoth || kDefaultHrrrSnowFill ||
        mrmsEnv("MRMS_HRRR_SNOW_FILL") != nullptr;
    const bool allowSnowCorrection = !envOff("MRMS_HRRR_SNOW_CORRECTION");
    const bool snowFillOnly = envEnabled("MRMS_HRRR_SNOW_FILL_ONLY", true);
    const bool hrrrOnly = hrrrOnlyEnabled();
    const bool hrrrAuthoritative = hrrrAuthoritativeEnabled();
    const bool metarFactCheckEnabled = !hrrrOnly && metar != nullptr;
    const long hrrrCoverageRadius =
        hrrrAuthoritative ? hrrrAuthoritativeCoverageCells() : 0;
    const SnowCorrectionThresholds snowThresholds =
        snowCorrectionThresholdsFromEnv();

    constexpr uint8_t kSourceMrms = 0;
    constexpr uint8_t kSourceHrrr = 1;
    constexpr uint8_t kSourceMetar = 2;
    constexpr uint8_t kSourceNone = 3;
    const long snowSupportRadius = []() -> long {
        const char* value =
            mrmsEnv("MRMS_CONSENSUS_SNOW_SUPPORT_CELLS");
        if (value == nullptr || *value == '\0') return 25;
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value || parsed < 0 || parsed > 100) return 25;
        return parsed;
    }();
    const uint16_t snowSupportMinCells = []() -> uint16_t {
        const char* value =
            mrmsEnv("MRMS_CONSENSUS_SNOW_SUPPORT_MIN_CELLS");
        if (value == nullptr || *value == '\0') return 200;
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value || parsed < 1 || parsed > 500) return 200;
        return static_cast<uint16_t>(parsed);
    }();

    // Gate the real HRRR categorical field before it gets any vote weight.
    auto hrrrSupportedType = [&](size_t index) -> uint8_t {
        if (hrrr == nullptr || index >= hrrr->data.size() ||
            profile == nullptr || !profile->valid() ||
            index >= profile->t2mC.size()) {
            return kPrecipTypeEmpty;
        }
        const uint8_t hrrrType = hrrr->data[index];
        if (hrrrType == kHrrrTypeEmpty) return kPrecipTypeEmpty;
        if (hrrrType == kPrecipTypeRain && !allowRainFill) {
            return kPrecipTypeEmpty;
        }
        bool supported = false;
        if (hrrrType == kPrecipTypeSnow && !allowSnowFill) {
            supported = allowSnowCorrection &&
                        profileSupportsSnowCorrection(
                            *profile, index, snowThresholds);
        } else {
            supported = profileSupportsType(*profile, hrrrType, index);
        }
        return supported ? hrrrType
                         : static_cast<uint8_t>(kPrecipTypeEmpty);
    };

    // HRRR stays authoritative, but its class must pass the same real
    // temperature-profile gate the weighted path uses, checked at the target
    // cell (range-filled classes come from up to 25 cells away). Without a
    // usable profile, rain and snow still pass but sleet and freezing rain are
    // held back, because those classes depend entirely on the warm nose.
    const bool profileUsable = profile != nullptr && profile->valid();
    auto authoritativeProfileAllows = [&](uint8_t type, size_t index) -> bool {
        if (!profileUsable || index >= profile->t2mC.size()) {
            return type == kPrecipTypeRain || type == kPrecipTypeSnow;
        }
        if (type == kPrecipTypeSnow) {
            return profileSupportsType(*profile, type, index) ||
                   profileSupportsSnowCorrection(*profile, index,
                                                 snowThresholds);
        }
        return profileSupportsType(*profile, type, index);
    };

    // Observed MRMS snow may replace an HRRR sleet or freezing-rain class only
    // when the evidence agrees: no nearby METAR reports ice, and either a
    // METAR reports snow or the HRRR column itself supports snow.
    auto mrmsSnowMayOverrideIce = [&](size_t index, uint8_t metarType) -> bool {
        if (metarType == kPrecipTypeSleet ||
            metarType == kPrecipTypeFreezingRain) {
            return false;
        }
        if (metarType == kPrecipTypeSnow) return true;
        if (!profileUsable || index >= profile->t2mC.size()) return true;
        return profileSupportsType(*profile, kPrecipTypeSnow, index) ||
               profileSupportsSnowCorrection(*profile, index, snowThresholds);
    };

    const size_t count = precip.values.size();
    if (fullResolvedOut != nullptr) {
        fullResolvedOut->assign(count, kPrecipTypeEmpty);
    }
    uint32_t fullTypedCells = 0;
    // A square dilation of real snow seeds. It is two O(rows*cols) passes, so
    // the short-radius support test does not become a per-cell neighborhood
    // scan over the 24.5M-cell national grid.
    std::vector<uint8_t> realSnow(count, 0);
    for (size_t i = 0; i < count; ++i) {
        if (precipType(precip.values[i]) == kPrecipTypeSnow ||
            hrrrSupportedType(i) == kPrecipTypeSnow) {
            realSnow[i] = 1;
        }
    }
    const long ni = precip.grid.ni;
    const long nj = precip.grid.nj;

    // Authoritative HRRR coverage. Direct HRRR cells are kept exactly. Empty
    // cells take the nearest real HRRR class inside the square range, so the
    // fill is categorical real-source coverage rather than an invented or
    // averaged class. Direct cells outrank range-filled cells permanently.
    std::vector<uint8_t> hrrrCoverage(count, kHrrrTypeEmpty);
    uint32_t hrrrAuthoritativeSeedCells = 0;
    uint32_t hrrrAuthoritativeFilledCells = 0;
    uint32_t mrmsValidCells = 0;
    uint32_t hrrrOutsideMrmsSkipped = 0;
    // In the default authoritative path MRMS PrecipFlag is the published
    // footprint. HRRR coverage is built over the full domain so single-site
    // sampling can use it, but the MRMS pseudo-station still publishes only
    // inside the footprint. HRRR-only suppresses MRMS and uses HRRR as both
    // footprint and type.
    const bool restrictToMrmsValid = hrrrAuthoritative && !hrrrOnly;
    std::vector<uint8_t> mrmsValid(count, 0);
    if (restrictToMrmsValid) {
        for (size_t i = 0; i < count; ++i) {
            if (precipType(precip.values[i]) != kPrecipTypeEmpty) {
                mrmsValid[i] = 1;
                ++mrmsValidCells;
            }
        }
    }
    if (hrrrAuthoritative && hrrr != nullptr && hrrr->data.size() == count &&
        ni > 0 && nj > 0) {
        for (size_t i = 0; i < count; ++i) {
            const uint8_t rawType = hrrr->data[i];
            if (rawType >= kPrecipTypeRain &&
                rawType <= kPrecipTypeFreezingRain) {
                hrrrCoverage[i] = rawType;
                ++hrrrAuthoritativeSeedCells;
            }
        }
        if (hrrrCoverageRadius > 0) {
            // Exact Chebyshev-distance propagation in two passes. The nearest
            // real HRRR class wins; equal distances prefer frozen/snow classes
            // so rain does not outvote a real snow seed in a fence zone.
            constexpr uint8_t kInfiniteDistance = 255;
            auto relax = [&](uint8_t& current, uint8_t neighbor) {
                if (neighbor < kInfiniteDistance &&
                    static_cast<int>(neighbor) + 1 < current) {
                    current = static_cast<uint8_t>(neighbor + 1);
                }
            };
            std::vector<uint8_t> distance(count, kInfiniteDistance);
            std::vector<uint8_t> bestDistance(count, kInfiniteDistance);
            for (uint8_t type : {kPrecipTypeRain, kPrecipTypeSnow,
                                 kPrecipTypeSleet,
                                 kPrecipTypeFreezingRain}) {
                std::fill(distance.begin(), distance.end(),
                          kInfiniteDistance);
                for (size_t i = 0; i < count; ++i) {
                    if (hrrr->data[i] == type) distance[i] = 0;
                }
                for (long row = 0; row < nj; ++row) {
                    for (long col = 0; col < ni; ++col) {
                        const size_t index =
                            static_cast<size_t>(row) * static_cast<size_t>(ni) +
                            static_cast<size_t>(col);
                        if (row > 0) {
                            if (col > 0) {
                                relax(distance[index], distance[index - ni - 1]);
                            }
                            relax(distance[index], distance[index - ni]);
                            if (col < ni - 1) {
                                relax(distance[index], distance[index - ni + 1]);
                            }
                        }
                        if (col > 0) relax(distance[index], distance[index - 1]);
                    }
                }
                for (long row = nj - 1; row >= 0; --row) {
                    for (long col = ni - 1; col >= 0; --col) {
                        const size_t index =
                            static_cast<size_t>(row) * static_cast<size_t>(ni) +
                            static_cast<size_t>(col);
                        if (row < nj - 1) {
                            if (col < ni - 1) {
                                relax(distance[index], distance[index + ni + 1]);
                            }
                            relax(distance[index], distance[index + ni]);
                            if (col > 0) {
                                relax(distance[index], distance[index + ni - 1]);
                            }
                        }
                        if (col < ni - 1) relax(distance[index], distance[index + 1]);
                    }
                }
                for (size_t i = 0; i < count; ++i) {
                    if (distance[i] > static_cast<uint8_t>(hrrrCoverageRadius)) {
                        continue;
                    }
                    const bool better =
                        distance[i] < bestDistance[i] ||
                        (distance[i] == bestDistance[i] &&
                         hrrrCoverageRank(type) >
                             hrrrCoverageRank(hrrrCoverage[i]));
                    if (!better) continue;
                    if (hrrrCoverage[i] == kHrrrTypeEmpty) {
                        ++hrrrAuthoritativeFilledCells;
                    }
                    hrrrCoverage[i] = type;
                    bestDistance[i] = distance[i];
                }
            }
        }
    }

    std::vector<uint16_t> snowNearby(count, 0);
    if (snowSupportRadius > 0 && ni > 0 && nj > 0 &&
        count == static_cast<size_t>(ni) * static_cast<size_t>(nj)) {
        std::vector<uint16_t> horizontal(count, 0);
        std::vector<uint32_t> prefix(static_cast<size_t>(ni) + 1, 0);
        for (long row = 0; row < nj; ++row) {
            const size_t rowStart = static_cast<size_t>(row) * static_cast<size_t>(ni);
            prefix[0] = 0;
            for (long col = 0; col < ni; ++col) {
                prefix[static_cast<size_t>(col) + 1] =
                    prefix[static_cast<size_t>(col)] + realSnow[rowStart + static_cast<size_t>(col)];
            }
            for (long col = 0; col < ni; ++col) {
                const long lo = std::max(0L, col - snowSupportRadius);
                const long hi = std::min(ni - 1, col + snowSupportRadius);
                horizontal[rowStart + static_cast<size_t>(col)] =
                    static_cast<uint16_t>(
                        prefix[static_cast<size_t>(hi) + 1] -
                        prefix[static_cast<size_t>(lo)]);
            }
        }
        for (long col = 0; col < ni; ++col) {
            long run = 0;
            for (long row = 0; row < nj; ++row) {
                const long addRow = row + snowSupportRadius;
                if (addRow < nj) {
                    run += horizontal[static_cast<size_t>(addRow) *
                                      static_cast<size_t>(ni) +
                                      static_cast<size_t>(col)];
                }
                const long dropRow = row - snowSupportRadius - 1;
                if (dropRow >= 0) {
                    run -= horizontal[static_cast<size_t>(dropRow) *
                                      static_cast<size_t>(ni) +
                                      static_cast<size_t>(col)];
                }
                snowNearby[static_cast<size_t>(row) * static_cast<size_t>(ni) +
                           static_cast<size_t>(col)] =
                    static_cast<uint16_t>(std::min(run, 65535L));
            }
        }
    }

    std::vector<uint8_t> resolved(count, kPrecipTypeEmpty);
    uint32_t mrmsVoteCells = 0;
    uint32_t hrrrVoteCells = 0;
    uint32_t metarVoteCells = 0;
    uint32_t snowSupportCells = 0;
    uint32_t hrrrAuthoritativeCells = 0;
    uint32_t mrmsSnowOverrides = 0;
    uint32_t mrmsSnowIceKept = 0;
    uint32_t hrrrProfileRejects = 0;
    std::array<uint32_t, 6> hrrrProfileRejectsByType{};
    uint32_t metarFrozenRejects = 0;
    uint32_t metarRainRejects = 0;
    uint32_t tiedCells = 0;
    std::array<uint32_t, 6> resultByType{};
    std::array<uint32_t, 6> fullResultByType{};

    auto isFrozenPrecipType = [](uint8_t type) {
        return type == kPrecipTypeSnow || type == kPrecipTypeSleet ||
               type == kPrecipTypeFreezingRain;
    };
    auto applyResolved = [&](size_t index, uint8_t type, uint8_t mrmsType) {
        resolved[index] = type;
        ++resultByType[type];
        if (type == mrmsType) return;
        // Preserve the real MRMS raw flag when the observation itself wins.
        const double raw = rawForHrrrType(type);
        if (raw > 0.0) precip.values[index] = raw;
    };

    for (size_t i = 0; i < count; ++i) {
        std::array<float, 6> votes{};
        std::array<uint8_t, 6> firstSource{};
        firstSource.fill(kSourceNone);

        // The full-domain grid always resolves a type where a real source
        // votes. The published MRMS pseudo-station may still be footprint
        // limited; that gate is applied only at the end of this loop.
        const bool nationalCell = !restrictToMrmsValid || mrmsValid[i] != 0;

        auto addVote = [&](uint8_t type, uint8_t source, float weight) {
            if (type == kPrecipTypeEmpty || type >= votes.size() ||
                weight <= 0.0f) {
                return;
            }
            votes[type] += weight;
            firstSource[type] = std::min(firstSource[type], source);
        };

        const uint8_t mrmsType = precipType(precip.values[i]);
        if (!hrrrOnly) {
            addVote(mrmsType, kSourceMrms, static_cast<float>(kMrmsVoteWeight));
            if (mrmsType != kPrecipTypeEmpty && nationalCell) ++mrmsVoteCells;
        }

        uint8_t metarType = kPrecipTypeEmpty;
        uint8_t metarBand = kMetarTempBandUnknown;
        if (metar != nullptr) {
            if (i < metar->data.size()) metarType = metar->data[i];
            if (i < metar->temperatureBand.size()) {
                metarBand = metar->temperatureBand[i];
            }
        }
        if (!hrrrOnly) {
            const float metarWeight =
                metar != nullptr && i < metar->voteWeight.size()
                    ? static_cast<float>(kMetarVoteWeight) *
                          static_cast<float>(metar->voteWeight[i]) / 255.0f
                    : 0.0f;
            addVote(metarType, kSourceMetar, metarWeight);
            if (metarType != kPrecipTypeEmpty && nationalCell) ++metarVoteCells;
        }

        const uint8_t hrrrCoverageType =
            hrrr != nullptr && i < hrrrCoverage.size()
                ? hrrrCoverage[i]
                : static_cast<uint8_t>(kHrrrTypeEmpty);
        const bool haveHrrrCoverage =
            hrrrCoverageType >= kPrecipTypeRain &&
            hrrrCoverageType <= kPrecipTypeFreezingRain;

        // Recent METAR temperature/present weather is a real-source fact-check
        // on HRRR, not a synthetic replacement. Warm surface air rejects HRRR
        // frozen classes unless the station itself reports frozen precipitation;
        // a near-freezing station reporting frozen precipitation rejects HRRR
        // rain. With no recent station, HRRR remains authoritative.
        bool factCheckRejected = false;
        if (metarFactCheckEnabled && haveHrrrCoverage) {
            if (metarBand == kMetarTempBandWarm &&
                isFrozenPrecipType(hrrrCoverageType) &&
                !isFrozenPrecipType(metarType)) {
                factCheckRejected = true;
                if (nationalCell) ++metarFrozenRejects;
            } else if (metarBand == kMetarTempBandFrozenSupport &&
                       hrrrCoverageType == kPrecipTypeRain &&
                       isFrozenPrecipType(metarType)) {
                factCheckRejected = true;
                if (nationalCell) ++metarRainRejects;
            }
        }

        bool profileGateRejected = false;
        if (hrrrAuthoritative && haveHrrrCoverage && !factCheckRejected &&
            !authoritativeProfileAllows(hrrrCoverageType, i)) {
            profileGateRejected = true;
            if (nationalCell) {
                ++hrrrProfileRejects;
                ++hrrrProfileRejectsByType[hrrrCoverageType];
            }
        }
        const bool authoritativeHrrrVote = hrrrAuthoritative &&
                                           haveHrrrCoverage &&
                                           !factCheckRejected &&
                                           !profileGateRejected;
        uint8_t hrrrVoteType = kPrecipTypeEmpty;
        if (authoritativeHrrrVote) {
            hrrrVoteType = hrrrCoverageType;
        } else if (!factCheckRejected) {
            // Non-authoritative fallback keeps the real profile gate, and so
            // does a cell whose authoritative class failed it: only a direct
            // HRRR class that passes the column check here can still vote. A
            // fact-checked HRRR cell casts no vote at all.
            hrrrVoteType = hrrrSupportedType(i);
            const bool nearFreezing =
                metar != nullptr && i < metar->nearFreezing.size() &&
                metar->nearFreezing[i] != 0;
            const bool snowSupportCase =
                hrrrVoteType == kPrecipTypeSnow && nearFreezing &&
                i < snowNearby.size() && snowNearby[i] >= snowSupportMinCells;
            // Unsupported HRRR snow must not relabel an observed non-snow
            // class. The real nearby-snow plus near-freezing case is the
            // deliberate exception.
            if (hrrrVoteType == kPrecipTypeSnow && !allowSnowFill &&
                snowFillOnly && mrmsType != kPrecipTypeEmpty &&
                mrmsType != kPrecipTypeSnow && !snowSupportCase) {
                hrrrVoteType = kPrecipTypeEmpty;
            }
            if (snowSupportCase && nationalCell) ++snowSupportCells;
        }
        int hrrrWeight = kHrrrVoteWeight;
        if (!authoritativeHrrrVote && hrrrVoteType == kPrecipTypeSnow &&
            metarFactCheckEnabled && i < snowNearby.size() &&
            snowNearby[i] >= snowSupportMinCells &&
            metarBand == kMetarTempBandFrozenSupport) {
            hrrrWeight += kSnowSupportBonus;
        }
        addVote(hrrrVoteType, kSourceHrrr,
                static_cast<float>(authoritativeHrrrVote ? kHrrrVoteWeight
                                                         : hrrrWeight));
        if (hrrrVoteType != kPrecipTypeEmpty && nationalCell) ++hrrrVoteCells;

        uint8_t winner = kPrecipTypeEmpty;
        if (authoritativeHrrrVote) {
            winner = hrrrCoverageType;
            // MRMS snow is the explicit exception to HRRR authority. It always
            // replaces HRRR rain; it replaces HRRR sleet or freezing rain only
            // when the METARs and the HRRR column back snow up.
            if (!hrrrOnly && mrmsType == kPrecipTypeSnow &&
                winner != kPrecipTypeSnow) {
                const bool iceClass = winner == kPrecipTypeSleet ||
                                      winner == kPrecipTypeFreezingRain;
                if (!iceClass || mrmsSnowMayOverrideIce(i, metarType)) {
                    winner = kPrecipTypeSnow;
                    if (nationalCell) ++mrmsSnowOverrides;
                } else if (nationalCell) {
                    ++mrmsSnowIceKept;
                }
            }
            if (nationalCell) ++hrrrAuthoritativeCells;
        } else {
            float winnerVotes = 0.0f;
            uint8_t winnerSource = kSourceNone;
            for (uint8_t type = 2; type < votes.size(); ++type) {
                if (votes[type] <= 0.0f) continue;
                if (votes[type] > winnerVotes ||
                    (votes[type] == winnerVotes &&
                     firstSource[type] < winnerSource)) {
                    winner = type;
                    winnerVotes = votes[type];
                    winnerSource = firstSource[type];
                }
            }
            if (winner == kPrecipTypeEmpty) {
                if (fullResolvedOut != nullptr) (*fullResolvedOut)[i] = winner;
                continue;
            }

            uint32_t tiedWinners = 0;
            for (uint8_t type = 2; type < votes.size(); ++type) {
                if (votes[type] == winnerVotes) ++tiedWinners;
            }
            if (tiedWinners > 1 && nationalCell) ++tiedCells;
            if (!hrrrOnly && mrmsType == kPrecipTypeSnow &&
                haveHrrrCoverage && factCheckRejected &&
                winner == kPrecipTypeSnow && nationalCell) {
                ++mrmsSnowOverrides;
            }
        }

        if (fullResolvedOut != nullptr) (*fullResolvedOut)[i] = winner;
        ++fullTypedCells;
        fullResultByType[winner]++;

        // The full grid is complete; only the MRMS pseudo-station remains
        // footprint limited. Its raw values are never changed outside that
        // footprint, so the renderer cannot draw types over MRMS-empty area.
        if (!nationalCell) {
            ++hrrrOutsideMrmsSkipped;
            continue;
        }
        applyResolved(i, winner, mrmsType);
    }

    logInfo("Precip consensus: hrrr-authoritative=" +
            std::string(hrrrAuthoritative ? "on" : "off") +
            " hrrr-only=" + std::string(hrrrOnly ? "on" : "off") +
            " hrrr-authoritative-cells=" +
            std::to_string(hrrrAuthoritativeCells) +
            " hrrr-auth-seed-cells=" +
            std::to_string(hrrrAuthoritativeSeedCells) +
            " hrrr-auth-range-cells=" +
            std::to_string(hrrrAuthoritativeFilledCells) +
            " hrrr-auth-range=" + std::to_string(hrrrCoverageRadius) +
            " mrms-valid-cells=" + std::to_string(mrmsValidCells) +
            " hrrr-outside-mrms-skipped=" +
            std::to_string(hrrrOutsideMrmsSkipped) +
            " hrrr-profile-rejects=" + std::to_string(hrrrProfileRejects) +
            " (rain/snow/sleet/fr=" +
            std::to_string(hrrrProfileRejectsByType[kPrecipTypeRain]) + "/" +
            std::to_string(hrrrProfileRejectsByType[kPrecipTypeSnow]) + "/" +
            std::to_string(hrrrProfileRejectsByType[kPrecipTypeSleet]) + "/" +
            std::to_string(hrrrProfileRejectsByType[kPrecipTypeFreezingRain]) +
            ")" +
            " mrms-snow-overrides=" + std::to_string(mrmsSnowOverrides) +
            " mrms-snow-ice-kept=" + std::to_string(mrmsSnowIceKept) +
            " metar-frozen-rejects=" + std::to_string(metarFrozenRejects) +
            " metar-rain-rejects=" + std::to_string(metarRainRejects) +
            " weights=mrms/" + std::to_string(kMrmsVoteWeight) +
            " hrrr/" + std::to_string(kHrrrVoteWeight) +
            " metar/" + std::to_string(kMetarVoteWeight) +
            " cells=" + std::to_string(count) +
            " typed=" + std::to_string(
                static_cast<uint32_t>(std::count_if(
                    resolved.begin(), resolved.end(), [](uint8_t value) {
                        return value != kPrecipTypeEmpty;
                    }))) +
            " full-typed=" + std::to_string(fullTypedCells) +
            " full-rain/snow/sleet/fr=" +
            std::to_string(fullResultByType[kPrecipTypeRain]) + "/" +
            std::to_string(fullResultByType[kPrecipTypeSnow]) + "/" +
            std::to_string(fullResultByType[kPrecipTypeSleet]) + "/" +
            std::to_string(fullResultByType[kPrecipTypeFreezingRain]) +
            " mrms-votes=" + std::to_string(mrmsVoteCells) +
            " hrrr-votes=" + std::to_string(hrrrVoteCells) +
            " metar-votes=" + std::to_string(metarVoteCells) +
            " snow-support-cells=" + std::to_string(snowSupportCells) +
            " support-radius=" + std::to_string(snowSupportRadius) +
            " support-min-cells=" + std::to_string(snowSupportMinCells) +
            " source-ties=" + std::to_string(tiedCells) +
            " rain/snow/sleet/fr=" +
            std::to_string(resultByType[kPrecipTypeRain]) + "/" +
            std::to_string(resultByType[kPrecipTypeSnow]) + "/" +
            std::to_string(resultByType[kPrecipTypeSleet]) + "/" +
            std::to_string(resultByType[kPrecipTypeFreezingRain]));
    return true;
}

void destinationPoint(double latDeg, double lonDeg, double bearingDeg,
                      double distanceKm, double& outLat, double& outLon) {
    constexpr double kEarthRadiusKm = 6371.0088;
    const double lat1 = latDeg * M_PI / 180.0;
    const double lon1 = lonDeg * M_PI / 180.0;
    const double bearing = bearingDeg * M_PI / 180.0;
    const double angular = distanceKm / kEarthRadiusKm;

    const double sinLat1 = std::sin(lat1);
    const double cosLat1 = std::cos(lat1);
    const double sinAngular = std::sin(angular);
    const double cosAngular = std::cos(angular);

    const double sinLat2 = sinLat1 * cosAngular + cosLat1 * sinAngular * std::cos(bearing);
    const double lat2 = std::asin(std::clamp(sinLat2, -1.0, 1.0));
    const double lon2 = lon1 + std::atan2(std::sin(bearing) * sinAngular * cosLat1,
                                         cosAngular - sinLat1 * sinLat2);

    outLat = lat2 * 180.0 / M_PI;
    outLon = normalizeLon(lon2 * 180.0 / M_PI);
}

bool reflectivityValid(double value) {
    // MRMS uses -999 for outside domain and -99 for unavailable/masked data.
    return value > -99.0;
}

bool reflectivityPixelValid(double dbz) {
    // The precip overlay must coincide with a reflectivity pixel the renderer
    // actually draws. Values below the default floor would be discarded by the
    // shader, leaving an unsupported floating type cell.
    return reflectivityValid(dbz) && dbz >= kPrecipMinVisibleDbz;
}

uint16_t quantizeReflectivity(double dbz) {
    constexpr double kMin = -33.0;
    constexpr double kStep = 0.5;
    const double clamped = std::clamp(dbz, kMin, 94.5);
    const double level = std::round((clamped - kMin) / kStep);
    return static_cast<uint16_t>(std::clamp(level, 2.0, 255.0));
}

uint16_t precipType(double flag) {
    // All MRMS rain-bearing flags collapse into one real type. The renderer
    // selects the rain palette section from this value and samples dBZ from
    // the separate reflectivity frame for the color within that section.
    const int value = static_cast<int>(std::lround(flag));
    switch (value) {
        case 1:   // warm stratiform rain
        case 6:   // convective rain
        case 7:   // rain mixed with hail
        case 10:  // cold stratiform rain
        case 91:  // tropical/stratiform rain mix
        case 96:  // tropical/convective rain mix
            return kPrecipTypeRain;
        case 3:
            return kPrecipTypeSnow;
        case 200:  // HRRR CRAIN where MRMS PrecipFlag has no type
            return kPrecipTypeRain;
        case 203:  // HRRR CSNOW where MRMS PrecipFlag has no type
            return kPrecipTypeSnow;
        case 201:  // HRRR CICEP
            return kPrecipTypeSleet;
        case 202:  // HRRR CFRZR
            return kPrecipTypeFreezingRain;
        case 2:  // already-resolved rain ID in the full-domain grid
        case 4:  // already-resolved sleet ID
        case 5:  // already-resolved freezing-rain ID
            return static_cast<uint16_t>(value);
        default:
            return kPrecipTypeEmpty;  // no coverage / unmapped
    }
}

bool sampleValid(const GribData& data, long col, long row, bool precip,
                 uint16_t& value) {
    if (col < 0 || row < 0 || col >= data.grid.ni || row >= data.grid.nj) {
        return false;
    }
    const double raw = data.values[static_cast<size_t>(row) *
                                   static_cast<size_t>(data.grid.ni) +
                                   static_cast<size_t>(col)];
    if (precip) {
        const uint16_t type = precipType(raw);
        if (type == kPrecipTypeEmpty) return false;
        value = type;
        return true;
    }
    if (!reflectivityValid(raw)) return false;
    value = quantizeReflectivity(raw);
    return true;
}

// The MRMS grid is ~1 km, the polar product is ~3 km/gate. Search a small
// neighborhood so small holes in the source coverage do not create artificial
// polar gaps, while keeping categorical precipitation values unblurred.
uint16_t sampleNearestValid(const GribData& data, double colF, double rowF,
                            bool precip) {
    const long centerCol = static_cast<long>(std::lround(colF));
    const long centerRow = static_cast<long>(std::lround(rowF));
    for (long radius = 0; radius <= 2; ++radius) {
        uint16_t best = 1;
        double bestDistance = std::numeric_limits<double>::max();
        bool found = false;
        for (long dr = -radius; dr <= radius; ++dr) {
            for (long dc = -radius; dc <= radius; ++dc) {
                if (radius > 0 && std::max(std::abs(dr), std::abs(dc)) != radius) continue;
                uint16_t candidate = 1;
                if (!sampleValid(data, centerCol + dc, centerRow + dr, precip, candidate)) {
                    continue;
                }
                const double dx = static_cast<double>(centerCol + dc) - colF;
                const double dy = static_cast<double>(centerRow + dr) - rowF;
                const double distance = dx * dx + dy * dy;
                if (!found || distance < bestDistance) {
                    found = true;
                    bestDistance = distance;
                    best = candidate;
                }
            }
        }
        if (found) return best;
    }
    return 1;
}

// Find the nearest GRIB point that satisfies a validity predicate. The source
// grid is ~1 km and the polar bins are now ~1 km near the center, but a small
// two-cell search still prevents isolated source holes from becoming polar
// gaps. Nearest-neighbor sampling keeps categorical values unblurred.
template <typename Validator>
bool findNearestRaw(const GribData& data, double colF, double rowF,
                    Validator valid, double& out) {
    const long centerCol = static_cast<long>(std::lround(colF));
    const long centerRow = static_cast<long>(std::lround(rowF));
    for (long radius = 0; radius <= 2; ++radius) {
        double bestRaw = 0.0;
        double bestDistance = std::numeric_limits<double>::max();
        bool found = false;
        for (long dr = -radius; dr <= radius; ++dr) {
            for (long dc = -radius; dc <= radius; ++dc) {
                if (radius > 0 && std::max(std::abs(dr), std::abs(dc)) != radius) continue;
                const long col = centerCol + dc;
                const long row = centerRow + dr;
                if (col < 0 || row < 0 || col >= data.grid.ni || row >= data.grid.nj) {
                    continue;
                }
                const double raw = data.values[static_cast<size_t>(row) *
                                               static_cast<size_t>(data.grid.ni) +
                                               static_cast<size_t>(col)];
                if (!valid(raw)) continue;

                const double dx = static_cast<double>(col) - colF;
                const double dy = static_cast<double>(row) - rowF;
                const double distance = dx * dx + dy * dy;
                if (!found || distance < bestDistance) {
                    found = true;
                    bestDistance = distance;
                    bestRaw = raw;
                }
            }
        }
        if (found) {
            out = bestRaw;
            return true;
        }
    }
    return false;
}

const PolarGeometry& geometryFor(const ProductSpec& spec, const Options& options) {
    return isPrecipSpec(spec) ? options.precipGeometry
                              : options.reflectivityGeometry;
}

RadarFrame resampleToPolar(const GribData& data, const GribData* reflectivityData,
                            const Options& options,
                            const ProductSpec& spec, uint32_t& validCount) {
    const bool precip = isPrecipSpec(spec);
    const PolarGeometry& geometry = geometryFor(spec, options);

    RadarFrame frame;
    frame.station_id = kStation;
    frame.product_code = spec.productCode;
    frame.timestamp = data.timestamp;
    frame.elevation = 0.0f;
    frame.storage_bits = 8;
    frame.ray_count = geometry.rayCount;
    frame.gate_count = geometry.gateCount;
    frame.gate_spacing = static_cast<float>(geometry.gateSpacingKm);
    frame.first_gate_dist = 0.0f;
    frame.qmin = spec.qmin;
    frame.qmax = spec.qmax;

    const uint32_t total = static_cast<uint32_t>(geometry.rayCount) *
                           static_cast<uint32_t>(geometry.gateCount);
    frame.data.assign(total, 1);
    validCount = 0;

    const double latSign = data.grid.latLast >= data.grid.latFirst ? 1.0 : -1.0;
    const double lonSign = data.grid.lonLast >= data.grid.lonFirst ? 1.0 : -1.0;
    const bool shiftLon = std::min(data.grid.lonFirst, data.grid.lonLast) > 180.0;

    for (uint32_t ray = 0; ray < geometry.rayCount; ++ray) {
        const double bearing = static_cast<double>(ray) * 360.0 / geometry.rayCount;
        for (uint32_t gate = 0; gate < geometry.gateCount; ++gate) {
            const double distanceKm = static_cast<double>(gate) * geometry.gateSpacingKm;
            if (distanceKm > geometry.radiusKm) continue;

            double targetLat = 0.0;
            double targetLon = 0.0;
            destinationPoint(options.centerLat, options.centerLon, bearing,
                             distanceKm, targetLat, targetLon);
            double sourceLon = targetLon;
            if (shiftLon && sourceLon < 0.0) sourceLon += 360.0;

            const double colF = (sourceLon - data.grid.lonFirst) /
                                (lonSign * data.grid.di);
            const double rowF = (targetLat - data.grid.latFirst) /
                                (latSign * data.grid.dj);
            if (colF < -2.0 || rowF < -2.0 ||
                colF >= data.grid.ni + 2.0 || rowF >= data.grid.nj + 2.0) {
                continue;
            }

            uint16_t value = 1;
            if (precip) {
                double precipRaw = 0.0;
                if (!findNearestRaw(data, colF, rowF,
                                    [](double raw) {
                                        return precipType(raw) != kPrecipTypeEmpty;
                                    },
                                    precipRaw)) {
                    continue;
                }
                double dbz = 0.0;
                if (!reflectivityData ||
                    !findNearestRaw(*reflectivityData, colF, rowF,
                                    reflectivityPixelValid, dbz)) {
                    continue;
                }
                value = precipType(precipRaw);
            } else {
                double dbz = 0.0;
                if (!findNearestRaw(data, colF, rowF, reflectivityValid, dbz)) continue;
                value = quantizeReflectivity(dbz);
            }

            if (value > 1) {
                frame.data[static_cast<size_t>(ray) * geometry.gateCount + gate] = value;
                ++validCount;
            }
        }
    }
    return frame;
}

struct OutputGrid {
    uint16_t nlat = 0;
    uint16_t nlon = 0;
    double latMax = 0.0;
    double lonWest = 0.0;  // kept in the GRIB's 0..360 longitude space
    double stepDeg = 0.0;
};

OutputGrid outputGridFor(const GribData& data, double stepDeg) {
    OutputGrid grid;
    grid.stepDeg = stepDeg;
    grid.latMax = data.grid.latFirst;
    grid.lonWest = data.grid.lonFirst;

    const double latSpan = data.grid.latFirst - data.grid.latLast;
    const double lonSpan = data.grid.lonLast - data.grid.lonFirst;
    const long nlat = static_cast<long>(std::ceil(latSpan / stepDeg)) + 1;
    const long nlon = static_cast<long>(std::ceil(lonSpan / stepDeg)) + 1;
    if (nlat < 2 || nlon < 2 || nlat > 65535 || nlon > 65535) {
        logError("Computed Cartesian grid is invalid: " + std::to_string(nlon) + "x" +
                 std::to_string(nlat));
        return grid;
    }
    grid.nlat = static_cast<uint16_t>(nlat);
    grid.nlon = static_cast<uint16_t>(nlon);
    return grid;
}

// Downsample the real MRMS grid into an east/down Cartesian RDA frame. The
// origin is the northwest cell; rows run south and columns run east, matching
// the GRIB scanning mode and the existing "f":"g" RDA grid format.
ModelFrame downsampleToGrid(const GribData& data, const GribData* reflectivityData,
                            const Options& options, const ProductSpec& spec,
                            uint32_t& validCount) {
    const bool precip = isPrecipSpec(spec);
    const bool fullGrid = isFullPrecipSpec(spec);
    const OutputGrid grid = outputGridFor(data, options.gridStepDeg);

    ModelFrame frame;
    frame.station_id = kStation;
    frame.product_code = spec.productCode;
    frame.product_name = spec.metadataProduct;
    frame.timestamp = data.timestamp;
    frame.center_lat = static_cast<float>(options.centerLat);
    frame.center_lon = static_cast<float>(options.centerLon);
    frame.nlat = grid.nlat;
    frame.nlon = grid.nlon;
    frame.lat_spacing = static_cast<float>(grid.stepDeg);
    frame.lon_spacing = static_cast<float>(grid.stepDeg);
    frame.lat_max = static_cast<float>(grid.latMax);
    frame.lat_min = static_cast<float>(grid.latMax -
                                      (static_cast<double>(grid.nlat) - 1.0) * grid.stepDeg);
    frame.lon_min = static_cast<float>(normalizeLon(grid.lonWest));
    frame.lon_max = static_cast<float>(normalizeLon(
        grid.lonWest + (static_cast<double>(grid.nlon) - 1.0) * grid.stepDeg));
    frame.level_mb = 0.0f;
    frame.qmin = spec.qmin;
    frame.qmax = spec.qmax;
    frame.storage_bits = 8;

    const uint32_t total = static_cast<uint32_t>(grid.nlat) *
                           static_cast<uint32_t>(grid.nlon);
    frame.data.assign(total, 1);
    validCount = 0;

    for (uint32_t row = 0; row < grid.nlat; ++row) {
        const double targetLat = grid.latMax - static_cast<double>(row) * grid.stepDeg;
        const long srcRow = static_cast<long>(
            std::lround((grid.latMax - targetLat) / data.grid.dj));
        if (srcRow < 0 || srcRow >= data.grid.nj) continue;

        for (uint32_t col = 0; col < grid.nlon; ++col) {
            const double targetLon = grid.lonWest + static_cast<double>(col) * grid.stepDeg;
            const long srcCol = static_cast<long>(
                std::lround((targetLon - grid.lonWest) / data.grid.di));
            if (srcCol < 0 || srcCol >= data.grid.ni) continue;

            const size_t srcIndex = static_cast<size_t>(srcRow) *
                                    static_cast<size_t>(data.grid.ni) +
                                    static_cast<size_t>(srcCol);
            uint16_t value = 1;
            bool outputReflectivityVisible = true;
            if (precip) {
                // The published MRMS type must line up with the reflectivity
                // cell the renderer actually draws at this same 0.02-degree
                // output location. The internal full grid deliberately skips
                // both the national reflectivity mask and the MRMS footprint;
                // the single-site sampler applies the local reflectivity gate.
                if (!fullGrid) {
                    outputReflectivityVisible = false;
                    if (reflectivityData &&
                        static_cast<size_t>(srcRow) < static_cast<size_t>(reflectivityData->grid.nj) &&
                        static_cast<size_t>(srcCol) < static_cast<size_t>(reflectivityData->grid.ni)) {
                        const size_t reflIndex =
                            static_cast<size_t>(srcRow) *
                                static_cast<size_t>(reflectivityData->grid.ni) +
                            static_cast<size_t>(srcCol);
                        outputReflectivityVisible =
                            reflectivityPixelValid(reflectivityData->values[reflIndex]);
                    }
                    if (!outputReflectivityVisible) continue;
                }

                // Authoritative HRRR gets a real-class vote over the exact
                // native cells collapsed into this output cell. A single real
                // HRRR snow vote wins, because in fence zones that lone native
                // cell is often the correct one and the surrounding rain votes
                // are the wrong ones. At the fixed 0.02-degree output the vote
                // covers only those collapsed native cells; no class IDs are
                // averaged and every candidate is still reflectivity-masked.
                const bool authoritativeBlockVote =
                    (consensusEnabled() || hrrrOnlyEnabled()) &&
                    hrrrAuthoritativeEnabled() &&
                    hrrrAuthoritativeSnowBlockMin() > 0;
                const long nativePerOutput =
                    data.grid.di > 0.0
                        ? std::max(
                              1L, static_cast<long>(std::lround(
                                      options.gridStepDeg / data.grid.di)))
                        : 1L;
                if (fullGrid) {
                    // The internal grid contains already-resolved type IDs and
                    // must not pass through the published product's native-downsample
                    // recovery or reflectivity gates; the local station gate is
                    // applied later by the single-site sampler.
                    const uint16_t type = precipType(data.values[srcIndex]);
                    if (type == kPrecipTypeEmpty) continue;
                    value = type;
                } else if (authoritativeBlockVote) {
                    const int snowMin =
                        nativePerOutput <= 1
                            ? 1
                            : hrrrAuthoritativeSnowBlockMin();
                    std::array<uint16_t, 6> classVotes{};
                    for (long dr = 0; dr < nativePerOutput; ++dr) {
                        for (long dc = 0; dc < nativePerOutput; ++dc) {
                            const long nativeRow = srcRow + dr;
                            const long nativeCol = srcCol + dc;
                            if (nativeRow < 0 || nativeCol < 0 ||
                                nativeRow >= data.grid.nj ||
                                nativeCol >= data.grid.ni) {
                                continue;
                            }
                            const uint16_t nativeType = precipType(
                                data.values[static_cast<size_t>(nativeRow) *
                                                static_cast<size_t>(data.grid.ni) +
                                            static_cast<size_t>(nativeCol)]);
                            if (nativeType > kPrecipTypeEmpty &&
                                nativeType < classVotes.size()) {
                                ++classVotes[nativeType];
                            }
                        }
                    }
                    uint16_t chosen = kPrecipTypeEmpty;
                    if (classVotes[kPrecipTypeSnow] >=
                        static_cast<uint16_t>(snowMin)) {
                        chosen = kPrecipTypeSnow;
                    } else {
                        int bestVotes = 0;
                        for (uint8_t type : {kPrecipTypeFreezingRain,
                                             kPrecipTypeSleet,
                                             kPrecipTypeRain}) {
                            if (classVotes[type] > bestVotes) {
                                bestVotes = classVotes[type];
                                chosen = type;
                            }
                        }
                    }
                    if (chosen == kPrecipTypeEmpty) continue;
                    value = chosen;
                } else if (!fullGrid && precipSnowRecoveryEnabled()) {
                    // Recover HRRR-corrected snow that would otherwise be
                    // discarded by the 0.01 -> 0.02 downsample. Recovery must
                    // not overwrite a native 2x2 block that already contains a
                    // competing real class (rain/sleet/freezing rain): that is
                    // what produced isolated snow cells beside rain. Every
                    // candidate is still masked by its own collocated MRMS
                    // reflectivity; no class is averaged or synthesized.
                    uint16_t chosen = kPrecipTypeEmpty;
                    const uint16_t topType = precipType(data.values[srcIndex]);
                    if (topType != kPrecipTypeEmpty && reflectivityData &&
                        static_cast<size_t>(srcRow) < static_cast<size_t>(reflectivityData->grid.nj) &&
                        static_cast<size_t>(srcCol) < static_cast<size_t>(reflectivityData->grid.ni)) {
                        const size_t reflIndex =
                            static_cast<size_t>(srcRow) *
                                static_cast<size_t>(reflectivityData->grid.ni) +
                            static_cast<size_t>(srcCol);
                        if (reflectivityPixelValid(reflectivityData->values[reflIndex])) {
                            chosen = topType;
                        }
                    }
                    if (chosen != kPrecipTypeSnow &&
                        chosen != kPrecipTypeSleet &&
                        chosen != kPrecipTypeFreezingRain) {
                        bool nativeBlockHasCompetingPrecip = false;
                        for (int br = 0; br < 2 && !nativeBlockHasCompetingPrecip; ++br) {
                            for (int bc = 0; bc < 2; ++bc) {
                                const long nativeRow = srcRow + br;
                                const long nativeCol = srcCol + bc;
                                if (nativeRow < 0 || nativeCol < 0 ||
                                    nativeRow >= data.grid.nj ||
                                    nativeCol >= data.grid.ni) {
                                    continue;
                                }
                                const uint16_t nativeType = precipType(data.values[
                                    static_cast<size_t>(nativeRow) *
                                        static_cast<size_t>(data.grid.ni) +
                                    static_cast<size_t>(nativeCol)]);
                                if (nativeType != kPrecipTypeEmpty &&
                                    nativeType != kPrecipTypeSnow) {
                                    nativeBlockHasCompetingPrecip = true;
                                    break;
                                }
                            }
                        }
                        if (!nativeBlockHasCompetingPrecip) {
                            for (int dr = 0; dr < 2 && chosen != kPrecipTypeSnow; ++dr) {
                                for (int dc = 0; dc < 2; ++dc) {
                                    if (dr == 0 && dc == 0) continue;
                                    const long nativeRow = srcRow + dr;
                                    const long nativeCol = srcCol + dc;
                                    if (nativeRow < 0 || nativeCol < 0 ||
                                        nativeRow >= data.grid.nj ||
                                        nativeCol >= data.grid.ni ||
                                        data.values[static_cast<size_t>(nativeRow) *
                                                        static_cast<size_t>(data.grid.ni) +
                                                    static_cast<size_t>(nativeCol)] !=
                                            kRawHrrrSnow) {
                                        continue;
                                    }
                                    if (!reflectivityData ||
                                        static_cast<size_t>(nativeRow) >=
                                            static_cast<size_t>(reflectivityData->grid.nj) ||
                                        static_cast<size_t>(nativeCol) >=
                                            static_cast<size_t>(reflectivityData->grid.ni)) {
                                        continue;
                                    }
                                    const size_t reflIndex =
                                        static_cast<size_t>(nativeRow) *
                                            static_cast<size_t>(reflectivityData->grid.ni) +
                                        static_cast<size_t>(nativeCol);
                                    if (reflectivityPixelValid(
                                            reflectivityData->values[reflIndex])) {
                                        chosen = kPrecipTypeSnow;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (chosen == kPrecipTypeEmpty) continue;
                    value = chosen;
                } else {
                    const uint16_t type = precipType(data.values[srcIndex]);
                    if (type == kPrecipTypeEmpty) continue;
                    if (!reflectivityData ||
                        static_cast<size_t>(srcRow) >= static_cast<size_t>(reflectivityData->grid.nj) ||
                        static_cast<size_t>(srcCol) >= static_cast<size_t>(reflectivityData->grid.ni)) {
                        continue;
                    }
                    const size_t reflIndex = static_cast<size_t>(srcRow) *
                                             static_cast<size_t>(reflectivityData->grid.ni) +
                                             static_cast<size_t>(srcCol);
                    const double dbz = reflectivityData->values[reflIndex];
                    if (!reflectivityPixelValid(dbz)) continue;
                    value = type;
                }
            } else {
                if (!reflectivityValid(data.values[srcIndex])) continue;
                value = quantizeReflectivity(data.values[srcIndex]);
            }

            if (value > 1) {
                frame.data[static_cast<size_t>(row) * grid.nlon + col] = value;
                ++validCount;
            }
        }
    }

    return frame;
}

bool ensureDir(const fs::path& path) {
    std::error_code ec;
    fs::create_directories(path, ec);
    if (ec && !fs::exists(path)) {
        logError("Failed to create directory " + path.string() + ": " + ec.message());
        return false;
    }
    return true;
}

bool ensureSymlink(const fs::path& root, const char* product) {
    const fs::path linkPath = root / kStation / product;
    const fs::path target = fs::path("mrms") / product;
    std::error_code ec;
    if (fs::is_symlink(linkPath, ec)) {
        if (fs::read_symlink(linkPath, ec) == target) return true;
        fs::remove(linkPath, ec);
        if (ec) {
            logError("Failed to replace stale symlink " + linkPath.string() + ": " +
                     ec.message());
            return false;
        }
    } else if (fs::exists(linkPath, ec)) {
        logError("Refusing to replace non-symlink path " + linkPath.string());
        return false;
    }
    fs::create_symlink(target, linkPath, ec);
    if (ec) {
        logError("Failed to create symlink " + linkPath.string() + ": " + ec.message());
        return false;
    }
    return true;
}

bool openIndexDb(const fs::path& dataDir, sqlite3*& db) {
    const std::string path = (dataDir / "index.db").string();
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
        logError("Failed to open index DB " + path + ": " + std::string(sqlite3_errmsg(db)));
        sqlite3_close(db);
        db = nullptr;
        return false;
    }
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);

    const char* create =
        "CREATE TABLE IF NOT EXISTS frames ("
        "station TEXT, product_code INTEGER, product_name TEXT, "
        "timestamp TEXT, filename TEXT, "
        "PRIMARY KEY (station, product_name, timestamp, filename));";
    char* err = nullptr;
    if (sqlite3_exec(db, create, nullptr, nullptr, &err) != SQLITE_OK) {
        logError("Failed to create frames table: " + std::string(err ? err : "unknown"));
        sqlite3_free(err);
        return false;
    }
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_station_product ON frames(station, product_name);",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_timestamp ON frames(timestamp);",
                 nullptr, nullptr, nullptr);
    return true;
}

bool insertIndexRow(sqlite3* db, const ProductSpec& spec, const std::string& timestamp) {
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT OR REPLACE INTO frames "
        "(station, product_code, product_name, timestamp, filename) "
        "VALUES (?, ?, ?, ?, '0.0.RDA');";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        logError("Failed to prepare MRMS index insert: " + std::string(sqlite3_errmsg(db)));
        return false;
    }
    sqlite3_bind_text(stmt, 1, kStation, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, spec.productCode);
    sqlite3_bind_text(stmt, 3, spec.id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, timestamp.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        logError("Failed to insert MRMS index row: " + std::string(sqlite3_errmsg(db)));
        return false;
    }
    return true;
}

bool cleanupMrms(const Options& options, sqlite3* db) {
    size_t removed = 0;
    for (const ProductSpec* spec :
         {&kReflectivitySpec, &kPrecipSpec, &kPrecipFullSpec}) {
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "SELECT timestamp FROM frames "
            "WHERE station = ? AND product_name = ? "
            "ORDER BY timestamp DESC LIMIT -1 OFFSET ?;";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            logError("Failed to prepare MRMS cleanup query: " + std::string(sqlite3_errmsg(db)));
            return false;
        }
        sqlite3_bind_text(stmt, 1, kStation, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, spec->id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 3, options.maxFrames);

        std::vector<std::string> stale;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(stmt, 0);
            if (text) stale.emplace_back(reinterpret_cast<const char*>(text));
        }
        sqlite3_finalize(stmt);

        for (const auto& timestamp : stale) {
            const fs::path dir = options.dataDir / kStation / "mrms" / spec->id / timestamp;
            std::error_code ec;
            fs::remove_all(dir, ec);
            if (ec) logError("Cleanup failed for " + dir.string() + ": " + ec.message());

            sqlite3_stmt* del = nullptr;
            const char* deleteSql =
                "DELETE FROM frames WHERE station = ? AND product_name = ? AND timestamp = ?;";
            if (sqlite3_prepare_v2(db, deleteSql, -1, &del, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(del, 1, kStation, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(del, 2, spec->id, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(del, 3, timestamp.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(del);
                sqlite3_finalize(del);
                ++removed;
            }
        }
    }
    if (removed > 0) {
        logInfo("Cleaned " + std::to_string(removed) + " stale MRMS frame(s)");
    }
    return true;
}

bool validateRda(const fs::path& path, const ProductSpec& spec,
                 const std::string& timestamp, uint32_t expectedValid) {
    RadarFrame frame;
    if (!RdaReader::Read(path.string(), frame)) {
        logError("RdaReader failed for " + path.string());
        return false;
    }
    uint32_t count = 0;
    uint16_t minValue = std::numeric_limits<uint16_t>::max();
    uint16_t maxValue = 0;
    for (uint16_t value : frame.data) {
        if (value > 1) {
            ++count;
            minValue = std::min(minValue, value);
            maxValue = std::max(maxValue, value);
        }
    }
    const bool ok = frame.station_id == kStation &&
                    frame.product_name == spec.metadataProduct &&
                    frame.timestamp == timestamp &&
                    frame.ray_count > 0 && frame.gate_count > 0 &&
                    count > 0 && count == expectedValid;
    logInfo(std::string(ok ? "VALID " : "INVALID ") + path.string() +
            " station=" + frame.station_id +
            " product=" + frame.product_name +
            " timestamp=" + frame.timestamp +
            " rays=" + std::to_string(frame.ray_count) +
            " gates=" + std::to_string(frame.gate_count) +
            " gs=" + std::to_string(frame.gate_spacing) +
            " fg=" + std::to_string(frame.first_gate_dist) +
            " bits=" + std::to_string(frame.storage_bits) +
            " qmin=" + std::to_string(frame.qmin) +
            " qmax=" + std::to_string(frame.qmax) +
            " valid=" + std::to_string(count) +
            " raw=" + std::to_string(minValue) + ".." + std::to_string(maxValue));
    return ok;
}

bool validateGridRda(const fs::path& path, const ProductSpec& spec,
                     const std::string& timestamp, uint32_t expectedValid,
                     double expectedStepDeg) {
    ModelFrame frame;
    if (!RdaReader::Read(path.string(), frame)) {
        logError("RdaReader failed for grid " + path.string());
        return false;
    }
    uint32_t count = 0;
    uint16_t minValue = std::numeric_limits<uint16_t>::max();
    uint16_t maxValue = 0;
    for (uint16_t value : frame.data) {
        if (value > 1) {
            ++count;
            minValue = std::min(minValue, value);
            maxValue = std::max(maxValue, value);
        }
    }
    const bool ok = frame.station_id == kStation &&
                    frame.product_name == spec.metadataProduct &&
                    frame.timestamp == timestamp &&
                    frame.nlat > 0 && frame.nlon > 0 &&
                    std::abs(frame.lat_spacing - expectedStepDeg) < 0.0001 &&
                    std::abs(frame.lon_spacing - expectedStepDeg) < 0.0001 &&
                    count > 0 && count == expectedValid;
    logInfo(std::string(ok ? "VALID GRID " : "INVALID GRID ") + path.string() +
            " station=" + frame.station_id +
            " product=" + frame.product_name +
            " timestamp=" + frame.timestamp +
            " grid=" + std::to_string(frame.nlon) + "x" + std::to_string(frame.nlat) +
            " step=" + std::to_string(frame.lon_spacing) +
            " origin=" + std::to_string(frame.lat_max) + "," +
            std::to_string(frame.lon_min) +
            " bits=" + std::to_string(frame.storage_bits) +
            " qmin=" + std::to_string(frame.qmin) +
            " qmax=" + std::to_string(frame.qmax) +
            " valid=" + std::to_string(count) +
            " raw=" + std::to_string(minValue) + ".." + std::to_string(maxValue));
    return ok;
}

bool fetchProduct(const ProductSpec& spec, GribData& data) {
    std::string grib;
    if (!fetchMrmsFromS3(spec.s3Product, grib)) {
        if (noaaS3()) logInfo(std::string("MRMS ") + spec.s3Product +
                              " unavailable on S3; using NCEP");
        if (!fetchCompressedUrl(spec.url, grib)) return false;
    }
    return decodeGrib(grib, data);
}

// Older MRMS frames used a coarser geometry and a packed
// category*16+intensity precipitation encoding. The overlay now carries type
// IDs only (1..5), so any larger value is stale even if the geometry matches.
bool usesTypeOnlyPrecipEncoding(const std::vector<uint16_t>& data) {
    for (uint16_t value : data) {
        if (value > kPrecipTypeFreezingRain) return false;
    }
    return true;
}

// Remove only that product's frames when the on-disk geometry or encoding no
// longer matches, so the UI never mixes old and new values on one timeline.
bool purgeIncompatibleFrames(const Options& options, sqlite3* db,
                             const ProductSpec& spec) {
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT timestamp, filename FROM frames "
        "WHERE station = ? AND product_name = ? "
        "ORDER BY timestamp DESC LIMIT 1;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        logError("Failed to prepare MRMS migration query: " + std::string(sqlite3_errmsg(db)));
        return false;
    }
    sqlite3_bind_text(stmt, 1, kStation, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, spec.id, -1, SQLITE_TRANSIENT);

    std::string timestamp;
    std::string filename;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* ts = sqlite3_column_text(stmt, 0);
        const unsigned char* fn = sqlite3_column_text(stmt, 1);
        if (ts) timestamp = reinterpret_cast<const char*>(ts);
        if (fn) filename = reinterpret_cast<const char*>(fn);
    }
    sqlite3_finalize(stmt);
    if (timestamp.empty()) return true;

    const fs::path framePath = options.dataDir / kStation / "mrms" / spec.id /
                               timestamp / filename;
    const bool precip = isPrecipSpec(spec);
    bool compatible = false;
    if (options.useGrid) {
        ModelFrame frame;
        compatible = RdaReader::Read(framePath.string(), frame) &&
                     frame.product_name == spec.metadataProduct &&
                     frame.nlat > 0 && frame.nlon > 0 &&
                     std::abs(frame.lat_spacing - options.gridStepDeg) < 0.0001 &&
                     std::abs(frame.lon_spacing - options.gridStepDeg) < 0.0001 &&
                     (!precip || usesTypeOnlyPrecipEncoding(frame.data));
    } else {
        RadarFrame frame;
        const PolarGeometry& geometry = geometryFor(spec, options);
        compatible = RdaReader::Read(framePath.string(), frame) &&
                     frame.product_name == spec.metadataProduct &&
                     frame.ray_count == geometry.rayCount &&
                     frame.gate_count == geometry.gateCount &&
                     std::abs(frame.gate_spacing - geometry.gateSpacingKm) < 0.01 &&
                     (!precip || usesTypeOnlyPrecipEncoding(frame.data));
    }
    if (compatible) return true;

    logInfo(std::string("MRMS ") + spec.id +
            " frames use an older format/geometry; purging " + spec.id);
    const fs::path productDir = options.dataDir / kStation / "mrms" / spec.id;
    std::error_code ec;
    fs::remove_all(productDir, ec);
    if (ec) {
        logError("Failed to purge " + productDir.string() + ": " + ec.message());
        return false;
    }

    sqlite3_stmt* del = nullptr;
    const char* deleteSql = "DELETE FROM frames WHERE station = ? AND product_name = ?;";
    if (sqlite3_prepare_v2(db, deleteSql, -1, &del, nullptr) != SQLITE_OK) {
        logError("Failed to prepare MRMS migration delete: " + std::string(sqlite3_errmsg(db)));
        return false;
    }
    sqlite3_bind_text(del, 1, kStation, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(del, 2, spec.id, -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(del);
    sqlite3_finalize(del);
    return rc == SQLITE_DONE;
}

bool processProduct(const Options& options, sqlite3* db, const ProductSpec& spec,
                    const GribData& data, const GribData* reflectivityData,
                    const std::string* outputTimestampOverride = nullptr) {
    uint32_t validCount = 0;
    bool writeOk = false;

    // The precipitation overlay is masked by a specific reflectivity frame.
    // Publish it under that frame's timestamp so the app can find the exact
    // collocated reflectivity data for color and the HUD's dBZ readout.
    const std::string& outputTimestamp = outputTimestampOverride
                                             ? *outputTimestampOverride
                                             : data.timestamp;
    const fs::path dir = options.dataDir / kStation / "mrms" / spec.id / outputTimestamp;
    const fs::path finalPath = dir / "0.0.RDA";
    const fs::path tempPath = dir / "0.0.RDA.tmp";
    if (!ensureDir(dir)) return false;
    if (!ensureSymlink(options.dataDir, spec.id)) return false;

    if (options.useGrid) {
        ModelFrame frame = downsampleToGrid(data, reflectivityData, options, spec, validCount);
        if (validCount == 0) {
            logError(std::string("No valid samples produced for ") + spec.id);
            return false;
        }
        frame.timestamp = outputTimestamp;
        writeOk = RdaWriter::Write(tempPath.string(), frame);
    } else {
        RadarFrame frame = resampleToPolar(data, reflectivityData, options, spec, validCount);
        if (validCount == 0) {
            logError(std::string("No valid samples produced for ") + spec.id);
            return false;
        }
        frame.timestamp = outputTimestamp;
        writeOk = RdaWriter::Write(tempPath.string(), frame);
    }
    if (!writeOk) {
        logError("RdaWriter failed for " + finalPath.string());
        return false;
    }

    std::error_code ec;
    fs::rename(tempPath, finalPath, ec);
    if (ec) {
        logError("Failed to publish " + finalPath.string() + ": " + ec.message());
        return false;
    }

    if (!insertIndexRow(db, spec, outputTimestamp)) return false;
    if (options.validate) {
        const bool validateOk = options.useGrid
            ? validateGridRda(finalPath, spec, outputTimestamp, validCount, options.gridStepDeg)
            : validateRda(finalPath, spec, outputTimestamp, validCount);
        if (!validateOk) return false;
    }

    logInfo(std::string("Wrote ") + spec.id + " " + outputTimestamp +
            " valid=" + std::to_string(validCount) + " -> " + finalPath.string());
    return true;
}

// Publish the HRRR steering wind beside the full-domain precip-type grid, so
// the single-site fetcher can trace where precipitation seen aloft lands. Two
// 8-bit grid frames, level = round(2 * m/s) + 128 (0.5 m/s steps, +-63 m/s);
// level 1 means no data. They live in the timestamp directory and are removed
// with it.
void writeSteeringWind(const Options& options,
                       const HrrrProfile::SteeringWind& wind,
                       const std::string& timestamp) {
    if (!wind.valid || wind.u.size() != wind.v.size() || wind.u.empty()) return;
    const fs::path dir = options.dataDir / kStation / "mrms" /
                         kPrecipFullSpec.id / timestamp;
    for (int component = 0; component < 2; ++component) {
        const std::vector<float>& values = component == 0 ? wind.u : wind.v;
        ModelFrame frame;
        frame.station_id = kStation;
        frame.product_code = kPrecipFullSpec.productCode;
        frame.product_name = component == 0 ? "steering_wind_u" : "steering_wind_v";
        frame.timestamp = timestamp;
        frame.center_lat = static_cast<float>(options.centerLat);
        frame.center_lon = static_cast<float>(options.centerLon);
        frame.nlat = static_cast<uint16_t>(wind.nlat);
        frame.nlon = static_cast<uint16_t>(wind.nlon);
        frame.lat_spacing = static_cast<float>(wind.stepDeg);
        frame.lon_spacing = static_cast<float>(wind.stepDeg);
        frame.lat_max = static_cast<float>(wind.latMax);
        frame.lat_min = static_cast<float>(
            wind.latMax - (static_cast<double>(wind.nlat) - 1.0) * wind.stepDeg);
        frame.lon_min = static_cast<float>(normalizeLon(wind.lonWest));
        frame.lon_max = static_cast<float>(normalizeLon(
            wind.lonWest + (static_cast<double>(wind.nlon) - 1.0) * wind.stepDeg));
        frame.level_mb = 775.0f;
        frame.qmin = -64.0f;
        frame.qmax = 63.5f;
        frame.storage_bits = 8;
        frame.data.assign(values.size(), 1);
        for (size_t i = 0; i < values.size(); ++i) {
            if (!std::isfinite(values[i])) continue;
            frame.data[i] = static_cast<uint16_t>(std::clamp(
                std::lround(values[i] * 2.0f) + 128L, 2L, 255L));
        }
        const fs::path finalPath =
            dir / (component == 0 ? "steering_u.wind" : "steering_v.wind");
        const fs::path tempPath = fs::path(finalPath.string() + ".tmp");
        if (!RdaWriter::Write(tempPath.string(), frame)) {
            logError("Failed to write steering wind " + finalPath.string());
            return;
        }
        std::error_code ec;
        fs::rename(tempPath, finalPath, ec);
        if (ec) {
            logError("Failed to publish steering wind " + finalPath.string());
            return;
        }
    }
    logInfo("Wrote steering wind " + timestamp + " " +
            std::to_string(wind.nlon) + "x" + std::to_string(wind.nlat));
}

bool runCycle(const Options& options, sqlite3* db) {
    if (!ensureDir(options.dataDir)) return false;
    if (!ensureDir(options.dataDir / kStation / "mrms")) return false;
    if (!openIndexDb(options.dataDir, db)) return false;
    if (!purgeIncompatibleFrames(options, db, kReflectivitySpec)) return false;
    if (!purgeIncompatibleFrames(options, db, kPrecipSpec)) return false;
    if (!purgeIncompatibleFrames(options, db, kPrecipFullSpec)) return false;

    GribData reflectivityData;
    GribData precipData;
    if (!fetchProduct(kReflectivitySpec, reflectivityData)) return false;
    if (!fetchProduct(kPrecipSpec, precipData)) return false;

    // Real HRRR CICEP/CFRZR supplies sleet/freezing rain that MRMS cannot
    // encode. HRRR is the authoritative base by default; MRMS and recent METAR
    // still cast weighted votes and fact-check contradictions. MRMS snow wins
    // where HRRR does not show snow. --hrrr-only or MRMS_HRRR_ONLY=1 keeps only
    // HRRR classes. MRMS_HRRR_AUTHORITATIVE=0 restores weighted voting, and
    // MRMS_PRECIP_CONSENSUS=0 restores the reverted HRRR-merge baseline. Every
    // result is still masked by observed reflectivity below.
    HrrrTypes hrrrTypes;
    HrrrProfile hrrrProfile;
    const bool hrrrReady =
        fetchHrrrTypes(reflectivityData.grid, reflectivityData.timestamp,
                       options.useHrrr, hrrrTypes, hrrrProfile);
    // HRRR-only always uses the same consensus path, even if an older
    // MRMS_PRECIP_CONSENSUS=0 setting is still present in the environment.
    std::vector<uint8_t> fullResolved;
    bool fullConsensusReady = false;
    if (consensusEnabled() || hrrrOnlyEnabled()) {
        MetarTypeGrid metarTypes;
        const bool metarReady =
            !hrrrOnlyEnabled() &&
            fetchMetarTypes(reflectivityData.grid, reflectivityData.timestamp,
                            hrrrReady ? &hrrrTypes.terrainM : nullptr,
                            metarTypes);
        fullConsensusReady = buildConsensusPrecipTypes(
            precipData, hrrrReady ? &hrrrTypes : nullptr,
            hrrrReady ? &hrrrProfile : nullptr,
            metarReady ? &metarTypes : nullptr, &fullResolved);
        if (!fullConsensusReady) {
            logError("Precip consensus failed; restoring gated HRRR baseline");
            if (hrrrReady) {
                uint32_t hrrrAdded = 0;
                uint32_t hrrrOverridden = 0;
                uint32_t hrrrGated = 0;
                mergeHrrrTypes(precipData, hrrrTypes, hrrrProfile, hrrrAdded,
                               hrrrOverridden, hrrrGated);
            }
        }
    } else if (hrrrReady) {
        uint32_t hrrrAdded = 0;
        uint32_t hrrrOverridden = 0;
        uint32_t hrrrGated = 0;
        if (!mergeHrrrTypes(precipData, hrrrTypes, hrrrProfile, hrrrAdded,
                            hrrrOverridden, hrrrGated)) {
            logError("HRRR merge failed; continuing with MRMS-only types");
        }
    }

    bool ok = true;
    ok = processProduct(options, db, kReflectivitySpec, reflectivityData, nullptr) && ok;
    ok = processProduct(options, db, kPrecipSpec, precipData, &reflectivityData,
                        &reflectivityData.timestamp) && ok;

    // Write the same consensus without the MRMS footprint or national
    // reflectivity mask. The single-site fetcher samples this grid onto each
    // station's polar gates and applies that station's local reflectivity gate.
    if (options.useGrid && fullConsensusReady && !fullResolved.empty()) {
        GribData fullData;
        fullData.timestamp = reflectivityData.timestamp;
        fullData.grid = precipData.grid;
        fullData.values.resize(fullResolved.size());
        for (size_t i = 0; i < fullResolved.size(); ++i) {
            fullData.values[i] = static_cast<double>(fullResolved[i]);
        }
        const bool fullOk = processProduct(options, db, kPrecipFullSpec,
                                           fullData, nullptr,
                                           &reflectivityData.timestamp);
        ok = fullOk && ok;
        if (fullOk) {
            writeSteeringWind(options, hrrrProfile.wind,
                              reflectivityData.timestamp);
        }
    }

    if (ok) cleanupMrms(options, db);
    return ok;
}

}  // namespace

int run(int argc, char** argv) {
    Options options;
    if (!parseOptions(argc, argv, options)) {
        return argc > 1 && std::strcmp(argv[1], "--help") == 0 ? 0 : 1;
    }

    std::string ownerError;
    if (!sci::core::claim_data_root(options.dataDir, "mrms", &ownerError)) {
        logError("Refusing to start: " + ownerError);
        return 1;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        logError("curl_global_init failed");
        return 1;
    }

    // MRMS and HRRR objects come from the public NOAA buckets through the
    // shared sci::aws code; NCEP/NOMADS HTTPS (curl) is the fallback and the
    // only source for the HRRR surface subset and METARs.
    sci::aws::SdkGuard awsSdk;
    struct S3ClientReset {
        ~S3ClientReset() { g_s3.reset(); }  // before awsSdk shuts the SDK down
    } s3ClientReset;
    g_s3 = sci::aws::make_public_s3_client();

    const bool verbose = mrmsEnv("MRMS_VERBOSE") != nullptr;
    (void)verbose;

    std::string geometryInfo;
    if (options.useGrid) {
        geometryInfo = " grid-step=" + std::to_string(options.gridStepDeg) + "deg" +
                       " (Cartesian east/down)";
    } else {
        const PolarGeometry& reflGeom = options.reflectivityGeometry;
        const PolarGeometry& precipGeom = options.precipGeometry;
        geometryInfo = " reflectivity=" + std::to_string(reflGeom.rayCount) + "x" +
                       std::to_string(reflGeom.gateCount) + " @" +
                       std::to_string(reflGeom.gateSpacingKm) + "km" +
                       " precip=" + std::to_string(precipGeom.rayCount) + "x" +
                       std::to_string(precipGeom.gateCount) + " @" +
                       std::to_string(precipGeom.gateSpacingKm) + "km" +
                       " (polar)";
    }
    const bool hrrrEffective =
        options.useHrrr && mrmsEnv("MRMS_SKIP_HRRR") == nullptr;
    const char* snowCorrectionEnv = mrmsEnv("MRMS_HRRR_SNOW_CORRECTION");
    const bool snowCorrection = snowCorrectionEnv == nullptr ||
                                (std::strcmp(snowCorrectionEnv, "0") != 0 &&
                                 std::strcmp(snowCorrectionEnv, "off") != 0 &&
                                 std::strcmp(snowCorrectionEnv, "OFF") != 0);
    const bool snowFillAB =
        mrmsEnv("MRMS_HRRR_RAIN_SNOW_FILL") != nullptr ||
        mrmsEnv("MRMS_HRRR_SNOW_FILL") != nullptr;
    logInfo("MRMS processor starting data-dir=" + options.dataDir.string() + " (" +
            sci::core::data_dir_source(options.dataDirFromCli ? options.dataDir.string() : "") + ")" +
            " center=" + std::to_string(options.centerLat) + "," +
            std::to_string(options.centerLon) + geometryInfo +
            " hrrr-gated-profile=" + (hrrrEffective ? "on" : "off") +
            " hrrr-frozen-phase=" + (hrrrEffective ? "wet-bulb" : "off") +
            " hrrr-snow-correction=" +
            (hrrrEffective && snowCorrection && !snowFillAB ? "on" : "off") +
            " precip-consensus=" +
            (consensusEnabled() || hrrrOnlyEnabled() ? "on" : "off") +
            " hrrr-authoritative=" +
            (hrrrAuthoritativeEnabled() ? "on" : "off") +
            " hrrr-only=" + (hrrrOnlyEnabled() ? "on" : "off") +
            " consensus-weights=mrms/" + std::to_string(kMrmsVoteWeight) +
            " hrrr/" + std::to_string(kHrrrVoteWeight) +
            " metar/" + std::to_string(kMetarVoteWeight) +
            " metar-max-age-min=" +
            std::to_string(kMetarMaxValidityOffsetMinutes) +
            " metar-elevation-match-m=" +
            std::to_string(metarElevationMatchMaxM()) +
            " metar-factcheck-radius-cells=" +
            std::to_string(metarFactCheckMaxCells()) +
            " hrrr-auth-snow-block-min=" +
            std::to_string(hrrrAuthoritativeSnowBlockMin()) +
            " hrrr-auth-coverage-cells=" +
            std::to_string(hrrrAuthoritativeCoverageCells()) +
            " snow-downsample-recovery=" +
            (precipSnowRecoveryEnabled() ? "on" : "off") +
            (mrmsEnv("MRMS_SKIP_HRRR") != nullptr ? " (MRMS_SKIP_HRRR)" : "") +
            (mrmsEnv("MRMS_SKIP_METAR") != nullptr ? " (MRMS_SKIP_METAR)" : ""));

    int result = 0;
    if (options.once) {
        sqlite3* db = nullptr;
        result = runCycle(options, db) ? 0 : 1;
        if (db) sqlite3_close(db);
    } else {
        logInfo("Running continuously with " + std::to_string(options.intervalSeconds) +
                "s interval (Ctrl+C to stop)");
        while (true) {
            sqlite3* db = nullptr;
            if (!runCycle(options, db)) logError("MRMS cycle failed; will retry");
            if (db) sqlite3_close(db);
            std::this_thread::sleep_for(std::chrono::seconds(options.intervalSeconds));
        }
    }

    curl_global_cleanup();
    logInfo(result == 0 ? "MRMS processor finished successfully"
                        : "MRMS processor finished with errors");
    return result;
}

}  // namespace sci::mrms
