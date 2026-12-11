// Velocity dealiasing, 16-bit quantization and the RDA frame writer.
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cstring>
#include <iterator>
#include <unistd.h>
#include <string>

#include <zlib.h>

#include "sci/l2/Dealias.h"
#include "sci/l2/FrameStorageManager.h"
#include "sci/l2/FrameWriter.h"
#include "sci/l2/RadarFrame.h"

using namespace sci::l2;

static int failures = 0;
#define CHECK(cond, msg)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            std::cout << "FAIL: " << msg << "\n";              \
            ++failures;                                        \
        }                                                      \
    } while (0)

static constexpr float kPi = 3.14159265f;

// A rotating storm on a 0.5-degree sweep: radial velocity peaks at +-45 m/s,
// well beyond a 25 m/s Nyquist, so it arrives folded.
static float true_velocity(float az_deg, float range_m) {
    const float wind = 45.0f * std::min(1.0f, range_m / 40000.0f);
    return wind * std::cos(az_deg * kPi / 180.0f);
}

static float fold(float v, float vn) {
    return v - 2.0f * vn * std::round(v / (2.0f * vn));
}

static void test_dealias_synthetic() {
    const float vn = 25.0f, gs = 250.0f, fg = 2125.0f;
    RadarFrame::Sweep sweep;
    sweep.nyquist_velocity = vn;
    sweep.ray_count = 720;
    for (int r = 0; r < 720; ++r) {
        const float az = r * 0.5f + 0.25f;
        for (int g = 0; g < 400; ++g) {
            const float range = fg + g * gs;
            sweep.bins.insert(sweep.bins.end(), {az, range, fold(true_velocity(az, range), vn)});
        }
    }
    const auto stats = dealias_sweep(sweep, gs, fg);
    std::size_t good = 0, n = 0;
    for (std::size_t i = 0; i < sweep.bins.size(); i += 3, ++n) {
        if (std::abs(sweep.bins[i + 2] - true_velocity(sweep.bins[i], sweep.bins[i + 1])) < 0.5f) ++good;
    }
    const double pct = 100.0 * good / n;
    std::cout << "dealias synthetic: " << pct << "% recovered, " << stats.unfolded << " gates unfolded\n";
    CHECK(pct > 99.5, "synthetic folded field should be recovered");
    CHECK(stats.unfolded > 0, "some gates must be unfolded");
}

static void test_dealias_no_nyquist_is_noop() {
    RadarFrame::Sweep sweep;
    sweep.bins = {0.25f, 2125.0f, 30.0f, 0.75f, 2125.0f, -30.0f};
    const auto before = sweep.bins;
    dealias_sweep(sweep, 250.0f, 2125.0f);
    CHECK(sweep.bins == before, "sweep without Nyquist must be unchanged");
}

static void test_quantize16() {
    const float lo = 0.0f, hi = 1.1f;
    for (float v : {0.2f, 0.95f, 0.981f, 0.995f, 1.05f}) {
        const uint16_t q = quantize_value16(v, lo, hi);
        const float back = lo + q / 65535.0f * (hi - lo);
        CHECK(std::abs(back - v) < (hi - lo) / 65535.0f, "16-bit roundtrip within one level");
    }
    CHECK(quantize_value16(lo, lo, hi) >= 1, "level 0 is reserved for no data");
    CHECK(quantize_value16(5.0f, lo, hi) == 65535, "values above range clamp");
    CHECK(quantize_value16(0.981f, lo, hi) != quantize_value16(0.985f, lo, hi),
          "CC values 0.004 apart stay distinct");
}

static std::string read_gzip(const std::filesystem::path& p) {
    gzFile f = gzopen(p.string().c_str(), "rb");
    std::string out;
    char buf[65536];
    int n;
    while (f && (n = gzread(f, buf, sizeof(buf))) > 0) out.append(buf, n);
    if (f) gzclose(f);
    return out;
}

static void test_writer_16bit_and_tilt_merge() {
    // Two sweeps of one split cut whose angles differ by 0.03 deg: one tilt.
    auto frame = std::make_shared<RadarFrame>();
    frame->product_type = "correlation_coefficient";
    frame->gate_spacing_meters = 250.0f;
    frame->first_gate_meters = 2125.0f;
    frame->ngates = 100;
    for (int s = 0; s < 2; ++s) {
        RadarFrame::Sweep sweep;
        sweep.index = s;
        sweep.elevation_deg = s == 0 ? 0.48f : 0.51f;
        sweep.ray_count = 720;
        for (int r = 0; r < 720; ++r)
            for (int g = 0; g < (s == 0 ? 100 : 50); ++g)
                sweep.bins.insert(sweep.bins.end(), {r * 0.5f + 0.25f, 2125.0f + g * 250.0f, 0.981f});
        frame->sweeps.push_back(std::move(sweep));
    }
    frame->available_tilts = {0.48f};

    const auto dir = std::filesystem::temp_directory_path() / ("sc_dealias_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    {
        FrameStorageManager storage(dir.string());
        const auto res = write_rda_frames(storage, *frame, "KTST", "correlation_coefficient", "20260101_000000", true, false);
        CHECK(res.tilts == 1, "one tilt written");
    }
    const auto file = dir / "KTST" / "correlation_coefficient" / "20260101_000000" / "0.5.RDA";
    CHECK(std::filesystem::exists(file), "tilt file 0.5.RDA exists");
    const std::string raw = read_gzip(file);
    CHECK(raw.size() > 4, "file decompresses");
    if (raw.size() > 4) {
        uint32_t mlen = 0;
        std::memcpy(&mlen, raw.data(), 4);
        const std::string meta = raw.substr(4, mlen);
        CHECK(meta.find("\"b\":16") != std::string::npos, "metadata marks 16-bit values: " + meta);
        CHECK(meta.find("\"qmax\"") != std::string::npos, "metadata carries qmin/qmax");
    }
    std::filesystem::remove_all(dir);
}

int main() {
    test_dealias_synthetic();
    test_dealias_no_nyquist_is_noop();
    test_quantize16();
    test_writer_16bit_and_tilt_merge();
    if (failures) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "All dealias/16-bit checks passed\n";
    return 0;
}
