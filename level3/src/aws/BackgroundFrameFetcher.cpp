#include "sci/l3/BackgroundFrameFetcher.h"
#include "sci/core/Env.h"
#include "sci/l3/LevelIII_Parser.h"
#include "sci/l3/FrameStorageManager.h"
#include "sci/l3/ProductDatabase.h"
#include "sci/l3/BufferPool.h"
#include "sci/l3/RdaReader.h"
#include "sci/l3/RdaWriter.h"
#include <aws/s3/S3Client.h>
#include <aws/s3/model/ListObjectsV2Request.h>
#include <aws/s3/model/GetObjectRequest.h>
#include <aws/sqs/model/ReceiveMessageRequest.h>
#include <aws/sqs/model/DeleteMessageRequest.h>
#include <aws/core/auth/AWSCredentialsProvider.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/utils/StringUtils.h>
#include <iomanip>
#include <iostream>
#include <fstream>
#include <chrono>
#include <ctime>
#include <cstdlib>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>

namespace sci::l3 {

static const char* NEXRAD_LEVEL3_BUCKET = "unidata-nexrad-level3";

static std::string get_s3_station_id(const std::string& radarId) {
    size_t siteIdIndex = std::max<size_t>(radarId.length(), 3u) - 3u;
    return radarId.substr(siteIdIndex);
}

namespace {

// Single-site precipitation type is sampled from the full-domain consensus
// grid produced by mrms_processor. It uses the same votes as the MRMS overlay
// but has no MRMS footprint gate; the local radar reflectivity is the only
// visibility mask.
constexpr int16_t kSingleSitePrecipProductCode = 177;  // HHC category
constexpr float kSingleSitePrecipQMin = 0.0f;
constexpr float kSingleSitePrecipQMax = 255.0f;
constexpr double kSingleSiteMinVisibleDbz = -20.0;
constexpr int kSingleSiteGridMaxAgeSeconds = 15 * 60;
constexpr int kSingleSiteNearestTypeRadius = 2;
// Drift correction. Precipitation the beam samples aloft is carried downwind
// by the HRRR 850-700 mb mean wind while it falls, so each gate takes the type
// where that precipitation lands. Snow falls about 1 m/s, rain about 6 m/s.
constexpr double kSnowFallSpeedMs = 1.0;
constexpr double kRainFallSpeedMs = 6.0;
constexpr double kMaxDriftKm = 50.0;
// Only the lowest tilt carries a precipitation type: that is the sample closest
// to the ground. A station's lowest elevation is learned from what arrives,
// over a two-hour window so a VCP change is picked up.
constexpr int kLowestTiltWindowSeconds = 2 * 60 * 60;

double normalizeLonDeg(double lon) {
    while (lon < 0.0) lon += 360.0;
    while (lon >= 360.0) lon -= 360.0;
    return lon;
}

std::time_t parseCompactTimestamp(const std::string& timestamp) {
    if (timestamp.size() < 15 || timestamp[8] != '_') return 0;
    auto digits = [&](size_t offset, size_t length) -> int {
        int value = 0;
        for (size_t i = 0; i < length; ++i) {
            const size_t pos = offset + i;
            if (pos >= timestamp.size() || timestamp[pos] < '0' || timestamp[pos] > '9') {
                return -1;
            }
            value = value * 10 + (timestamp[pos] - '0');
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
        hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 59) {
        return 0;
    }
    std::tm value{};
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = hour;
    value.tm_min = minute;
    value.tm_sec = second;
    return timegm(&value);
}

void singleSiteDestination(double latDeg, double lonDeg, double bearingDeg,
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

    const double sinLat2 = sinLat1 * cosAngular +
                           cosLat1 * sinAngular * std::cos(bearing);
    const double lat2 = std::asin(std::clamp(sinLat2, -1.0, 1.0));
    const double lon2 = lon1 + std::atan2(
        std::sin(bearing) * sinAngular * cosLat1,
        cosAngular - sinLat1 * sinLat2);
    outLat = lat2 * 180.0 / M_PI;
    outLon = normalizeLonDeg(lon2 * 180.0 / M_PI);
}

std::string findPrecipGridTimestamp(const std::string& basePath,
                                    const std::string& stationTimestamp) {
    const fs::path root = fs::path(basePath) / "MRMS" / "mrms" / "precipitation_type_full";
    std::error_code ec;
    if (!fs::exists(root, ec)) return std::string();

    const fs::path exact = root / stationTimestamp / "0.0.RDA";
    if (fs::exists(exact, ec)) return stationTimestamp;

    const std::time_t target = parseCompactTimestamp(stationTimestamp);
    if (target == 0) return std::string();

    std::string best;
    double bestDelta = std::numeric_limits<double>::max();
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::string candidate = it->path().filename().string();
        const std::time_t candidateTime = parseCompactTimestamp(candidate);
        if (candidateTime == 0) continue;
        const fs::path framePath = it->path() / "0.0.RDA";
        if (!fs::exists(framePath, ec)) continue;
        const double delta = std::abs(static_cast<double>(candidateTime - target));
        if (delta < bestDelta) {
            bestDelta = delta;
            best = candidate;
        }
    }
    if (bestDelta > static_cast<double>(kSingleSiteGridMaxAgeSeconds)) {
        return std::string();
    }
    return best;
}

// The full-domain type grid plus, when mrms_processor published it, the HRRR
// steering wind beside it (two 8-bit grid frames, m/s = (level - 128) / 2,
// level 1 = no data).
struct PrecipGridEntry {
    std::shared_ptr<ModelFrame> type;
    std::shared_ptr<ModelFrame> windU;
    std::shared_ptr<ModelFrame> windV;
};

bool loadGridFrame(const fs::path& path, ModelFrame& frame) {
    return RdaReader::Read(path.string(), frame) && !frame.data.empty() &&
           frame.nlat > 0 && frame.nlon > 0 && frame.lat_spacing > 0.0f &&
           frame.lon_spacing > 0.0f &&
           frame.data.size() == static_cast<size_t>(frame.nlat) * frame.nlon;
}

struct PrecipGridCache {
    std::mutex mutex;
    std::map<std::string, PrecipGridEntry> grids;
    std::vector<std::string> order;
    static constexpr size_t kMaxEntries = 4;

    PrecipGridEntry get(const std::string& basePath,
                        const std::string& stationTimestamp) {
        const std::string gridTimestamp = findPrecipGridTimestamp(basePath, stationTimestamp);
        if (gridTimestamp.empty()) return {};
        const fs::path dir = fs::path(basePath) / "MRMS" / "mrms" /
                             "precipitation_type_full" / gridTimestamp;
        std::lock_guard<std::mutex> lock(mutex);
        auto found = grids.find(gridTimestamp);
        if (found == grids.end()) {
            auto frame = std::make_shared<ModelFrame>();
            if (!loadGridFrame(dir / "0.0.RDA", *frame)) return {};
            found = grids.emplace(gridTimestamp, PrecipGridEntry{frame, nullptr, nullptr}).first;
            order.push_back(gridTimestamp);
            if (order.size() > kMaxEntries) {
                grids.erase(order.front());
                order.erase(order.begin());
                found = grids.find(gridTimestamp);
                if (found == grids.end()) return {};
            }
        }
        // The wind is written just after the type grid; pick it up late if the
        // first lookup raced it.
        PrecipGridEntry& entry = found->second;
        if (!entry.windU || !entry.windV) {
            std::error_code ec;
            const fs::path uPath = dir / "steering_u.wind";
            const fs::path vPath = dir / "steering_v.wind";
            if (fs::exists(uPath, ec) && fs::exists(vPath, ec)) {
                auto u = std::make_shared<ModelFrame>();
                auto v = std::make_shared<ModelFrame>();
                if (loadGridFrame(uPath, *u) && loadGridFrame(vPath, *v) &&
                    u->nlat == v->nlat && u->nlon == v->nlon) {
                    entry.windU = u;
                    entry.windV = v;
                }
            }
        }
        return entry;
    }
};

struct LowestTiltTracker {
    std::mutex mutex;
    // station -> elevation in tenths of a degree -> last time seen
    std::map<std::string, std::map<long, std::time_t>> seen;

    bool isLowest(const std::string& station, float elevation) {
        const long tenth = std::lround(static_cast<double>(elevation) * 10.0);
        const std::time_t now = std::time(nullptr);
        std::lock_guard<std::mutex> lock(mutex);
        auto& tilts = seen[station];
        tilts[tenth] = now;
        for (auto it = tilts.begin(); it != tilts.end();) {
            if (now - it->second > kLowestTiltWindowSeconds) {
                it = tilts.erase(it);
            } else {
                ++it;
            }
        }
        return !tilts.empty() && tenth <= tilts.begin()->first;
    }
};

LowestTiltTracker& lowestTiltTracker() {
    static LowestTiltTracker tracker;
    return tracker;
}

struct GateGridPoint {
    float col = std::numeric_limits<float>::lowest();
    float row = std::numeric_limits<float>::lowest();
};

struct GateGridCache {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<std::vector<GateGridPoint>>> cells;
    std::vector<std::string> order;
    static constexpr size_t kMaxEntries = 16;

    static std::string keyFor(const RadarFrame& radar, const ModelFrame& grid) {
        std::ostringstream key;
        key << std::fixed << std::setprecision(6)
            << radar.station_id << "|" << radar.ray_count << "x" << radar.gate_count
            << "|gs=" << radar.gate_spacing << "|fg=" << radar.first_gate_dist
            << "|lat=" << radar.latitude << "|lon=" << radar.longitude
            << "|grid=" << grid.nlat << "x" << grid.nlon
            << "|latmax=" << grid.lat_max << "|lonmin=" << grid.lon_min
            << "|step=" << grid.lat_spacing;
        return key.str();
    }

    std::shared_ptr<std::vector<GateGridPoint>> get(const RadarFrame& radar,
                                                    const ModelFrame& grid) {
        const std::string key = keyFor(radar, grid);
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto found = cells.find(key);
            if (found != cells.end()) return found->second;
        }

        const size_t total = static_cast<size_t>(radar.ray_count) *
                             static_cast<size_t>(radar.gate_count);
        auto points = std::make_shared<std::vector<GateGridPoint>>(total);
        const double step = static_cast<double>(grid.lat_spacing);
        const double gridWest = static_cast<double>(grid.lon_min);
        const double gridNorth = static_cast<double>(grid.lat_max);
        for (uint32_t ray = 0; ray < radar.ray_count; ++ray) {
            const double bearing = static_cast<double>(ray) * 360.0 /
                                   static_cast<double>(radar.ray_count);
            for (uint32_t gate = 0; gate < radar.gate_count; ++gate) {
                const double rangeKm = static_cast<double>(radar.first_gate_dist) +
                                       static_cast<double>(gate) *
                                           static_cast<double>(radar.gate_spacing);
                double gateLat = 0.0;
                double gateLon = 0.0;
                singleSiteDestination(radar.latitude, radar.longitude, bearing,
                                      rangeKm, gateLat, gateLon);
                while (gateLon < gridWest) gateLon += 360.0;
                while (gateLon > gridWest + 360.0) gateLon -= 360.0;
                const double col = (gateLon - gridWest) / step;
                const double row = (gridNorth - gateLat) / step;
                if (col < -kSingleSiteNearestTypeRadius ||
                    row < -kSingleSiteNearestTypeRadius ||
                    col >= static_cast<double>(grid.nlon) + kSingleSiteNearestTypeRadius ||
                    row >= static_cast<double>(grid.nlat) + kSingleSiteNearestTypeRadius) {
                    continue;
                }
                GateGridPoint& point = (*points)[static_cast<size_t>(ray) *
                                                     radar.gate_count + gate];
                point.col = static_cast<float>(col);
                point.row = static_cast<float>(row);
            }
        }

        std::lock_guard<std::mutex> lock(mutex);
        cells[key] = points;
        order.push_back(key);
        if (order.size() > kMaxEntries) {
            cells.erase(order.front());
            order.erase(order.begin());
        }
        return points;
    }
};

PrecipGridCache& precipGridCache() {
    static PrecipGridCache cache;
    return cache;
}

GateGridCache& gateGridCache() {
    static GateGridCache cache;
    return cache;
}

uint16_t findNearestTypedCell(const ModelFrame& grid, const GateGridPoint& point);

// Beam height above the radar (km), standard 4/3 earth refraction.
double beamHeightKm(double rangeKm, double elevationDeg) {
    constexpr double kEffectiveEarthKm = 6371.0 * 4.0 / 3.0;
    const double el = elevationDeg * M_PI / 180.0;
    return std::sqrt(rangeKm * rangeKm + kEffectiveEarthKm * kEffectiveEarthKm +
                     2.0 * rangeKm * kEffectiveEarthKm * std::sin(el)) -
           kEffectiveEarthKm;
}

// Steering wind (m/s, earth-relative) at a type-grid point, or false.
bool steeringWindAt(const PrecipGridEntry& entry, const GateGridPoint& point,
                    double& u, double& v) {
    if (!entry.windU || !entry.windV) return false;
    const ModelFrame& grid = *entry.type;
    const ModelFrame& wu = *entry.windU;
    const double lat = static_cast<double>(grid.lat_max) -
                       static_cast<double>(point.row) * grid.lat_spacing;
    double dLon = static_cast<double>(grid.lon_min) +
                  static_cast<double>(point.col) * grid.lon_spacing -
                  static_cast<double>(wu.lon_min);
    while (dLon < -180.0) dLon += 360.0;
    while (dLon >= 180.0) dLon -= 360.0;
    const long col = std::lround(dLon / wu.lon_spacing);
    const long row = std::lround((static_cast<double>(wu.lat_max) - lat) / wu.lat_spacing);
    if (col < 0 || row < 0 || col >= wu.nlon || row >= wu.nlat) return false;
    const size_t index = static_cast<size_t>(row) * wu.nlon + static_cast<size_t>(col);
    const uint16_t lu = wu.data[index];
    const uint16_t lv = entry.windV->data[index];
    if (lu < 2 || lv < 2) return false;
    u = (static_cast<double>(lu) - 128.0) / 2.0;
    v = (static_cast<double>(lv) - 128.0) / 2.0;
    return true;
}

// Move a type-grid point by an east/north displacement in km.
GateGridPoint displacePoint(const ModelFrame& grid, const GateGridPoint& point,
                            double eastKm, double northKm) {
    const double lat = static_cast<double>(grid.lat_max) -
                       static_cast<double>(point.row) * grid.lat_spacing;
    const double kmPerDegLat = 111.32;
    const double kmPerDegLon =
        std::max(1.0, kmPerDegLat * std::cos(lat * M_PI / 180.0));
    GateGridPoint out = point;
    out.col = static_cast<float>(point.col + eastKm / kmPerDegLon / grid.lon_spacing);
    out.row = static_cast<float>(point.row - northKm / kmPerDegLat / grid.lat_spacing);
    return out;
}

uint16_t findNearestTypedCell(const ModelFrame& grid, const GateGridPoint& point) {
    if (point.col == std::numeric_limits<float>::lowest() ||
        point.row == std::numeric_limits<float>::lowest()) {
        return 1;
    }
    const long centerCol = static_cast<long>(std::lround(point.col));
    const long centerRow = static_cast<long>(std::lround(point.row));
    for (long radius = 0; radius <= kSingleSiteNearestTypeRadius; ++radius) {
        uint16_t best = 1;
        double bestDistance = std::numeric_limits<double>::max();
        for (long dr = -radius; dr <= radius; ++dr) {
            for (long dc = -radius; dc <= radius; ++dc) {
                if (radius > 0 &&
                    std::max(std::abs(dr), std::abs(dc)) != radius) {
                    continue;
                }
                const long col = centerCol + dc;
                const long row = centerRow + dr;
                if (col < 0 || row < 0 || col >= grid.nlon || row >= grid.nlat) {
                    continue;
                }
                const uint16_t type = grid.data[static_cast<size_t>(row) *
                                                    grid.nlon +
                                                static_cast<size_t>(col)];
                if (type < 2 || type > 5) continue;
                const double dx = static_cast<double>(col) - point.col;
                const double dy = static_cast<double>(row) - point.row;
                const double distance = dx * dx + dy * dy;
                if (distance < bestDistance) {
                    bestDistance = distance;
                    best = type;
                }
            }
        }
        if (best != 1) return best;
    }
    return 1;
}

bool generateSingleSitePrecipType(FrameStorageManager& storage,
                                  const std::string& mrmsDataDir,
                                  const RadarFrame& reflectivity,
                                  const std::string& station,
                                  const std::string& timestamp) {
    const char* disabled = sci::core::getenv_compat("SC_L3_SINGLE_SITE_PRECIP_TYPE", "MRMS_SINGLE_SITE_PRECIP_TYPE");
    if (disabled != nullptr && std::strcmp(disabled, "0") == 0) {
        return false;
    }
    if (reflectivity.product_code != 94 && reflectivity.product_code != 153) {
        return false;
    }
    if (!lowestTiltTracker().isLowest(station, reflectivity.elevation)) {
        return false;
    }
    const std::string basePath =
        mrmsDataDir.empty() ? storage.get_base_path() : mrmsDataDir;
    const PrecipGridEntry entry = precipGridCache().get(basePath, timestamp);
    if (!entry.type) return false;
    const ModelFrame* grid = entry.type.get();
    const bool driftEnabled = [] {
        const char* value = sci::core::getenv_compat("SC_L3_SINGLE_SITE_PRECIP_DRIFT", "SINGLE_SITE_PRECIP_DRIFT");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    const auto points = gateGridCache().get(reflectivity, *grid);
    if (!points || points->size() < static_cast<size_t>(reflectivity.ray_count) *
                                        static_cast<size_t>(reflectivity.gate_count)) {
        return false;
    }

    const float qmin = reflectivity.qmax > reflectivity.qmin
                           ? reflectivity.qmin
                           : -33.0f;
    const float qmax = reflectivity.qmax > reflectivity.qmin
                           ? reflectivity.qmax
                           : 94.5f;
    const double minVisibleLevel = std::max(
        2.0, std::ceil((kSingleSiteMinVisibleDbz - qmin) * 255.0 /
                       static_cast<double>(qmax - qmin)));

    RadarFrame typeFrame;
    typeFrame.station_id = station;
    typeFrame.product_code = kSingleSitePrecipProductCode;
    typeFrame.product_name = "precipitation_type";
    typeFrame.timestamp = timestamp;
    typeFrame.elevation = reflectivity.elevation;
    typeFrame.ray_count = reflectivity.ray_count;
    typeFrame.gate_count = reflectivity.gate_count;
    typeFrame.gate_spacing = reflectivity.gate_spacing;
    typeFrame.first_gate_dist = reflectivity.first_gate_dist;
    typeFrame.latitude = reflectivity.latitude;
    typeFrame.longitude = reflectivity.longitude;
    typeFrame.height = reflectivity.height;
    typeFrame.qmin = kSingleSitePrecipQMin;
    typeFrame.qmax = kSingleSitePrecipQMax;
    typeFrame.storage_bits = 8;
    typeFrame.data.assign(reflectivity.data.size(), 1);

    // Drift for a fall speed, capped, as an east/north displacement in km.
    auto driftKm = [](double u, double v, double heightKm, double fallMs,
                      double& east, double& north) {
        const double seconds = heightKm * 1000.0 / fallMs;
        east = u * seconds / 1000.0;
        north = v * seconds / 1000.0;
        const double length = std::hypot(east, north);
        if (length > kMaxDriftKm) {
            east *= kMaxDriftKm / length;
            north *= kMaxDriftKm / length;
        }
    };

    uint32_t typedCells = 0;
    uint32_t driftedCells = 0;
    const bool haveWind = driftEnabled && entry.windU && entry.windV;
    const uint32_t gateCount = reflectivity.gate_count;
    for (size_t gate = 0; gate < typeFrame.data.size(); ++gate) {
        const uint16_t reflectivityLevel = reflectivity.data[gate];
        if (reflectivityLevel < minVisibleLevel) continue;
        const GateGridPoint& point = (*points)[gate];
        uint16_t type = 1;
        double u = 0.0;
        double v = 0.0;
        const bool pointOnGrid =
            point.col != std::numeric_limits<float>::lowest() &&
            point.row != std::numeric_limits<float>::lowest();
        if (haveWind && pointOnGrid && steeringWindAt(entry, point, u, v)) {
            const double rangeKm =
                static_cast<double>(reflectivity.first_gate_dist) +
                static_cast<double>(gate % gateCount) * reflectivity.gate_spacing;
            const double heightKm = std::max(
                0.0, beamHeightKm(rangeKm, reflectivity.elevation));
            // Try snow's slow fall first; keep it only if snow is what lands.
            // Otherwise the precipitation is liquid or ice aloft and falls fast.
            double east = 0.0;
            double north = 0.0;
            driftKm(u, v, heightKm, kSnowFallSpeedMs, east, north);
            const uint16_t snowLanding =
                findNearestTypedCell(*grid, displacePoint(*grid, point, east, north));
            if (snowLanding == 3) {
                type = snowLanding;
            } else {
                driftKm(u, v, heightKm, kRainFallSpeedMs, east, north);
                type = findNearestTypedCell(*grid, displacePoint(*grid, point, east, north));
            }
            if (type >= 2 && type <= 5) ++driftedCells;
        }
        // No wind, or the landing point has no class: use the class under the
        // gate so drift never opens holes in the product.
        if (type < 2 || type > 5) type = findNearestTypedCell(*grid, point);
        if (type < 2 || type > 5) continue;
        typeFrame.data[gate] = type;
        ++typedCells;
    }
    if (typedCells == 0) return false;

    std::cout << "ℹ️  Single-site precipitation type: station=" << station
              << " timestamp=" << timestamp
              << " elev=" << reflectivity.elevation
              << " typed=" << typedCells
              << " drift=" << (haveWind ? std::to_string(driftedCells) : std::string("off"))
              << std::endl;
    return storage.save_precipitation_type_frame(typeFrame);
}

}  // namespace

// Poll interval = half the observed inter-arrival / 12, clamped. At a 2-minute
// volume cadence (severe weather) this yields ~10s; at a 5-minute cadence ~25s.
static std::chrono::seconds compute_poll_interval(
    const std::deque<std::chrono::seconds>& gaps,
    std::chrono::seconds min_interval,
    std::chrono::seconds max_interval) {
    if (gaps.empty()) return min_interval;
    auto sorted = gaps;
    std::sort(sorted.begin(), sorted.end());
    auto median = sorted[sorted.size() / 2];
    auto interval = median / 12;
    if (interval < min_interval) interval = min_interval;
    if (interval > max_interval) interval = max_interval;
    return interval;
}

BackgroundFrameFetcher::BackgroundFrameFetcher(
    std::shared_ptr<FrameStorageManager> storage,
    const FrameFetcherConfig& config)
    : storage_(storage), config_(config), base_path_("./") {

    // Read level3_config.json first so thread_pool_size and friends from the
    // file actually size the pools below (they were loaded after, and ignored).
    load_config();

    Aws::Client::ClientConfiguration aws_config;
    aws_config.region = "us-east-1";
    aws_config.connectTimeoutMs = 10000;
    aws_config.requestTimeoutMs = 30000;
    // Discovery listings and downloads share one client; raise the pool so they
    // don't serialize on the SDK's default (~25) connection cap.
    aws_config.maxConnections = 128;
    aws_config.enableTcpKeepAlive = true;
    
    auto anon_creds_provider = std::make_shared<Aws::Auth::AnonymousAWSCredentialsProvider>();
    
    s3_client_ = std::make_unique<Aws::S3::S3Client>(
        anon_creds_provider,
        aws_config,
        Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never,
        true
    );

    // Discovery listings use their own client + connection pool so that
    // polling every product can never delay active GetObject fetches.
    Aws::Client::ClientConfiguration disc_config = aws_config;
    disc_config.maxConnections =
        std::min<size_t>(32, std::max<size_t>(4, config_.max_concurrent_discoveries + 8));
    discovery_s3_client_ = std::make_unique<Aws::S3::S3Client>(
        anon_creds_provider,
        disc_config,
        Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never,
        true
    );

    // Enough pooled buffers that workers never serialize on acquire(), even if
    // every fetch worker holds one while parsing.
    size_t buffer_count = std::max<size_t>(16, config_.thread_pool_size * 2);
    buffer_pool_ = std::make_shared<BufferPool>(buffer_count, 4 * 1024 * 1024);
    thread_pool_ = std::make_shared<sci::core::ThreadPool>(config_.thread_pool_size, 0);
    // Fixed-size discovery pool replaces per-station-product std::async thread churn.
    discovery_pool_ = std::make_shared<sci::core::ThreadPool>(
        std::max<size_t>(1, config_.max_concurrent_discoveries), 0);

    if (config_.use_sqs) {
        // Push mode: consume ObjectCreated notifications from SQS. Credentials come
        // from the standard AWS provider chain (AWS_ACCESS_KEY_ID/AWS_SECRET_ACCESS_KEY,
        // ~/.aws/credentials, or an attached IAM role) — the default chain is used
        // because the queue is private.
        Aws::Client::ClientConfiguration sqs_config;
        sqs_config.region = config_.aws_region;
        sqs_config.connectTimeoutMs = 10000;
        sqs_config.requestTimeoutMs = 30000;
        sqs_config.enableTcpKeepAlive = true;
        sqs_client_ = std::make_unique<Aws::SQS::SQSClient>(sqs_config);
        if (config_.sqs_queue_url.empty()) {
            log_error("use_sqs is enabled but sqs_queue_url is not configured; SQS polling disabled");
            sqs_client_.reset();
        }
    }
}

BackgroundFrameFetcher::~BackgroundFrameFetcher() {
    stop();
}

void BackgroundFrameFetcher::start() {
    if (is_running_.load()) return;
    
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        if (config_.products.empty()) {
            config_.products = ProductDatabase::Instance().GetAllAwipsNames();
        }
    }
    
    should_stop_.store(false);
    is_running_.store(true);

    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        sqs_mode_.store(config_.use_sqs && !config_.sqs_queue_url.empty() && static_cast<bool>(sqs_client_));
    }
    
    discovery_thread_ = std::thread([this]() { this->discovery_loop(); });
}

void BackgroundFrameFetcher::stop() {
    if (!is_running_.load()) return;
    
    should_stop_.store(true);
    is_running_.store(false);
    
    if (discovery_thread_.joinable()) {
        discovery_thread_.join();
    }
    
    if (thread_pool_) thread_pool_->shutdown();
    if (discovery_pool_) discovery_pool_->shutdown();
}

void BackgroundFrameFetcher::set_monitored_stations(const std::set<std::string>& stations) {
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config_.monitored_stations = stations;
    }
    save_config();
}

std::set<std::string> BackgroundFrameFetcher::get_monitored_stations() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_.monitored_stations;
}

void BackgroundFrameFetcher::discovery_loop() {
    if (sqs_mode_.load()) {
        sqs_poll_loop();
        return;
    }

    log_info("Level III Discovery loop started");

    while (!should_stop_.load()) {
        size_t pending_tasks = thread_pool_ ? thread_pool_->pending_tasks() : 0;
        int threshold = 500;
        int interval = 10;
        bool latest_only = false;
        
        {
            std::lock_guard<std::mutex> lock(config_mutex_);
            threshold = config_.discovery_queue_threshold;
            interval = config_.scan_interval_seconds;
            latest_only = !config_.catchup;
        }
        
        // In latest_only mode (catchup=false), use much lower threshold (only 1 per station-product)
        if (latest_only) {
            threshold = 100;
        }
        
        if (pending_tasks < static_cast<size_t>(threshold)) {
            refresh();

            // Request background storage cleanup every N cycles; the actual
            // directory walk runs on the storage manager's own thread so it
            // never stalls discovery.
            if (++cleanup_counter_ >= CLEANUP_INTERVAL) {
                int max_frames = 100;
                {
                    std::lock_guard<std::mutex> lock(config_mutex_);
                    max_frames = config_.max_frames_per_station;
                }
                storage_->request_cleanup(max_frames);
                cleanup_counter_ = 0;
            }
        }

        for (int i = 0; i < interval * 10 && !should_stop_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void BackgroundFrameFetcher::sqs_poll_loop() {
    log_info("Level III SQS discovery loop started");
    while (!should_stop_.load()) {
        poll_sqs_once();
        if (should_stop_.load()) break;
        // Brief pause between receives; ReceiveMessage already long-polls for up
        // to sqs_wait_time_seconds, so this only prevents a busy loop when the
        // queue is empty.
        for (int i = 0; i < 10 && !should_stop_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void BackgroundFrameFetcher::poll_sqs_once() {
    int threshold = 500;
    int wait_time = 20;
    int max_messages = 10;
    std::string queue_url;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        threshold = config_.discovery_queue_threshold;
        wait_time = config_.sqs_wait_time_seconds;
        max_messages = config_.sqs_max_messages;
        queue_url = config_.sqs_queue_url;
    }

    // Backpressure gate: don't pull more work into the thread pool than it can
    // drain. Messages left in the queue simply wait there — no redelivery cost.
    if (thread_pool_->pending_tasks() >= static_cast<size_t>(threshold)) return;

    if (!sqs_client_) return;

    Aws::SQS::Model::ReceiveMessageRequest req;
    req.WithQueueUrl(queue_url)
       .WithMaxNumberOfMessages(max_messages)
       .WithWaitTimeSeconds(wait_time);

    sqs_polls_.fetch_add(1);
    auto outcome = sqs_client_->ReceiveMessage(req);
    if (!outcome.IsSuccess()) {
        log_error("SQS ReceiveMessage failed: " + outcome.GetError().GetMessage());
        return;
    }

    auto messages = outcome.GetResult().GetMessages();
    for (const auto& message : messages) {
        sqs_messages_received_.fetch_add(1);
        std::string receipt_handle = message.GetReceiptHandle();
        auto items = parse_s3_event_notification(message.GetBody());

        if (items.empty()) {
            // Nothing actionable (unsupported event, other bucket, non-monitored
            // station/product, or malformed payload) — ack so the message can't
            // be redelivered forever.
            delete_sqs_message(receipt_handle);
            continue;
        }

        thread_pool_->enqueue([this, receipt_handle, items]() {
            bool handled = true;
            for (const auto& item : items) {
                // fetch_and_process returns false only on transient GetObject
                // failures; those leave the message unacked so SQS redelivers it
                // after the visibility timeout.
                if (!fetch_and_process(item)) handled = false;
            }
            if (handled) {
                delete_sqs_message(receipt_handle);
            }
        });
    }
}

void BackgroundFrameFetcher::delete_sqs_message(const std::string& receipt_handle) {
    if (!sqs_client_) return;
    std::string queue_url;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        queue_url = config_.sqs_queue_url;
    }
    Aws::SQS::Model::DeleteMessageRequest req;
    req.WithQueueUrl(queue_url).WithReceiptHandle(receipt_handle);
    auto outcome = sqs_client_->DeleteMessage(req);
    if (!outcome.IsSuccess()) {
        log_error("SQS DeleteMessage failed: " + outcome.GetError().GetMessage());
        return;
    }
    sqs_messages_deleted_.fetch_add(1);
}

std::vector<DiscoveryItem> BackgroundFrameFetcher::parse_s3_event_notification(const std::string& body) {
    std::vector<DiscoveryItem> items;
    json root;
    try {
        root = json::parse(body);
    } catch (...) {
        return items;
    }
    if (!root.contains("Records") || !root["Records"].is_array()) return items;

    for (const auto& record : root["Records"]) {
        std::string event_name = record.value("eventName", "");
        if (event_name.rfind("ObjectCreated:", 0) != 0) continue;
        if (!record.contains("s3")) continue;

        auto s3_obj = record["s3"];
        std::string bucket = s3_obj.contains("bucket") && s3_obj["bucket"].is_object()
            ? s3_obj["bucket"].value("name", "") : "";
        if (!bucket.empty() && bucket != NEXRAD_LEVEL3_BUCKET) continue;

        std::string key = s3_obj.contains("object") && s3_obj["object"].is_object()
            ? s3_obj["object"].value("key", "") : "";
        if (key.empty()) continue;

        key = Aws::Utils::StringUtils::URLDecode(key.c_str());

        if (auto item = make_discovery_item_from_key(key)) {
            items.push_back(std::move(*item));
        }
    }
    return items;
}

std::optional<DiscoveryItem> BackgroundFrameFetcher::make_discovery_item_from_key(const std::string& key) {
    // Key format: SITE_PRODUCT_YYYY_MM_DD_HH_MM_SS e.g. TLX_N0R_2026_04_15_22_56_48
    size_t first_us = key.find('_');
    if (first_us == std::string::npos) return std::nullopt;
    std::string site = key.substr(0, first_us);
    size_t second_us = key.find('_', first_us + 1);
    if (second_us == std::string::npos) return std::nullopt;
    std::string product = key.substr(first_us + 1, second_us - first_us - 1);

    std::string matched_station;
    std::vector<std::string> products;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        for (const auto& station : config_.monitored_stations) {
            if (get_s3_station_id(station) == site) {
                matched_station = station;
                break;
            }
        }
        products = config_.products;
    }
    if (matched_station.empty()) return std::nullopt;

    if (!products.empty() &&
        std::find(products.begin(), products.end(), product) == products.end()) {
        return std::nullopt;
    }

    DiscoveryItem item;
    item.station = matched_station;
    item.product = product;
    item.key = key;
    return item;
}

std::pair<size_t, size_t> BackgroundFrameFetcher::refresh() {

    auto now = std::chrono::system_clock::now();

    // Convert to UTC calendar time
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm utc = *std::gmtime(&t);

    // Compute today's UTC midnight
    utc.tm_hour = 0;
    utc.tm_min  = 0;
    utc.tm_sec  = 0;

    auto today_midnight =
        std::chrono::system_clock::from_time_t(timegm(&utc));

    auto yesterday_midnight = today_midnight - std::chrono::hours(24);

    bool within_midnight_grace =
        now < (today_midnight + std::chrono::minutes(10));

    std::set<std::string> stations;
    std::vector<std::string> products;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        stations = config_.monitored_stations;
        products = config_.products;
    }

    std::atomic<size_t> all_new(0);
    std::atomic<size_t> all_total(0);

    auto submit_discovery = [&](const std::string& station, const std::string& product) {
        discovery_pool_->enqueue([this, station, product, today_midnight, yesterday_midnight,
                                  within_midnight_grace, now, &all_new, &all_total]() {
            std::string station_product = station + "_" + product;

            std::chrono::system_clock::time_point newest;
            auto [s2, n2, t2, newest2] = list_objects(station, product, today_midnight);
            all_new.fetch_add(n2);
            all_total.fetch_add(t2);
            newest = newest2;

            if (within_midnight_grace) {
                auto [s1, n1, t1, newest1] = list_objects(station, product, yesterday_midnight);
                all_new.fetch_add(n1);
                all_total.fetch_add(t1);
                if (newest1 > newest) newest = newest1;
            }

            update_schedule(station_product, newest, now);
        });
    };

    for (const auto& station : stations) {
        for (const auto& product : products) {
            if (should_stop_.load()) break;

            {
                // Cadence-adaptive gate: only poll pairs whose poll deadline
                // has passed, so active products are checked every tick and
                // quiet/dead ones only occasionally. Catch-up only changes how
                // much of a cold listing is fetched, not how often we list.
                bool due = false;
                {
                    std::lock_guard<std::mutex> lock(schedules_mutex_);
                    auto& sched = discovery_schedules_[station + "_" + product];
                    if (sched.first_poll == std::chrono::system_clock::time_point{}) {
                        sched.first_poll = now;
                    }
                    due = (now >= sched.next_poll);
                }
                if (!due) continue;
            }

            submit_discovery(station, product);
        }
    }

    // Wait for all discovery tasks to finish (bounded by the pool, no thread churn).
    if (discovery_pool_) {
        discovery_pool_->wait_until_idle();
    }

    return {all_new.load(), all_total.load()};
}

std::tuple<bool, size_t, size_t, std::chrono::system_clock::time_point> BackgroundFrameFetcher::list_objects(
    const std::string& station, 
    const std::string& product, 
    std::chrono::system_clock::time_point date) {
    
    std::string prefix = get_prefix(station, product, date);
    log_info("Listing objects with prefix '" + prefix + "'");

    std::string station_product = station + "_" + product;
    std::string date_key = get_date_key(date);

    // NEXRAD keys are lexicographically time-ordered, so asking S3 to start
    // after the last key we've seen returns only objects created since the
    // previous scan instead of re-listing the whole day.
    std::string start_after;
    {
        std::lock_guard<std::mutex> lock(objects_mutex_);
        auto sp_it = last_key_by_prefix_.find(station_product);
        if (sp_it != last_key_by_prefix_.end()) {
            auto day_it = sp_it->second.find(date_key);
            if (day_it != sp_it->second.end()) start_after = day_it->second;
        }
    }

    // First listing of a day: keys are time-ordered, so start at the lookback
    // cutoff instead of paging through the whole day (up to ~1,400 keys for a
    // busy product) only to discard everything older than the lookback.
    if (start_after.empty()) {
        int lookback_hours = 2;
        {
            std::lock_guard<std::mutex> cfg_lock(config_mutex_);
            lookback_hours = config_.data_lookback_hours;
        }
        const auto cutoff = std::chrono::system_clock::now() - std::chrono::hours(lookback_hours);
        if (cutoff > date && get_date_key(cutoff) == date_key) {
            std::time_t ct = std::chrono::system_clock::to_time_t(cutoff);
            std::tm ctm = *std::gmtime(&ct);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y_%m_%d_%H_%M_%S", &ctm);
            start_after = get_s3_station_id(station) + "_" + product + "_" + buf;
        }
    }

    Aws::Vector<Aws::S3::Model::Object> objects;
    bool listing_ok = true;
    std::string listing_error;
    Aws::String continuation;
    for (int page = 0; page < 10; ++page) {
        Aws::S3::Model::ListObjectsV2Request list_req;
        list_req.WithBucket(NEXRAD_LEVEL3_BUCKET).WithPrefix(prefix);
        if (!continuation.empty()) {
            list_req.SetContinuationToken(continuation);
        } else if (!start_after.empty()) {
            list_req.SetStartAfter(start_after);
        }
        discovery_listings_.fetch_add(1);
        auto outcome = discovery_s3_client_->ListObjectsV2(list_req);
        if (!outcome.IsSuccess()) {
            listing_ok = false;
            listing_error = outcome.GetError().GetMessage();
            break;
        }
        const auto& page_objects = outcome.GetResult().GetContents();
        objects.insert(objects.end(), page_objects.begin(), page_objects.end());
        if (!outcome.GetResult().GetIsTruncated()) break;
        continuation = outcome.GetResult().GetNextContinuationToken();
        if (continuation.empty()) break;
    }
    size_t new_objects = 0;
    size_t total_objects = 0;
    std::chrono::system_clock::time_point newest_ts;

    if (listing_ok) {
        total_objects = objects.size();

        std::vector<DiscoveryItem> to_process;
        
        bool latest_only = false;
        int lookback_hours = 2;
        int catchup_limit = 1000;
        {
            std::lock_guard<std::mutex> cfg_lock(config_mutex_);
            latest_only = !config_.catchup;
            lookback_hours = config_.data_lookback_hours;
            catchup_limit = config_.discovery_catchup_limit;
        }

        {
            std::lock_guard<std::mutex> lock(objects_mutex_);
            auto& product_cache = objects_[station_product];

            auto now = std::chrono::system_clock::now();
            auto cutoff_time = now - std::chrono::hours(lookback_hours);
            
            std::vector<DiscoveryItem> newly_discovered;
            std::chrono::system_clock::time_point latest_time;
            DiscoveryItem latest_item;
            bool found_latest = false;
            // "Latest only" exists to avoid a cold-start flood. Once a product
            // has history, every new key must be kept: two volumes (or a SAILS
            // cut) can land between polls, and StartAfter never revisits them.
            const bool cold_start = product_cache.empty();
            const bool take_latest_only = latest_only && cold_start;
            
            for (const auto& obj : objects) {
                std::string key = obj.GetKey();
                auto tp = get_time_point_from_key(key);
                
                if (tp < cutoff_time) {
                    continue;
                }
                
                if (tp > newest_ts) {
                    newest_ts = tp;
                }
                
                if (product_cache.find(tp) == product_cache.end()) {
                    DiscoveryItem item;
                    item.station = station;
                    item.product = product;
                    item.key = key;
                    item.last_modified = std::chrono::system_clock::time_point(std::chrono::seconds(obj.GetLastModified().Seconds()));
                    
                    if (take_latest_only) {
                        if (!found_latest || tp > latest_time) {
                            latest_time = tp;
                            latest_item = item;
                            found_latest = true;
                        }
                    } else {
                        newly_discovered.push_back(item);
                    }
                }
            }
            
            if (take_latest_only && found_latest) {
                to_process.push_back(latest_item);
            } else if (!take_latest_only) {
                std::sort(newly_discovered.begin(), newly_discovered.end(), [](const DiscoveryItem& a, const DiscoveryItem& b) {
                    return a.key > b.key;
                });
                
                if (static_cast<int>(newly_discovered.size()) > catchup_limit) {
                    newly_discovered.erase(newly_discovered.begin() + catchup_limit, newly_discovered.end());
                }
                
                to_process = newly_discovered;
            }
            
            for (const auto& item : to_process) {
                auto tp = get_time_point_from_key(item.key);
                ObjectRecord record;
                record.key = item.key;
                record.last_modified = item.last_modified;
                product_cache[tp] = record;
                new_objects++;
            }

            // Drop cached entries outside the lookback window so the cache
            // stays bounded over long uptime.
            auto cache_it = product_cache.begin();
            while (cache_it != product_cache.end() && cache_it->first < cutoff_time) {
                cache_it = product_cache.erase(cache_it);
            }
        }

        // Remember the newest key for this day so the next scan can StartAfter it.
        if (!objects.empty()) {
            std::lock_guard<std::mutex> lock(objects_mutex_);
            last_key_by_prefix_[station_product][date_key] = objects.back().GetKey();
        }

        for (const auto& item : to_process) {
            thread_pool_->enqueue([this, item]() {
                this->fetch_and_process(item);
            });
        }

        return {true, new_objects, total_objects, newest_ts};
    } else {
        log_error("Failed to list objects for " + prefix + ": " + listing_error);
        return {false, 0, 0, std::chrono::system_clock::time_point{}};
    }
}

void BackgroundFrameFetcher::update_schedule(
    const std::string& station_product,
    std::chrono::system_clock::time_point newest_object_ts,
    std::chrono::system_clock::time_point poll_time) {

    std::lock_guard<std::mutex> lock(schedules_mutex_);
    auto& sched = discovery_schedules_[station_product];

    int scan_interval, max_interval, active_window;
    {
        std::lock_guard<std::mutex> cfg_lock(config_mutex_);
        scan_interval = config_.scan_interval_seconds;
        max_interval = config_.max_poll_interval_seconds;
        active_window = config_.active_window_seconds;
    }

    if (newest_object_ts != std::chrono::system_clock::time_point{}) {
        // Data is flowing: refine the cadence estimate from the gap between
        // successive newest object timestamps.
        if (sched.ever_seen && newest_object_ts > sched.last_new) {
            auto gap = newest_object_ts - sched.last_new;
            if (gap > std::chrono::seconds(0)) {
                sched.gaps.push_back(std::chrono::duration_cast<std::chrono::seconds>(gap));
                if (sched.gaps.size() > 8) sched.gaps.pop_front();
            }
        }
        sched.last_new = std::max(sched.last_new, newest_object_ts);
        sched.ever_seen = true;
        sched.interval = compute_poll_interval(
            sched.gaps,
            std::chrono::seconds(scan_interval),
            std::chrono::seconds(max_interval));
    } else {
        // No new data this poll. A product that has gone quiet (or, for
        // never-seen products, one we've been probing for a while) is polled
        // at the slowest cadence so we stop hammering it while still checking
        // often enough to catch it coming back.
        bool quiet = !sched.ever_seen
            ? (poll_time - sched.first_poll > std::chrono::seconds(active_window))
            : (poll_time - sched.last_new > std::chrono::seconds(active_window));
        if (quiet) {
            sched.interval = std::chrono::seconds(max_interval);
        }
    }

    sched.next_poll = poll_time + sched.interval;
}

std::string BackgroundFrameFetcher::ExtractTimestampFromKey(const std::string& key) {
    // S3 key format: STATION_PRODUCT_YYYY_MM_DD_HH_MM_SS
    // Example: TLX_OHA_2026_04_15_22_56_48
    // Extract the last 19 characters (YYYY_MM_DD_HH_MM_SS) and convert to YYYYMMDD_HHMMSS
    if (key.length() >= 19) {
        std::string time_part = key.substr(key.length() - 19);
        // Convert from YYYY_MM_DD_HH_MM_SS to YYYYMMDD_HHMMSS
        std::string result;
        result += time_part.substr(0, 4);   // YYYY
        result += time_part.substr(5, 2);   // MM
        result += time_part.substr(8, 2);   // DD
        result += "_";
        result += time_part.substr(11, 2);  // HH
        result += time_part.substr(14, 2);  // MM
        result += time_part.substr(17, 2);  // SS
        return result;
    }
    return "";
}

bool BackgroundFrameFetcher::already_processed(const std::string& station_product,
                                               const std::string& key) const {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    auto it = processed_keys_.find(station_product);
    return it != processed_keys_.end() && it->second.count(key) > 0;
}

void BackgroundFrameFetcher::mark_processed(const std::string& station_product,
                                            const std::string& key) {
    // Caller holds stats_mutex_.
    auto& keys = processed_keys_[station_product];
    keys.insert(key);
    while (keys.size() > kProcessedKeysPerProduct) keys.erase(keys.begin());
    auto& newest = last_processed_key_[station_product];
    if (newest < key) newest = key;
}

bool BackgroundFrameFetcher::fetch_and_process(const DiscoveryItem& item) {
    if (already_processed(item.station + "_" + item.product, item.key)) {
        return true;
    }

    log_info("Fetching " + item.key);
    
    Aws::S3::Model::GetObjectRequest get_req;
    get_req.WithBucket(NEXRAD_LEVEL3_BUCKET).WithKey(item.key);
    
    auto get_outcome = s3_client_->GetObject(get_req);
    if (get_outcome.IsSuccess()) {
        auto& body = get_outcome.GetResultWithOwnership().GetBody();
        
        ScopedBuffer raw_data(buffer_pool_);
        if (!raw_data.valid()) {
            frames_failed_.fetch_add(1);
            {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                station_failed_counts_[item.station]++;
            }
            return true;
        }
        raw_data->clear();
        
        const size_t CHUNK_SIZE = 64 * 1024;
        raw_data->reserve(CHUNK_SIZE * 20);
        char temp_buf[CHUNK_SIZE];
        while (body) {
            body.read(temp_buf, CHUNK_SIZE);
            std::streamsize bytes_read = body.gcount();
            if (bytes_read > 0) {
                if (raw_data->size() + bytes_read > raw_data->capacity()) {
                    raw_data->reserve(raw_data->capacity() * 2);
                }
                raw_data->insert(raw_data->end(), temp_buf, temp_buf + bytes_read);
            }
            if (!body) break;
        }
        
        if (raw_data->empty()) {
            frames_failed_.fetch_add(1);
            {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                station_failed_counts_[item.station]++;
            }
            return true;
        }
        
        // Debug: optionally save raw data for analysis
        const char* save_raw_dir =
            sci::core::getenv_compat("SC_L3_SAVE_RAW_LEVEL3", "SAVE_RAW_LEVEL3");
        if (item.product == "digital_storm_total_acc" && save_raw_dir) {
            std::string raw_dir = std::string(save_raw_dir);
            std::string filename = raw_dir + "/" + item.station + "_" + item.product + "_" + item.key.substr(item.key.rfind('/') + 1);
            std::ofstream raw_file(filename, std::ios::binary);
            raw_file.write(reinterpret_cast<const char*>(raw_data->data()), raw_data->size());
            raw_file.close();
            log_info("Saved raw Level III to " + filename);
        }
        
        Parser parser;
        if (parser.LoadData(*raw_data)) {
            const int16_t product_code = parser.product_description_block().product_code;
            if (IsFeatureProduct(product_code)) {
                FeatureFrame feature = parser.ExtractFeatureFrame();
                if (feature.features.empty() && feature.text_lines.empty()) {
                    log_error("Parsed feature product for " + item.key + " has no features or text");
                    frames_failed_.fetch_add(1);
                    std::lock_guard<std::mutex> lock(stats_mutex_);
                    const std::string station_product = item.station + "_" + item.product;
                    mark_processed(station_product, item.key);
                    station_failed_counts_[item.station]++;
                    return true;
                }

                feature.station_id = item.station;
                feature.product_code = product_code;
                feature.product_name = item.product;
                const std::string s3_timestamp = ExtractTimestampFromKey(item.key);
                feature.timestamp = s3_timestamp.empty() ? feature.timestamp : s3_timestamp;
                feature.elevation = 0.0f;

                AsyncWriteTask task;
                task.type = AsyncWriteTask::FEATURE;
                task.station = feature.station_id;
                task.product_code = product_code;
                task.product_name = item.product;
                task.timestamp = feature.timestamp;
                task.elevation = 0.0f;
                const size_t feature_count = feature.features.size();
                task.feature = std::move(feature);
                storage_->enqueue_async_write(std::move(task));
                frames_fetched_.fetch_add(1);

                {
                    std::lock_guard<std::mutex> lock(stats_mutex_);
                    const std::string station_product = item.station + "_" + item.product;
                    mark_processed(station_product, item.key);
                    station_frame_counts_[item.station]++;
                    station_last_fetch_time_[item.station] = std::chrono::system_clock::now();
                }

                log_info("Successfully processed feature product " + item.key +
                         " (" + std::to_string(feature_count) + " features)");
                return true;
            }

            RadarFrame frame = parser.ExtractRadarFrame();
            
            if (frame.ray_count == 0 || frame.gate_count == 0) {
                const bool null_precip_product =
                    frame.product_code == 169 || frame.product_code == 170 ||
                    frame.product_code == 172 || frame.product_code == 173 ||
                    frame.product_code == 176;
                if (null_precip_product) {
                    // "No precipitation detected": a text-only product. Nothing
                    // to store, and not a failure.
                    std::lock_guard<std::mutex> lock(stats_mutex_);
                    mark_processed(item.station + "_" + item.product, item.key);
                    return true;
                }
                log_error("Parsed frame for " + item.key + " has no data (rays: " + 
                          std::to_string(frame.ray_count) + ", gates: " + std::to_string(frame.gate_count) + ")");
                frames_failed_.fetch_add(1);
                
                // Mark as processed
                std::lock_guard<std::mutex> lock(stats_mutex_);
                std::string station_product = item.station + "_" + item.product;
                mark_processed(station_product, item.key);
                station_failed_counts_[item.station]++;
                return true;
            }

            // Validate frame data integrity
            uint32_t total_bins = frame.ray_count * frame.gate_count;
            if (frame.data.size() < total_bins) {
                log_error("Parsed frame for " + item.key + " has incomplete data (" + 
                          std::to_string(frame.data.size()) + " < " + std::to_string(total_bins) + " expected)");
                frames_failed_.fetch_add(1);
                
                // Mark as processed
                std::lock_guard<std::mutex> lock(stats_mutex_);
                std::string station_product = item.station + "_" + item.product;
                mark_processed(station_product, item.key);
                station_failed_counts_[item.station]++;
                return true;
            }

            // Adapt to FrameStorageManager's expectations
            AsyncWriteTask task;
            task.type = AsyncWriteTask::BITMASK;
            task.station = item.station; // Always use requested station ID to avoid mismatches (e.g. KTLX vs KOUN)
            
            task.product_code = frame.product_code;
            task.product_name = item.product;
            // Use timestamp from S3 key which has the correct time
            std::string s3_timestamp = ExtractTimestampFromKey(item.key);
            task.timestamp = s3_timestamp.empty() ? frame.timestamp : s3_timestamp;
            task.elevation = frame.elevation;
            task.num_rays = frame.ray_count;
            task.num_gates = frame.gate_count;
            task.gate_spacing = frame.gate_spacing;
            task.first_gate = frame.first_gate_dist;
            task.qmin = frame.qmin;
            task.qmax = frame.qmax;
            
            if (frame.storage_bits == 16) {
                task.storage_bits = 16;
                task.native16 = true;
            } else {
                std::lock_guard<std::mutex> cfg_lock(config_mutex_);
                task.storage_bits = config_.storage_bits;
            }
            
            size_t bitmask_bytes = (total_bins + 7) / 8;
            task.bitmask.reserve(bitmask_bytes);
            task.bitmask.assign(bitmask_bytes, 0);
            task.values.reserve(total_bins / 4);
            
            static const uint8_t bit_table[] = {0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01};
            
            for (uint32_t i = 0; i < total_bins; ++i) {
                if (frame.data[i] > 1) { // Level 0 (below threshold) and 1 (range folded) are flags, not data
                    task.bitmask[i >> 3] |= bit_table[i & 7];
                    task.values.push_back(frame.data[i]);
                }
            }
            
            // Capture timestamp and station BEFORE moving task
            std::string captured_timestamp = task.timestamp;
            std::string captured_station = task.station;
            
            storage_->enqueue_async_write(std::move(task));
            frames_fetched_.fetch_add(1);

            // Apply the same real-source consensus as MRMS to every locally
            // visible pixel of this single-site reflectivity frame. No MRMS
            // footprint is required; the nearest typed 0.02-degree consensus
            // cell supplies the class and local reflectivity supplies the mask.
            try {
                generateSingleSitePrecipType(*storage_, config_.mrms_data_dir, frame, captured_station,
                                             captured_timestamp);
            } catch (const std::exception& e) {
                log_error("Single-site precipitation type failed for " +
                          captured_station + " @ " + captured_timestamp +
                          ": " + std::string(e.what()));
            }

            {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                std::string station_product = item.station + "_" + item.product;
                mark_processed(station_product, item.key);
                station_frame_counts_[item.station]++;
                station_last_fetch_time_[item.station] = std::chrono::system_clock::now();
            }
            
            log_info("Successfully processed " + item.key + " (" + std::to_string(frame.ray_count) + " rays)");
            return true;
        } else {
            log_error("Failed to parse data for " + item.key + " (LoadData failed)");
            frames_failed_.fetch_add(1);
            
            // Mark as processed
            std::lock_guard<std::mutex> lock(stats_mutex_);
            std::string station_product = item.station + "_" + item.product;
            mark_processed(station_product, item.key);
            station_failed_counts_[item.station]++;
            return true;
        }
    } else {
        log_error("Failed to fetch " + item.key + ": " + get_outcome.GetError().GetMessage());
        frames_failed_.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            station_failed_counts_[item.station]++;
        }
        // Transient failure: keep the SQS message unacked so it is redelivered.
        return false;
    }
}

std::string BackgroundFrameFetcher::get_prefix(
    const std::string& station, 
    const std::string& product, 
    std::chrono::system_clock::time_point date)
{
    std::string station_s3 = get_s3_station_id(station);

    if (date == std::chrono::system_clock::time_point{}) {
        // No date: historical tail
        return station_s3 + "_" + product + "_";
    }

    std::time_t t = std::chrono::system_clock::to_time_t(date);
    std::tm tm = *std::gmtime(&t);

    std::stringstream ss;
    ss << station_s3 << "_" << product << "_"
       << std::put_time(&tm, "%Y_%m_%d"); // Day prefix, ignores seconds
    return ss.str() + "_";
}

std::string BackgroundFrameFetcher::get_date_key(std::chrono::system_clock::time_point date) const {
    std::time_t t = std::chrono::system_clock::to_time_t(date);
    std::tm tm = *std::gmtime(&t);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y_%m_%d", &tm);
    return std::string(buf);
}

std::chrono::system_clock::time_point BackgroundFrameFetcher::get_time_point_from_key(const std::string& key) {
    // Filename format is GGG_PPP_YYYY_MM_DD_HH_MM_SS
    // e.g. TLX_N0R_2020_03_30_00_09_11
    
    // The prefix is GGG_PPP_ (8 bytes)
    constexpr size_t offset = 8;
    static const size_t formatSize = std::string("YYYY_MM_DD_HH_MM_SS").size();
    
    if (key.size() < offset + formatSize) {
        return std::chrono::system_clock::now();
    }

    std::string timeStr = key.substr(offset, formatSize);
    std::tm tm = {};
    // Manually parse YYYY_MM_DD_HH_MM_SS to avoid dependency on std::get_time or boost
    if (sscanf(timeStr.c_str(), "%d_%d_%d_%d_%d_%d", 
               &tm.tm_year, &tm.tm_mon, &tm.tm_mday, 
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return std::chrono::system_clock::now();
    }
    
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    
    return std::chrono::system_clock::from_time_t(timegm(&tm));
}

json BackgroundFrameFetcher::get_statistics() const {
    json stats;
    
    uint64_t fetched = frames_fetched_.load();
    uint64_t failed = frames_failed_.load();
    
    stats["is_running"] = is_running_.load();
    stats["frames_fetched"] = fetched;
    stats["frames_failed"] = failed;
    stats["discovery_listings_total"] = discovery_listings_.load();
    stats["sqs_mode"] = sqs_mode_.load();
    stats["sqs_polls_total"] = sqs_polls_.load();
    stats["sqs_messages_received"] = sqs_messages_received_.load();
    stats["sqs_messages_deleted"] = sqs_messages_deleted_.load();
    
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        stats["scan_interval"] = config_.scan_interval_seconds;
    }
    
    stats["last_fetch_timestamp"] = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
    
    if (storage_) {
        stats["total_disk_usage_bytes"] = storage_->get_total_disk_usage();
        stats["frame_count"] = storage_->get_frame_count();
    }
    
    if (thread_pool_) {
        json tp_stats;
        tp_stats["worker_count"] = thread_pool_->worker_count();
        tp_stats["active_threads"] = thread_pool_->active_threads();
        tp_stats["pending_tasks"] = thread_pool_->pending_tasks();
        stats["thread_pool"] = tp_stats;
    }
    
    if (discovery_pool_) {
        json d_stats;
        d_stats["worker_count"] = discovery_pool_->worker_count();
        d_stats["active_threads"] = discovery_pool_->active_threads();
        d_stats["pending_tasks"] = discovery_pool_->pending_tasks();
        stats["discovery_pool"] = d_stats;
    } else {
        json discovery_pool;
        discovery_pool["worker_count"] = 1;
        discovery_pool["active_threads"] = is_running_.load() ? 1 : 0;
        discovery_pool["pending_tasks"] = 0;
        stats["discovery_pool"] = discovery_pool;
    }
    
    json station_stats = json::object();
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        std::set<std::string> monitored;
        {
            std::lock_guard<std::mutex> cfg_lock(config_mutex_);
            monitored = config_.monitored_stations;
        }
        
        for (const auto& station : monitored) {
            json s_stat;
            
            auto count_it = station_frame_counts_.find(station);
            s_stat["frames_fetched"] = (count_it != station_frame_counts_.end()) ? count_it->second : 0UL;
            
            auto failed_it = station_failed_counts_.find(station);
            s_stat["frames_failed"] = (failed_it != station_failed_counts_.end()) ? failed_it->second : 0UL;
            
            s_stat["last_frame_timestamp"] = "N/A";
            
            auto fetch_time_it = station_last_fetch_time_.find(station);
            if (fetch_time_it != station_last_fetch_time_.end()) {
                auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    fetch_time_it->second.time_since_epoch()
                ).count();
                s_stat["last_fetch_timestamp"] = static_cast<uint64_t>(ns);
            } else {
                s_stat["last_fetch_timestamp"] = 0UL;
            }
            
            s_stat["last_scan_timestamp"] = 0UL;
            
            std::string newest_key;
            for (auto it = last_processed_key_.lower_bound(station + "_");
                 it != last_processed_key_.end() && it->first.rfind(station + "_", 0) == 0; ++it) {
                if (it->second.size() >= 19 && newest_key.size() >= 19
                        ? it->second.substr(it->second.size() - 19) > newest_key.substr(newest_key.size() - 19)
                        : newest_key.empty()) {
                    newest_key = it->second;
                }
            }
            if (!newest_key.empty()) s_stat["last_key"] = newest_key;
            
            station_stats[station] = s_stat;
        }
    }
    stats["station_stats"] = station_stats;
    
    return stats;
}

void BackgroundFrameFetcher::log_info(const std::string& msg) const {
    if (false) std::cout << "ℹ️  " << msg << std::endl;
}

void BackgroundFrameFetcher::log_error(const std::string& msg) const {
    std::cerr << "❌ " << msg << std::endl;
}

void BackgroundFrameFetcher::save_config() const {
    try {
        std::lock_guard<std::mutex> lock(config_mutex_);
        
        json config_json;
        json stations_array = json::array();
        for (const auto& station : config_.monitored_stations) {
            stations_array.push_back(station);
        }
        config_json["monitored_stations"] = stations_array;
        config_json["scan_interval_seconds"] = config_.scan_interval_seconds;
        config_json["max_frames_per_station"] = config_.max_frames_per_station;
        config_json["thread_pool_size"] = config_.thread_pool_size;
        config_json["storage_bits"] = config_.storage_bits;
        config_json["max_poll_interval_seconds"] = config_.max_poll_interval_seconds;
        config_json["active_window_seconds"] = config_.active_window_seconds;
        config_json["use_sqs"] = config_.use_sqs;
        config_json["sqs_queue_url"] = config_.sqs_queue_url;
        config_json["aws_region"] = config_.aws_region;
        config_json["sqs_wait_time_seconds"] = config_.sqs_wait_time_seconds;
        config_json["sqs_max_messages"] = config_.sqs_max_messages;
        config_json["catchup"] = config_.catchup;
        config_json["data_lookback_hours"] = config_.data_lookback_hours;
        config_json["discovery_catchup_limit"] = config_.discovery_catchup_limit;
        
        std::string config_path = base_path_ + "/level3_config.json";
        std::ofstream config_file(config_path);
        if (config_file.is_open()) {
            config_file << config_json.dump(2);
            config_file.close();
        }
    } catch (const std::exception& e) {
        log_error("Failed to save config: " + std::string(e.what()));
    }
}

void BackgroundFrameFetcher::load_config() {
    try {
        std::string config_path = base_path_ + "/level3_config.json";
        std::ifstream config_file(config_path);
        
        if (!config_file.is_open()) {
            save_config();
            return;
        }
        
        json config_json;
        config_file >> config_json;
        config_file.close();
        
        std::lock_guard<std::mutex> lock(config_mutex_);
        
        if (config_json.contains("monitored_stations") && config_json["monitored_stations"].is_array()) {
            config_.monitored_stations.clear();
            for (const auto& station : config_json["monitored_stations"]) {
                if (station.is_string()) {
                    config_.monitored_stations.insert(station.get<std::string>());
                }
            }
        }
        
        if (config_json.contains("scan_interval_seconds")) {
            config_.scan_interval_seconds = config_json["scan_interval_seconds"];
        }
        
        if (config_json.contains("max_frames_per_station")) {
            config_.max_frames_per_station = config_json["max_frames_per_station"];
        }
        
        if (config_json.contains("thread_pool_size")) {
            config_.thread_pool_size = config_json["thread_pool_size"];
        }
        
        if (config_json.contains("storage_bits")) {
            config_.storage_bits = config_json["storage_bits"];
        }
        
        if (config_json.contains("max_poll_interval_seconds")) {
            config_.max_poll_interval_seconds = config_json["max_poll_interval_seconds"];
        }
        
        if (config_json.contains("active_window_seconds")) {
            config_.active_window_seconds = config_json["active_window_seconds"];
        }

        if (config_json.contains("use_sqs")) {
            config_.use_sqs = config_json["use_sqs"];
        }
        if (config_json.contains("sqs_queue_url")) {
            config_.sqs_queue_url = config_json["sqs_queue_url"];
        }
        if (config_json.contains("aws_region")) {
            config_.aws_region = config_json["aws_region"];
        }
        if (config_json.contains("sqs_wait_time_seconds")) {
            config_.sqs_wait_time_seconds = config_json["sqs_wait_time_seconds"];
        }
        if (config_json.contains("sqs_max_messages")) {
            config_.sqs_max_messages = config_json["sqs_max_messages"];
        }
        // Backfill: with catchup on, a cold start fetches every frame in the
        // lookback window (e.g. 8 h covers 90 frames at a 5-minute cadence).
        if (config_json.contains("catchup")) {
            config_.catchup = config_json["catchup"];
        }
        if (config_json.contains("data_lookback_hours")) {
            config_.data_lookback_hours = std::max(1, config_json["data_lookback_hours"].get<int>());
        }
        if (config_json.contains("discovery_catchup_limit")) {
            config_.discovery_catchup_limit = std::max(1, config_json["discovery_catchup_limit"].get<int>());
        }
    } catch (const std::exception& e) {
        log_error("Failed to load config: " + std::string(e.what()));
        save_config();
    }
}

FrameFetcherConfig BackgroundFrameFetcher::get_config() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
}

void BackgroundFrameFetcher::set_config(const FrameFetcherConfig& config) {
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config_ = config;
    }
    save_config();
}

} // namespace sci::l3
