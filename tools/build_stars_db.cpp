#include "../star_db.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

using namespace astro;

namespace {

struct RawStar {
    double x, y, z;
    float mag;
};

struct ScaleConfig {
    double max_deg;
    double min_deg;
    double patch_rad_deg;
    int num_patches;
    int stars_per_patch;
    double double_sep_deg;
};

static std::vector<std::string> split_csv_line(const std::string &line) {
    std::vector<std::string> fields;
    std::string cur;
    bool in_quotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"') {
            in_quotes = !in_quotes;
        } else if (c == ',' && !in_quotes) {
            fields.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    fields.push_back(cur);
    return fields;
}

static std::vector<RawStar> load_hyg_csv(const std::string &path, double max_mag) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("Cannot open " + path);
    std::string line;
    if (!std::getline(in, line)) throw std::runtime_error("Empty CSV");

    auto header = split_csv_line(line);
    int col_id = -1, col_mag = -1, col_rarad = -1, col_decrad = -1;
    for (int i = 0; i < int(header.size()); ++i) {
        if (header[i] == "id") col_id = i;
        else if (header[i] == "mag") col_mag = i;
        else if (header[i] == "rarad") col_rarad = i;
        else if (header[i] == "decrad") col_decrad = i;
    }
    if (col_mag < 0 || col_rarad < 0 || col_decrad < 0)
        throw std::runtime_error("Missing required HYG columns (mag, rarad, decrad)");

    std::vector<RawStar> stars;
    stars.reserve(120000);
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto f = split_csv_line(line);
        if (int(f.size()) <= std::max({col_id, col_mag, col_rarad, col_decrad})) continue;
        if (col_id >= 0 && f[col_id] == "0") continue; // Skip Sol
        if (f[col_mag].empty() || f[col_rarad].empty() || f[col_decrad].empty()) continue;
        double mag = std::atof(f[col_mag].c_str());
        if (mag < -2.0 || mag > max_mag) continue;
        double ra = std::atof(f[col_rarad].c_str());
        double dec = std::atof(f[col_decrad].c_str());
        double cd = std::cos(dec);
        RawStar s;
        s.x = cd * std::cos(ra);
        s.y = cd * std::sin(ra);
        s.z = std::sin(dec);
        s.mag = float(mag);
        stars.push_back(s);
    }
    std::sort(stars.begin(), stars.end(), [](const RawStar &a, const RawStar &b) {
        return a.mag < b.mag;
    });
    return stars;
}

static std::vector<std::array<double, 3>> fibonacci_sphere(int n) {
    std::vector<std::array<double, 3>> pts(n);
    const double ga = M_PI * (3.0 - std::sqrt(5.0));
    for (int i = 0; i < n; ++i) {
        double y = 1.0 - (2.0 * (i + 0.5)) / n;
        double r = std::sqrt(std::max(0.0, 1.0 - y * y));
        double theta = ga * i;
        pts[i] = {std::cos(theta) * r, y, std::sin(theta) * r};
    }
    return pts;
}

static double chord_dist(const CatalogStar &a, const CatalogStar &b) {
    double dx = double(a.x) - double(b.x);
    double dy = double(a.y) - double(b.y);
    double dz = double(a.z) - double(b.z);
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

struct QuadKeyHash {
    size_t operator()(const std::array<uint16_t, 4> &q) const noexcept {
        uint64_t v = uint64_t(q[0]) | (uint64_t(q[1]) << 16)
                   | (uint64_t(q[2]) << 32) | (uint64_t(q[3]) << 48);
        v ^= v >> 33;
        v *= 0xff51afd7ed558ccdULL;
        v ^= v >> 33;
        return size_t(v);
    }
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::cerr << "usage: build_stars_db <hyg.csv> <out_stars.db>\n";
        return 1;
    }
    const std::string hyg_path = argv[1];
    const std::string out_path = argv[2];

    constexpr double kMaxCatalogMag = 9.5;
    constexpr uint32_t kNumBins = 50;
    constexpr uint32_t kGridN = 32;

    std::cout << "Loading HYG catalog from " << hyg_path << "...\n";
    auto raw = load_hyg_csv(hyg_path, kMaxCatalogMag);
    std::cout << "Loaded " << raw.size() << " stars (mag <= " << kMaxCatalogMag << ")\n";

    std::vector<CatalogStar> stars(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        stars[i] = {float(raw[i].x), float(raw[i].y), float(raw[i].z), raw[i].mag};
    }

    // Build cube-sphere spatial index over all catalog stars.
    const size_t num_cells = 6ull * kGridN * kGridN;
    std::vector<std::vector<uint32_t>> cell_lists(num_cells);
    for (uint32_t i = 0; i < uint32_t(stars.size()); ++i) {
        uint32_t c = cube_sphere_cell(stars[i].x, stars[i].y, stars[i].z, kGridN);
        cell_lists[c].push_back(i); // already sorted brightest-first
    }
    std::vector<uint32_t> cell_offsets(num_cells + 1, 0);
    std::vector<uint32_t> cell_stars;
    cell_stars.reserve(stars.size());
    for (size_t c = 0; c < num_cells; ++c) {
        cell_offsets[c] = uint32_t(cell_stars.size());
        cell_stars.insert(cell_stars.end(), cell_lists[c].begin(), cell_lists[c].end());
    }
    cell_offsets[num_cells] = uint32_t(cell_stars.size());

    auto query_cone_idx = [&](double bx, double by, double bz, double radius_rad,
                              int want, double double_sep_rad, uint32_t max_star_idx) {
        const double cell_pad = 1.5 / double(kGridN);
        const double cos_cell = std::cos(std::min(M_PI, radius_rad + cell_pad));
        const double cos_r = std::cos(std::min(M_PI, radius_rad));
        const double min_sep_chord = 2.0 * std::sin(0.5 * double_sep_rad);
        std::vector<uint32_t> cand;
        for (uint32_t face = 0; face < 6; ++face) {
            for (uint32_t iv = 0; iv < kGridN; ++iv) {
                for (uint32_t iu = 0; iu < kGridN; ++iu) {
                    double cx, cy, cz;
                    cube_cell_center(face, iu, iv, kGridN, cx, cy, cz);
                    if (cx * bx + cy * by + cz * bz < cos_cell) continue;
                    uint32_t cell = (face * kGridN + iv) * kGridN + iu;
                    for (uint32_t k = cell_offsets[cell]; k < cell_offsets[cell + 1]; ++k) {
                        uint32_t idx = cell_stars[k];
                        if (idx >= max_star_idx) break; // sorted ascending!
                        const auto &s = stars[idx];
                        if (double(s.x) * bx + double(s.y) * by + double(s.z) * bz >= cos_r)
                            cand.push_back(idx);
                    }
                }
            }
        }
        std::sort(cand.begin(), cand.end());
        std::vector<uint32_t> picked;
        picked.reserve(want);
        for (uint32_t idx : cand) {
            bool too_close = false;
            for (uint32_t prev : picked) {
                if (chord_dist(stars[idx], stars[prev]) < min_sep_chord) {
                    too_close = true;
                    break;
                }
            }
            if (!too_close) {
                picked.push_back(idx);
                if (int(picked.size()) >= want) break;
            }
        }
        return picked;
    };

    // Seven overlapping pattern scales matched to camera frame short-sides (~6° to ~65° FOV, 24mm–350mm).
    const std::vector<ScaleConfig> scales = {
        { 4.0,  0.85,  2.1, 4200, 7, 0.06},
        { 6.2,  1.4,   3.3, 1800, 7, 0.10},
        { 9.5,  2.2,   5.0,  900, 8, 0.16},
        {14.5,  3.5,   7.6,  420, 8, 0.24},
        {22.0,  5.5,  11.5,  180, 8, 0.38},
        {34.0,  8.5,  18.0,   80, 9, 0.60},
        {48.0, 14.0,  26.0,   40, 9, 0.90},
    };

    // Build quads using full uint32_t star indices so high-Galactic-latitude fields can use
    // stars down to mag 9.5; afterwards we remap all referenced pattern stars to indices [0..P-1]
    // so QuadEntry::s[4] stays compact 16-bit.
    struct RawQuad {
        uint32_t hash_key;
        uint32_t s[4];
        uint16_t max_chord;
        uint16_t scale_id;
    };
    struct U32QuadHash {
        size_t operator()(const std::array<uint32_t, 4> &q) const noexcept {
            uint64_t h = uint64_t(q[0]) * 0x9e3779b97f4a7c15ULL;
            h ^= uint64_t(q[1]) * 0xbf58476d1ce4e5b9ULL + (h << 6) + (h >> 2);
            h ^= uint64_t(q[2]) * 0x94d049bb133111ebULL + (h << 6) + (h >> 2);
            h ^= uint64_t(q[3]) * 0x517cc1b727220a95ULL + (h << 6) + (h >> 2);
            return size_t(h);
        }
    };

    const uint32_t all_stars_limit = uint32_t(stars.size());
    std::unordered_set<std::array<uint32_t, 4>, U32QuadHash> seen_quads;
    seen_quads.reserve(400000);
    std::vector<RawQuad> raw_patterns;
    raw_patterns.reserve(400000);

    for (size_t sc = 0; sc < scales.size(); ++sc) {
        const auto &cfg = scales[sc];
        const double min_chord = 2.0 * std::sin(0.5 * cfg.min_deg * M_PI / 180.0);
        const double max_chord = 2.0 * std::sin(0.5 * cfg.max_deg * M_PI / 180.0);
        const double rad = cfg.patch_rad_deg * M_PI / 180.0;
        const double dsep = cfg.double_sep_deg * M_PI / 180.0;

        auto patches = fibonacci_sphere(cfg.num_patches);
        size_t added_here = 0;

        for (const auto &pt : patches) {
            auto picked = query_cone_idx(pt[0], pt[1], pt[2], rad,
                                         cfg.stars_per_patch, dsep, all_stars_limit);
            const size_t m = picked.size();
            if (m < 4) continue;
            for (size_t i = 0; i < m; ++i) {
                for (size_t j = i + 1; j < m; ++j) {
                    for (size_t k = j + 1; k < m; ++k) {
                        for (size_t l = k + 1; l < m; ++l) {
                            std::array<uint32_t, 4> canonical = {
                                picked[i], picked[j], picked[k], picked[l]
                            };
                            std::sort(canonical.begin(), canonical.end());

                            struct PairD { int a, b; double d; };
                            PairD edges[6] = {
                                {0, 1, chord_dist(stars[canonical[0]], stars[canonical[1]])},
                                {0, 2, chord_dist(stars[canonical[0]], stars[canonical[2]])},
                                {0, 3, chord_dist(stars[canonical[0]], stars[canonical[3]])},
                                {1, 2, chord_dist(stars[canonical[1]], stars[canonical[2]])},
                                {1, 3, chord_dist(stars[canonical[1]], stars[canonical[3]])},
                                {2, 3, chord_dist(stars[canonical[2]], stars[canonical[3]])},
                            };
                            std::sort(edges, edges + 6, [](const PairD &p, const PairD &q) {
                                return p.d < q.d;
                            });
                            const double dmax = edges[5].d;
                            if (dmax < min_chord || dmax > max_chord) continue;
                            if (edges[0].d < 0.08 * dmax) continue;

                            if (!seen_quads.insert(canonical).second) continue;

                            int ia = edges[5].a, ib = edges[5].b;
                            int rem[2], rn = 0;
                            for (int idx = 0; idx < 4; ++idx)
                                if (idx != ia && idx != ib) rem[rn++] = idx;

                            RawQuad rq{};
                            uint32_t b[5];
                            for (int e = 0; e < 5; ++e) {
                                double r = edges[e].d / dmax;
                                int bin = int(std::floor(r * kNumBins));
                                b[e] = uint32_t(std::clamp(bin, 0, int(kNumBins) - 1));
                            }
                            rq.hash_key = pack_quad_key(b[0], b[1], b[2], b[3], b[4]);
                            rq.s[0] = canonical[ia];
                            rq.s[1] = canonical[ib];
                            rq.s[2] = canonical[rem[0]];
                            rq.s[3] = canonical[rem[1]];
                            rq.max_chord = encode_chord(dmax);
                            rq.scale_id = uint16_t(sc);
                            raw_patterns.push_back(rq);
                            ++added_here;
                        }
                    }
                }
            }
        }
        std::cout << "  Scale " << sc << " (" << cfg.min_deg << "°–" << cfg.max_deg
                  << "°): +" << added_here << " quads (total " << raw_patterns.size() << ")\n";
    }

    // Compact star array: place all stars referenced by patterns first (indices [0..P-1]),
    // followed by remaining catalog stars for full-frame verification.
    std::vector<uint8_t> used_in_pattern(stars.size(), 0);
    for (const auto &rq : raw_patterns)
        for (int t = 0; t < 4; ++t) used_in_pattern[rq.s[t]] = 1;

    std::vector<uint32_t> old_to_new(stars.size(), 0);
    std::vector<CatalogStar> reordered;
    reordered.reserve(stars.size());
    for (uint32_t i = 0; i < uint32_t(stars.size()); ++i) {
        if (used_in_pattern[i]) {
            old_to_new[i] = uint32_t(reordered.size());
            reordered.push_back(stars[i]);
        }
    }
    const uint32_t num_pattern_stars = uint32_t(reordered.size());
    if (num_pattern_stars > 65535u)
        throw std::runtime_error("Too many unique pattern stars (> 65535): " + std::to_string(num_pattern_stars));
    for (uint32_t i = 0; i < uint32_t(stars.size()); ++i) {
        if (!used_in_pattern[i]) {
            old_to_new[i] = uint32_t(reordered.size());
            reordered.push_back(stars[i]);
        }
    }
    stars.swap(reordered);

    // Rebuild cube-sphere spatial index with the compacted star indices (sorted brightest-first per cell).
    for (auto &cl : cell_lists) cl.clear();
    for (uint32_t i = 0; i < uint32_t(stars.size()); ++i) {
        uint32_t c = cube_sphere_cell(stars[i].x, stars[i].y, stars[i].z, kGridN);
        cell_lists[c].push_back(i);
    }
    cell_stars.clear();
    for (size_t c = 0; c < num_cells; ++c) {
        std::sort(cell_lists[c].begin(), cell_lists[c].end(),
                  [&](uint32_t a, uint32_t b) { return stars[a].mag < stars[b].mag; });
        cell_offsets[c] = uint32_t(cell_stars.size());
        cell_stars.insert(cell_stars.end(), cell_lists[c].begin(), cell_lists[c].end());
    }
    cell_offsets[num_cells] = uint32_t(cell_stars.size());

    std::vector<QuadEntry> patterns;
    patterns.reserve(raw_patterns.size());
    for (const auto &rq : raw_patterns) {
        QuadEntry qe{};
        qe.hash_key = rq.hash_key;
        for (int t = 0; t < 4; ++t) qe.s[t] = uint16_t(old_to_new[rq.s[t]]);
        qe.max_chord = rq.max_chord;
        qe.scale_id = rq.scale_id;
        patterns.push_back(qe);
    }

    // Build open-addressing hash table (load factor <= 0.52).
    uint32_t hash_size = 1u << 16;
    while (double(patterns.size()) / double(hash_size) > 0.52) hash_size <<= 1;

    std::vector<QuadEntry> table(hash_size);
    for (auto &slot : table) slot.hash_key = kEmptyQuadKey;

    const uint32_t mask = hash_size - 1;
    uint64_t total_probes = 0;
    uint32_t max_probe = 0;
    for (const auto &qe : patterns) {
        uint32_t slot = hash_quad_key(qe.hash_key) & mask;
        uint32_t probes = 1;
        while (table[slot].hash_key != kEmptyQuadKey) {
            slot = (slot + 1) & mask;
            ++probes;
        }
        table[slot] = qe;
        total_probes += probes;
        if (probes > max_probe) max_probe = probes;
    }

    StarDbHeader hdr{};
    std::memcpy(hdr.magic, kStarDbMagic, 8);
    hdr.version = kStarDbVersion;
    hdr.num_stars = uint32_t(stars.size());
    hdr.num_pattern_stars = num_pattern_stars;
    hdr.hash_size = hash_size;
    hdr.num_patterns = uint32_t(patterns.size());
    hdr.num_bins = kNumBins;
    hdr.min_fov_deg = 5.0f;
    hdr.max_fov_deg = 60.0f;
    hdr.grid_n = kGridN;

    std::ofstream out(out_path, std::ios::binary);
    if (!out) throw std::runtime_error("Cannot open output " + out_path);
    out.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char *>(stars.data()),
              std::streamsize(stars.size() * sizeof(CatalogStar)));
    out.write(reinterpret_cast<const char *>(cell_offsets.data()),
              std::streamsize(cell_offsets.size() * sizeof(uint32_t)));
    out.write(reinterpret_cast<const char *>(cell_stars.data()),
              std::streamsize(cell_stars.size() * sizeof(uint32_t)));
    const size_t pos = size_t(out.tellp());
    const size_t aligned = (pos + 15ull) & ~15ull;
    if (aligned > pos) {
        char zeros[16]{};
        out.write(zeros, std::streamsize(aligned - pos));
    }
    out.write(reinterpret_cast<const char *>(table.data()),
              std::streamsize(table.size() * sizeof(QuadEntry)));
    out.close();

    const double mb = double(aligned + table.size() * sizeof(QuadEntry)) / (1024.0 * 1024.0);
    std::cout << "Wrote " << out_path << " (" << mb << " MB)\n"
              << "  Stars: " << hdr.num_stars << " (" << num_pattern_stars << " unique pattern stars)\n"
              << "  Patterns: " << hdr.num_patterns << " / " << hash_size
              << " slots (load " << (100.0 * hdr.num_patterns / hash_size)
              << "%, avg probes " << (double(total_probes) / std::max<size_t>(1, patterns.size()))
              << ", max probe " << max_probe << ")\n";
    return 0;
}
