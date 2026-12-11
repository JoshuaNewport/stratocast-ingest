#include "sci/l2/Dealias.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>
#include <unordered_map>
#include <vector>

namespace sci::l2 {
namespace {

constexpr int kIntervals = 3;  // velocity bands across [-Vn, Vn] (Py-ART default)

struct Edge {
    std::int64_t count = 0;
    double diff_sum = 0.0;  // sum of (v_a - v_b) over border gate pairs
};

} // namespace

DealiasStats dealias_sweep(RadarFrame::Sweep& sweep, float gate_spacing_m,
                           float first_gate_m) {
    DealiasStats stats;
    const double vn = sweep.nyquist_velocity;
    if (!(vn > 0.0) || gate_spacing_m <= 0.0f || sweep.bins.size() < 3) return stats;

    // Grid geometry matches the tilt writer: 0.5 deg rays for super-res sweeps.
    const int nrays = sweep.ray_count > 400 ? 720 : 360;
    const double ray_factor = nrays / 360.0;
    int ngates = 0;
    for (std::size_t i = 1; i < sweep.bins.size(); i += 3) {
        const int g = static_cast<int>(std::lround((sweep.bins[i] - first_gate_m) / gate_spacing_m));
        ngates = std::max(ngates, g + 1);
    }
    if (ngates <= 0) return stats;

    const std::size_t cells = static_cast<std::size_t>(nrays) * ngates;
    constexpr float kEmpty = std::numeric_limits<float>::quiet_NaN();
    std::vector<float> grid(cells, kEmpty);
    std::vector<std::int64_t> cell_of(sweep.bins.size() / 3, -1);

    for (std::size_t t = 0; t + 2 < sweep.bins.size(); t += 3) {
        int ray = static_cast<int>(std::floor(sweep.bins[t] * ray_factor + 0.01)) % nrays;
        if (ray < 0) ray += nrays;
        const int gate = static_cast<int>(std::lround((sweep.bins[t + 1] - first_gate_m) / gate_spacing_m));
        if (gate < 0 || gate >= ngates) continue;
        const std::size_t c = static_cast<std::size_t>(ray) * ngates + gate;
        grid[c] = sweep.bins[t + 2];
        cell_of[t / 3] = static_cast<std::int64_t>(c);
    }

    const double fold = 2.0 * vn;

    // 0. Keep noise out of the region graph. Texture is the RMS difference to
    //    the 3x3 neighbours after removing fold jumps, so real fold lines do
    //    not count; clutter/clear-air noise is near-random and scores high.
    //    Noisy gates are placed afterwards from their clean neighbours.
    const std::vector<float> raw = grid;
    {
        const double max_texture = 0.25 * vn;
        for (std::size_t c = 0; c < cells; ++c) {
            if (std::isnan(raw[c])) continue;
            const int ray = static_cast<int>(c / ngates);
            const int gate = static_cast<int>(c % ngates);
            double sum_sq = 0.0;
            int n = 0;
            for (int dr = -1; dr <= 1; ++dr) {
                const int rr = (ray + dr + nrays) % nrays;
                for (int dg = -1; dg <= 1; ++dg) {
                    const int gg = gate + dg;
                    if ((dr == 0 && dg == 0) || gg < 0 || gg >= ngates) continue;
                    const float v = raw[static_cast<std::size_t>(rr) * ngates + gg];
                    if (std::isnan(v)) continue;
                    double d = static_cast<double>(v) - raw[c];
                    d -= fold * std::round(d / fold);
                    sum_sq += d * d;
                    ++n;
                }
            }
            if (n < 3 || std::sqrt(sum_sq / n) > max_texture) grid[c] = kEmpty;
        }
    }

    // 1. Velocity band of every gate.
    auto band = [&](float v) {
        int b = static_cast<int>(std::floor((v + vn) / (2.0 * vn) * kIntervals));
        return std::clamp(b, 0, kIntervals - 1);
    };

    // 2. Connected regions of equal band (flood fill, azimuth wraps).
    std::vector<int> label(cells, -1);
    std::vector<std::size_t> stack;
    int nregions = 0;
    for (std::size_t c = 0; c < cells; ++c) {
        if (std::isnan(grid[c]) || label[c] >= 0) continue;
        const int b = band(grid[c]);
        label[c] = nregions;
        stack.push_back(c);
        while (!stack.empty()) {
            const std::size_t cur = stack.back();
            stack.pop_back();
            const int ray = static_cast<int>(cur / ngates);
            const int gate = static_cast<int>(cur % ngates);
            const std::size_t nbrs[4] = {
                static_cast<std::size_t>((ray + 1) % nrays) * ngates + gate,
                static_cast<std::size_t>((ray + nrays - 1) % nrays) * ngates + gate,
                gate + 1 < ngates ? cur + 1 : cur,
                gate > 0 ? cur - 1 : cur,
            };
            for (std::size_t n : nbrs) {
                if (n == cur || label[n] >= 0 || std::isnan(grid[n])) continue;
                if (band(grid[n]) != b) continue;
                label[n] = nregions;
                stack.push_back(n);
            }
        }
        ++nregions;
    }
    stats.regions = static_cast<std::size_t>(nregions);
    if (nregions == 0) return stats;

    // 3. Border statistics between regions (right and outward neighbours only,
    //    so each adjacent pair is counted once).
    std::unordered_map<std::uint64_t, Edge> edges;
    auto add_pair = [&](std::size_t a, std::size_t b) {
        if (std::isnan(grid[b])) return;
        int la = label[a], lb = label[b];
        if (la == lb) return;
        double d = static_cast<double>(grid[a]) - grid[b];
        if (la > lb) {
            std::swap(la, lb);
            d = -d;
        }
        Edge& e = edges[(static_cast<std::uint64_t>(la) << 32) | static_cast<std::uint32_t>(lb)];
        e.count += 1;
        e.diff_sum += d;
    };
    for (std::size_t c = 0; c < cells; ++c) {
        if (std::isnan(grid[c])) continue;
        ++stats.gates;
        const int ray = static_cast<int>(c / ngates);
        const int gate = static_cast<int>(c % ngates);
        add_pair(c, static_cast<std::size_t>((ray + 1) % nrays) * ngates + gate);
        if (gate + 1 < ngates) add_pair(c, c + 1);
    }

    // 4. Merge regions, always across the longest remaining border. Border
    //    statistics are re-totalled as regions merge, so a merged region is
    //    judged on all of its borders, not one (as Py-ART does).
    std::vector<std::unordered_map<int, Edge>> adj(nregions);  // sum = v_self - v_other
    for (const auto& [key, e] : edges) {
        const int a = static_cast<int>(key >> 32);
        const int b = static_cast<int>(key & 0xffffffffu);
        adj[a][b] = e;
        adj[b][a] = Edge{e.count, -e.diff_sum};
    }
    std::vector<std::vector<int>> members(nregions);
    std::vector<int> root_of(nregions);
    std::vector<double> region_shift(nregions, 0.0);
    for (int r = 0; r < nregions; ++r) {
        members[r].push_back(r);
        root_of[r] = r;
    }

    struct Candidate {
        std::int64_t count;
        int a, b;
        bool operator<(const Candidate& o) const {
            if (count != o.count) return count < o.count;
            return a != o.a ? a > o.a : b > o.b;  // deterministic order
        }
    };
    std::priority_queue<Candidate> queue;
    for (int a = 0; a < nregions; ++a) {
        for (const auto& [b, e] : adj[a]) {
            if (a < b) queue.push({e.count, a, b});
        }
    }

    while (!queue.empty()) {
        const Candidate top = queue.top();
        queue.pop();
        int a = top.a, b = top.b;
        if (root_of[a] != a || root_of[b] != b) continue;  // merged away
        auto it = adj[a].find(b);
        if (it == adj[a].end() || it->second.count != top.count) continue;  // stale

        // Absorb the region with fewer borders into the other.
        if (adj[b].size() > adj[a].size()) std::swap(a, b);
        const Edge border = adj[a][b];
        // Shift b by the fold multiple that cancels the mean jump a -> b.
        // A mean jump of more than three Nyquist intervals between touching
        // gates is not physical, so a single merge moves at most one fold.
        const double delta = fold * std::clamp(std::round((border.diff_sum / border.count) / fold), -1.0, 1.0);

        adj[a].erase(b);
        adj[b].erase(a);
        for (const auto& [c, e] : adj[b]) {
            // e.diff_sum = sum(v_b - v_c); shifting b adds delta per pair.
            const Edge moved{e.count, e.diff_sum + delta * e.count};
            Edge& ac = adj[a][c];
            ac.count += moved.count;
            ac.diff_sum += moved.diff_sum;
            auto& cmap = adj[c];
            cmap.erase(b);
            Edge& ca = cmap[a];
            ca.count = ac.count;
            ca.diff_sum = -ac.diff_sum;
            queue.push({ac.count, std::min(a, c), std::max(a, c)});
        }
        adj[b].clear();
        for (int m : members[b]) {
            region_shift[m] += delta;
            root_of[m] = a;
        }
        members[a].insert(members[a].end(), members[b].begin(), members[b].end());
        members[b].clear();
        root_of[b] = a;
    }

    // 5. Centre each merged area: shift so its gate-weighted mean is in [-Vn, Vn].
    std::vector<double> area_sum(nregions, 0.0);
    std::vector<std::int64_t> area_n(nregions, 0);
    for (std::size_t c = 0; c < cells; ++c) {
        if (std::isnan(grid[c])) continue;
        const int r = label[c];
        area_sum[root_of[r]] += grid[c] + region_shift[r];
        area_n[root_of[r]] += 1;
    }
    std::vector<double> recentre(nregions, 0.0);
    for (int r = 0; r < nregions; ++r) {
        if (area_n[r] > 0) recentre[r] = -fold * std::round(area_sum[r] / area_n[r] / fold);
    }
    std::vector<int> region_root = root_of;

    // 6. Local consistency: a gate further than Vn from the median of its
    //    5x5 neighbourhood (noise speckle joined to the wrong region) moves to
    //    the fold nearest that median.
    std::vector<float> unfolded(cells, kEmpty);
    for (std::size_t c = 0; c < cells; ++c) {
        if (std::isnan(grid[c])) continue;
        const int r = label[c];
        unfolded[c] = static_cast<float>(grid[c] + region_shift[r] + recentre[region_root[r]]);
    }
    // Clean gates need 6 clean neighbours to be overruled; noisy gates take
    // the fold nearest the median of at least 3 clean neighbours, else stay raw.
    std::vector<float> corrected(cells, kEmpty);
    std::vector<float> nbr;
    for (std::size_t c = 0; c < cells; ++c) {
        if (std::isnan(raw[c])) continue;
        const bool clean = !std::isnan(unfolded[c]);
        const float base = clean ? unfolded[c] : raw[c];
        corrected[c] = base;
        const int ray = static_cast<int>(c / ngates);
        const int gate = static_cast<int>(c % ngates);
        nbr.clear();
        for (int dr = -2; dr <= 2; ++dr) {
            const int rr = (ray + dr + nrays) % nrays;
            for (int dg = -2; dg <= 2; ++dg) {
                const int gg = gate + dg;
                if ((dr == 0 && dg == 0) || gg < 0 || gg >= ngates) continue;
                const float v = unfolded[static_cast<std::size_t>(rr) * ngates + gg];
                if (!std::isnan(v)) nbr.push_back(v);
            }
        }
        if (nbr.size() < (clean ? 6u : 3u)) continue;
        std::nth_element(nbr.begin(), nbr.begin() + nbr.size() / 2, nbr.end());
        const double median = nbr[nbr.size() / 2];
        const double k = std::round((median - base) / fold);
        if (k != 0.0) corrected[c] = static_cast<float>(base + k * fold);
    }

    // 7. Write the unfolded velocities back into the triplets.
    for (std::size_t t = 0; t < cell_of.size(); ++t) {
        const std::int64_t c = cell_of[t];
        if (c < 0) continue;
        const float v = corrected[static_cast<std::size_t>(c)];
        if (v != raw[static_cast<std::size_t>(c)]) ++stats.unfolded;
        sweep.bins[t * 3 + 2] = v;
    }
    return stats;
}

} // namespace sci::l2
