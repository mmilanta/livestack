#include "native_stack.hpp"
#include "bayer.hpp"
#include "dir_watcher.hpp"
#include "dso_catalog.hpp"
#include "focus.hpp"
#include "nef_decode.hpp"
#include "plate_solver.hpp"
#include "star_db.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

static Stars field(unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> pos(40, 470);
    Stars stars;
    for (int i = 0; i < 100; ++i) stars.emplace_back(pos(rng), pos(rng));
    return stars;
}

static ImageData image(float value, int side = 512) {
    ImageData img{side, side, 3, {}};
    for (auto &p : img.planes) p.assign(img.w * img.h, value);
    return img;
}

static void check_bayer() {
    // Different linear gradients per channel are exactly recoverable inside.
    auto value = [](int ch, int x, int y) { return float(100*ch + (ch+1)*x + 10*y); };
    auto sample = [&](int x, int y) { return value((x&1)+(y&1), x, y); };
    ImageData full, bin2, bin4;
    std::vector<float> scratch_full, scratch_bin2, scratch_bin4;
    auto green_full = prepare_rggb(full, 8, 6, 1, scratch_full, sample);
    auto green_bin2 = prepare_rggb(bin2, 8, 6, 2, scratch_bin2, sample);
    auto green_bin4 = prepare_rggb(bin4, 8, 6, 4, scratch_bin4, sample);
    assert(full.w == 8 && full.h == 6);
    assert(bin2.w == 4 && bin2.h == 3);
    assert(bin4.w == 2 && bin4.h == 1);
    for (int i = 0; i < 12; ++i) {
        int x = 2*(i%4), y = 2*(i/4);
        assert(bin2.planes[0][i] == sample(x,y));
        assert(bin2.planes[2][i] == sample(x+1,y+1));
        assert(green_bin2[i] == .5f*(sample(x+1,y) + sample(x,y+1)));
        assert(green_bin2[i] == green_full[i]);
        assert(green_bin2[i] == green_bin4[i]);
    }
    for (int x = 0; x < 2; ++x) {
        for (int ch = 0; ch < 3; ++ch) {
            float expected = .25f * (bin2.planes[ch][2*x] + bin2.planes[ch][2*x+1]
                                   + bin2.planes[ch][4+2*x] + bin2.planes[ch][4+2*x+1]);
            assert(std::abs(bin4.planes[ch][x] - expected) < 1e-5f);
        }
    }
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) {
            assert(full.planes[(x&1)+(y&1)][8*y+x] == sample(x,y));
            if (x && x < 7 && y && y < 5)
                for (int c = 0; c < 3; ++c)
                    assert(full.planes[c][8*y+x] == value(c,x,y));
        }
    }
    assert(full.planes[2][0] == sample(1,1));
    assert(full.planes[0][47] == sample(6,4));

    // Odd Bayer-block width (10x8 -> w=5, bw=2, bh=2) populates full focus_green too.
    ImageData odd_w;
    std::vector<float> scratch_odd;
    auto green_odd = prepare_rggb(odd_w, 10, 8, 4, scratch_odd, sample);
    assert(odd_w.w == 2 && odd_w.h == 2);
    for (int by = 0; by < 4; ++by)
        for (int bx = 0; bx < 5; ++bx)
            assert(green_odd[by*5+bx] == .5f*(sample(2*bx+1, 2*by) + sample(2*bx, 2*by+1)));

    bool rejected = false;
    try {
        prepare_rggb(bin4, 8, 6, 3, scratch_bin4, sample);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    assert(rejected);
}

static void check_stack_focus() {
    std::vector<float> scratch;
    for (int bin : {1, 2, 4}) {
        auto mean = image(.01f, 256/bin);
        assert(stack_fwhm(mean, bin, scratch) == 0);
        // Sample a Gaussian star on each grid with the same sensor-space width.
        auto widths = (bin == 4) ? std::vector<double>{6.8, 7.6} : std::vector<double>{3.8, 4.6};
        for (double width : widths) {
            double sigma = width / 2.35482;
            for (int y = 0; y < mean.h; ++y) {
                for (int x = 0; x < mean.w; ++x) {
                    double dx = bin*x - 128.3, dy = bin*y - 129.1;
                    mean.planes[1][y*mean.w+x] = .01 + .2*std::exp(-(dx*dx+dy*dy)/(2*sigma*sigma));
                }
            }
            assert(std::abs(stack_fwhm(mean, bin, scratch) - width) < .03);
        }
    }
}

static void check_stretch_stride() {
    // Non-4-multiple width (5 px => 15 bytes/row) with 4-byte-aligned QImage stride (16 bytes).
    ImageData img{5, 3, 3, {}};
    for (int ch = 0; ch < 3; ++ch) {
        img.planes[ch].resize(15);
        for (int i = 0; i < 15; ++i) img.planes[ch][i] = 0.05f + 0.01f * i;
    }
    const size_t stride = 16;
    std::vector<unsigned char> buf(stride * img.h, 0xA5);
    std::vector<unsigned char> buf32(size_t(img.w) * 4 * img.h, 0);
    for (StretchMode mode : {StretchMode::MTF, StretchMode::Asinh, StretchMode::Log, StretchMode::Linear}) {
        std::fill(buf.begin(), buf.end(), 0xA5);
        stretch_rgb(img, 0.20f, -2.8f, mode, buf.data(), stride);
        stretch_rgb32(img, 0.20f, -2.8f, mode, buf32.data(), size_t(img.w) * 4);
        for (int y = 0; y < img.h; ++y) {
            assert(buf[y * stride + 15] == 0xA5); // padding byte untouched
            assert(buf[y * stride + 0] <= buf[y * stride + 12]); // monotonic across row
            const auto *row = reinterpret_cast<const unsigned int *>(buf32.data() + size_t(y) * img.w * 4);
            assert((row[0] >> 24) == 0xFFu);
            assert(((row[0] >> 16) & 0xFFu) == buf[y * stride + 0]);
            assert(((row[0] >> 8) & 0xFFu) == buf[y * stride + 1]);
            assert((row[0] & 0xFFu) == buf[y * stride + 2]);
        }
    }
}

static void check_nikon_lossless() {
    auto test_bps = [](int bps, const uint8_t *tree, const NikonLosslessTables &tbl) {
        // Build encoder table from the same Nikon Huffman tree.
        uint32_t codes[16]{};
        uint8_t lens[16]{};
        uint32_t code = 0;
        int sym_idx = 0;
        for (int len = 1; len <= 16; ++len) {
            for (int i = 0; i < tree[len - 1]; ++i) {
                uint8_t sym = tree[16 + sym_idx++];
                codes[sym] = code++;
                lens[sym] = uint8_t(len);
            }
            code <<= 1;
        }

        const int W = 16, H = 8;
        const uint16_t max_val = uint16_t((1u << bps) - 1u);
        std::vector<uint16_t> expected(W * H);
        // Mix small noise, zero diffs, and full-range jumps to exercise both fast12 and slow paths.
        std::mt19937 rng(bps);
        std::uniform_int_distribution<int> small(-20, 20);
        for (int r = 0; r < H; ++r) {
            for (int c = 0; c < W; ++c) {
                if ((r + c) % 11 == 0) expected[r * W + c] = max_val;
                else if ((r + c) % 13 == 0) expected[r * W + c] = 0;
                else expected[r * W + c] = uint16_t(std::clamp(600 + small(rng), 0, int(max_val)));
            }
        }

        uint16_t init_vpred[2][2] = {{512, 512}, {512, 512}};
        int32_t vpred[2][2] = {{512, 512}, {512, 512}};
        std::vector<uint8_t> stream;
        uint64_t acc = 0;
        int acc_bits = 0;
        auto push_bits = [&](uint32_t val, int nbits) {
            if (nbits == 0) return;
            acc = (acc << nbits) | (val & ((1u << nbits) - 1u));
            acc_bits += nbits;
            while (acc_bits >= 8) {
                acc_bits -= 8;
                stream.push_back(uint8_t((acc >> acc_bits) & 0xFFu));
            }
        };
        auto encode_diff = [&](int32_t diff) {
            int nbits = 0;
            int32_t mag = std::abs(diff);
            while (mag > 0) { ++nbits; mag >>= 1; }
            push_bits(codes[nbits], lens[nbits]);
            if (nbits > 0) {
                uint32_t enc = diff > 0 ? uint32_t(diff) : uint32_t(diff + ((1 << nbits) - 1));
                push_bits(enc, nbits);
            }
        };

        for (int r = 0; r < H; ++r) {
            int32_t h0 = expected[r * W + 0];
            int32_t h1 = expected[r * W + 1];
            encode_diff(h0 - vpred[r & 1][0]); vpred[r & 1][0] = h0;
            encode_diff(h1 - vpred[r & 1][1]); vpred[r & 1][1] = h1;
            for (int c = 2; c < W; c += 2) {
                int32_t n0 = expected[r * W + c];
                int32_t n1 = expected[r * W + c + 1];
                encode_diff(n0 - h0); h0 = n0;
                encode_diff(n1 - h1); h1 = n1;
            }
        }
        if (acc_bits > 0)
            stream.push_back(uint8_t((acc << (8 - acc_bits)) & 0xFFu));

        std::vector<uint16_t> decoded(W * H, 0);
        assert(decode_nikon_lossless_stream(tbl, stream.data(), stream.size(),
                                            init_vpred, W, H, bps, decoded.data()));
        assert(decoded == expected);

        // Truncated stream must be rejected cleanly so caller falls back to LibRaw.
        assert(!decode_nikon_lossless_stream(tbl, stream.data(), stream.size() / 4,
                                             init_vpred, W, H, bps, decoded.data()));
    };

    static constexpr uint8_t kTree12[29] = {
        0,1,4,2,3,1,2,0,0,0,0,0,0,0,0,0,
        5,4,6,3,7,2,8,1,9,0,10,11,12
    };
    static constexpr uint8_t kTree14[31] = {
        0,1,4,2,2,3,1,2,0,0,0,0,0,0,0,0,
        7,6,8,5,9,4,10,3,11,12,2,0,1,13,14
    };
    test_bps(12, kTree12, nikon_lossless_tables_12());
    test_bps(14, kTree14, nikon_lossless_tables_14());
}

static void check_dir_watcher() {
    fs::path tmp = fs::temp_directory_path() / ("livestack_watch_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    auto write_file = [](const fs::path &p, size_t nbytes) {
        std::ofstream f(p, std::ios::binary);
        std::string payload(nbytes, 'X');
        f.write(payload.data(), std::streamsize(payload.size()));
    };

    // Pre-existing file should be skipped in live mode.
    write_file(tmp / "old.nef", 12000);
    DirWatcher live(tmp, false);
#ifdef __linux__
    assert(live.using_inotify());
#endif
    assert(live.skipped_initial() == 1);

    std::atomic<bool> running{true};
    InputEntry got;
    int dropped = 0;

    // Non-NEF, live.*, and tiny files must be ignored.
    write_file(tmp / "ignore.txt", 12000);
    write_file(tmp / "live.nef", 12000);
    write_file(tmp / "tiny.nef", 100);
    assert(!live.next(got, dropped, 20, running));

    // Rewriting tiny.nef to >10 KB must be picked up immediately via IN_CLOSE_WRITE.
    std::chrono::steady_clock::time_point closed_at;
    std::thread writer([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        write_file(tmp / "tiny.nef", 16000);
        closed_at = std::chrono::steady_clock::now();
    });
    assert(live.next(got, dropped, 1000, running));
    auto woke_at = std::chrono::steady_clock::now();
    writer.join();
    double wake_ms = std::chrono::duration<double, std::milli>(woke_at - closed_at).count();
    assert(got.name == "tiny.nef" && dropped == 0);
    assert(wake_ms < 50.0);

    // Atomic rename (IN_MOVED_TO) + live drop of older queued files.
    fs::path staging = tmp / "staged.tmp";
    write_file(staging, 16000);
    fs::rename(staging, tmp / "frame1.nef");
    write_file(tmp / "frame2.nef", 16000);
    assert(live.next(got, dropped, 500, running));
    assert(got.name == "frame2.nef" && dropped == 1);

    // --existing mode delivers pre-existing files without dropping.
    DirWatcher replay(tmp, true);
    int seen_count = 0;
    while (replay.next(got, dropped, 10, running)) {
        assert(dropped == 0);
        ++seen_count;
    }
    assert(seen_count == 4); // old, tiny, frame1, frame2

    fs::remove_all(tmp);
    std::cout << "DirWatcher inotify wakeup latency: " << wake_ms << " ms\n";
}

static void check_dso_and_plate_solver() {
    astro::DsoCatalog cat;
    std::string err;
    assert(cat.load("data/dso.tsv", &err));
    assert(cat.size() > 10000);

    const auto *m31 = cat.find_best("M31");
    assert(m31 && m31->messier == "M31" && m31->id == "NGC224");
    assert(cat.find_best("m 031") == m31);
    assert(cat.find_best("NGC 0224") == m31);
    assert(cat.find_best("andromeda galaxy") == m31);

    const auto *m42 = cat.find_best("Orion Nebula");
    assert(m42 && m42->messier == "M42");
    const auto *m45 = cat.find_best("Pleiades");
    assert(m45 && m45->messier == "M45");
    const auto *hh = cat.find_best("Horsehead");
    assert(hh && hh->id == "B33");
    assert(!cat.search("").empty());
    assert(cat.search("zzzz_nonexistent_object_xyz").empty());

    astro::StarDatabase db;
    assert(db.load("data/stars.db", &err));
    assert(db.loaded() && db.header().num_stars > 50000 && db.header().num_patterns > 100000);

    const int W = 3690, H = 2464;
    const double cx = (W - 1) * 0.5, cy = (H - 1) * 0.5;
    auto make_attitude = [](double ra_deg, double dec_deg, double roll_deg) {
        double ra = ra_deg * M_PI / 180.0;
        double dec = dec_deg * M_PI / 180.0;
        double roll = roll_deg * M_PI / 180.0;
        cv::Vec3d b(std::cos(dec) * std::cos(ra), std::cos(dec) * std::sin(ra), std::sin(dec));
        cv::Vec3d n(-std::sin(dec) * std::cos(ra), -std::sin(dec) * std::sin(ra), std::cos(dec));
        cv::Vec3d e(-std::sin(ra), std::cos(ra), 0.0);
        double cr = std::cos(roll), sr = std::sin(roll);
        cv::Vec3d x_cam = (-e) * cr + (-n) * sr; // roll=0 => West is +x (right)
        cv::Vec3d y_cam = -(-e) * sr + (-n) * cr; // roll=0 => South is +y (down), North is -y (up)
        return cv::Matx33d(
            x_cam[0], x_cam[1], x_cam[2],
            y_cam[0], y_cam[1], y_cam[2],
            b[0],     b[1],     b[2]);
    };

    std::mt19937 rng(2026);
    std::normal_distribution<double> pnoise(0.0, 0.5);
    std::normal_distribution<double> mnoise(0.0, 0.3);
    std::uniform_real_distribution<double> u01(0.0, 1.0);

    auto synth_frame = [&](const cv::Matx33d &R, double focal_mm, double k1) {
        double fov_w = 2.0 * std::atan(35.9 / (2.0 * focal_mm)) * 180.0 / M_PI;
        double f_px = 0.5 * W / std::tan(0.5 * fov_w * M_PI / 180.0);
        cv::Vec3d bore(R(2, 0), R(2, 1), R(2, 2));
        std::vector<uint32_t> cone;
        db.query_cone(bore[0], bore[1], bore[2],
                      std::atan(0.55 * std::hypot(W, H) / f_px), 350, cone);
        struct Det { double mag; cv::Point2d p; };
        std::vector<Det> dets;
        for (uint32_t idx : cone) {
            const auto &s = db.stars()[idx];
            cv::Vec3d v = R * cv::Vec3d(s.x, s.y, s.z);
            if (v[2] <= 0.1) continue;
            double xn = v[0] / v[2], yn = v[1] / v[2];
            double dist = 1.0 + k1 * (xn * xn + yn * yn);
            double px = cx + f_px * dist * xn + pnoise(rng);
            double py = cy + f_px * dist * yn + pnoise(rng);
            if (px < 10 || px > W - 10 || py < 10 || py > H - 10) continue;
            if (u01(rng) < 0.10) continue;
            dets.push_back({s.mag + mnoise(rng), {px, py}});
        }
        for (int s = 0; s < 6; ++s)
            dets.push_back({5.0 + u01(rng) * 3.5, {u01(rng) * W, u01(rng) * H}});
        std::sort(dets.begin(), dets.end(), [](const Det &a, const Det &b) { return a.mag < b.mag; });
        if (dets.size() > 200) dets.resize(200);
        Stars out;
        for (auto &d : dets) out.push_back(d.p);
        return std::make_pair(out, f_px);
    };

    // 1. Point 2.5 deg East and 1.2 deg South of M31 with 37 deg camera roll at 135mm (M31 is IN FOV).
    {
        auto R = make_attitude(m31->ra_deg + 2.5, m31->dec_deg - 1.2, 37.0);
        auto [stars, f_px] = synth_frame(R, 135.0, 0.004);
        astro::SolveOptions opt;
        auto sol = astro::solve_plate(db, stars, W, H, opt); // blind solve!
        assert(sol.valid);
        assert(sol.matched_stars >= 20);
        assert(std::abs(sol.fov_w_deg - 15.15) < 0.15);

        auto proj = sol.project_sky(m31->ra_deg, m31->dec_deg);
        assert(proj.valid && proj.in_fov);
        cv::Vec3d v_true = R * astro::PlateSolution::radec_to_vec(m31->ra_deg, m31->dec_deg);
        double true_px = cx + f_px * (v_true[0] / v_true[2]);
        double true_py = cy + f_px * (v_true[1] / v_true[2]);
        assert(std::hypot(proj.px - true_px, proj.py - true_py) < 4.0);
    }

    // 2. Point 18 deg East of M31 upright (roll=0) at 50mm: M31 is West => arrow must point RIGHT (+x).
    {
        auto R = make_attitude(m31->ra_deg + 25.0, m31->dec_deg, 0.0);
        auto [stars, f_px] = synth_frame(R, 135.0, -0.01);
        astro::SolveOptions opt;
        opt.fov_hint_deg = 15.1;
        auto sol = astro::solve_plate(db, stars, W, H, opt);
        assert(sol.valid);
        auto proj = sol.project_sky(m31->ra_deg, m31->dec_deg);
        assert(proj.valid && !proj.in_fov);
        assert(proj.dir_x > 0.90);
        assert(proj.sep_deg > 16.0 && proj.sep_deg < 22.0);
    }

    // 3. Point 20 deg South of M42 upright (roll=0) at 50mm: M42 is North => arrow must point UP (-y).
    {
        auto R = make_attitude(m42->ra_deg, m42->dec_deg - 25.0, 0.0);
        auto [stars, f_px] = synth_frame(R, 50.0, -0.015);
        astro::SolveOptions opt;
        auto sol = astro::solve_plate(db, stars, W, H, opt); // blind wide-angle solve!
        assert(sol.valid);
        auto proj = sol.project_sky(m42->ra_deg, m42->dec_deg);
        assert(proj.valid && !proj.in_fov);
        assert(proj.dir_y < -0.98 && std::abs(proj.dir_x) < 0.08);
        assert(std::abs(proj.sep_deg - 25.0) < 0.2);

        // Opposite-hemisphere target (>90 deg away) still produces a valid unit arrow vector.
        auto far_proj = sol.project_sky(std::fmod(m42->ra_deg + 140.0, 360.0), 40.0);
        assert(far_proj.valid && !far_proj.in_fov);
        assert(far_proj.sep_deg > 100.0);
        assert(std::abs(std::hypot(far_proj.dir_x, far_proj.dir_y) - 1.0) < 1e-6);
    }

    // 4. Random non-sky star field must NOT false-solve.
    {
        Stars bogus;
        for (int i = 0; i < 80; ++i)
            bogus.emplace_back(u01(rng) * W, u01(rng) * H);
        astro::SolveOptions opt;
        opt.timeout_ms = 120.0;
        auto sol = astro::solve_plate(db, bogus, W, H, opt);
        assert(!sol.valid);
    }

    // 5. Detection-grid to display-grid coordinate conversion matches native_stack.hpp.
    auto p_b2 = astro::PlateSolution::det_to_display(100.0, 200.0, 2);
    assert(std::abs(p_b2.x - 100.0) < 1e-9 && std::abs(p_b2.y - 200.0) < 1e-9);
    auto p_b1 = astro::PlateSolution::det_to_display(100.0, 200.0, 1);
    assert(std::abs(p_b1.x - 200.5) < 1e-9 && std::abs(p_b1.y - 400.5) < 1e-9);
    auto p_b4 = astro::PlateSolution::det_to_display(100.0, 200.0, 4);
    assert(std::abs(p_b4.x - 49.75) < 1e-9 && std::abs(p_b4.y - 99.75) < 1e-9);

    // 6. Saturated bright stars + vignetting: measure_focus drops flat-topped clipped
    //    bright stars, while extract_plate_stars recovers them in true brightness order.
    {
        const int gw = 1200, gh = 800;
        const double gcx = (gw - 1) * 0.5, gcy = (gh - 1) * 0.5;
        auto R = make_attitude(m31->ra_deg + 1.5, m31->dec_deg - 1.0, 22.0);
        double fov_w = 15.15;
        double f_px = 0.5 * gw / std::tan(0.5 * fov_w * M_PI / 180.0);

        std::vector<float> green(size_t(gw) * gh, 0.f);
        std::normal_distribution<float> gnoise(0.f, 0.002f);
        // Strong radial vignetting (2x brighter in center than corners)
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                double dx = (x - gcx) / gcx, dy = (y - gcy) / gcy;
                double r2 = dx * dx + dy * dy;
                float bg = float(0.055 * (1.0 - 0.35 * std::min(1.0, r2 * 0.5)));
                green[size_t(y) * gw + x] = std::max(0.f, bg + gnoise(rng));
            }
        }
        cv::Vec3d bore(R(2, 0), R(2, 1), R(2, 2));
        std::vector<uint32_t> cone;
        db.query_cone(bore[0], bore[1], bore[2],
                      std::atan(0.55 * std::hypot(gw, gh) / f_px), 300, cone);
        for (uint32_t idx : cone) {
            const auto &s = db.stars()[idx];
            cv::Vec3d v = R * cv::Vec3d(s.x, s.y, s.z);
            if (v[2] <= 0.1) continue;
            double px = gcx + f_px * (v[0] / v[2]);
            double py = gcy + f_px * (v[1] / v[2]);
            if (px < 12 || px >= gw - 12 || py < 12 || py >= gh - 12) continue;
            // Bright stars (mag < 6.8) saturate heavily with flat clipped cores!
            double peak = 0.8 * std::pow(10.0, -0.4 * (s.mag - 6.8));
            double sigma = 1.6 + std::max(0.0, (7.0 - double(s.mag)) * 0.35);
            int rad = std::min(18, int(std::ceil(sigma * 3.5)));
            for (int dy = -rad; dy <= rad; ++dy) {
                int y = int(std::lround(py)) + dy;
                if (y < 0 || y >= gh) continue;
                for (int dx = -rad; dx <= rad; ++dx) {
                    int x = int(std::lround(px)) + dx;
                    if (x < 0 || x >= gw) continue;
                    double d2 = (x - px) * (x - px) + (y - py) * (y - py);
                    float add = float(peak * std::exp(-d2 / (2.0 * sigma * sigma)));
                    float &pix = green[size_t(y) * gw + x];
                    pix = std::min(0.25f, pix + add); // hard saturation ceiling at 0.25!
                }
            }
        }
        Stars plate_stars = extract_plate_stars(green.data(), gw, gh, 200);
        assert(plate_stars.size() >= 30);
        astro::SolveOptions opt;
        auto sol = astro::solve_plate(db, plate_stars, gw, gh, opt); // blind solve!
        assert(sol.valid);
        assert(sol.matched_stars >= 20);
        auto proj = sol.project_sky(m31->ra_deg, m31->dec_deg);
        assert(proj.valid && proj.in_fov);
    }
}

int main() {
    check_bayer();
    check_stack_focus();
    check_stretch_stride();
    check_nikon_lossless();
    check_dir_watcher();
    check_dso_and_plate_solver();
    auto ref = field(1);
    cv::Point2d center(255.5, 255.5);
    for (double degrees : {0., .005, -1.5, 6., 90., -152.}) {
        double angle = degrees*CV_PI/180;
        Alignment target;
        target.c = std::cos(angle);
        target.s = std::sin(angle);
        target.t = center - target.rotate(center) + cv::Point2d(5.1, -3.2);
        Stars input;
        for (auto p : ref) input.push_back(target.map(p));
        // Change brightness order, drop stars and introduce unrelated detections.
        std::shuffle(input.begin(), input.end(), std::mt19937(2));
        input.resize(80);
        auto other = field(3);
        input.insert(input.begin(), other.begin(), other.begin()+10);
        Alignment fit = register_stars(ref, input, 512, 512);
        assert(fit.matches >= 80);
        for (auto p : ref) assert(cv::norm(fit.map(p) - target.map(p)) < .1);
        if (!degrees)
            assert(register_stars(ref, input, 512, 512, false).matches >= 80);
    }
    assert(!register_stars(ref, field(5), 512, 512).matches);
    assert(!register_stars(ref, {}, 512, 512).matches);

    // 2x2 binned stacking, coverage, skip and reset.
    LiveStack stack;
    Alignment fit;
    auto first = image(1);
    assert(std::string(stack.add(first, ref, 30, true, 2, fit, 2)) == "STACKED");
    auto second = image(3);
    Stars moved;
    // A reference point (x,y) moves to (511-y+4,x) in the new frame.
    for (auto p : ref) moved.emplace_back(515-p.y,p.x);
    second.planes[1][100*512+315] = 9;
    assert(std::string(stack.add(second, moved, 30, true, 2, fit, 2)) == "STACKED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(stack.mean.planes[1][200*512+100] == 5);
    assert(stack.mean.planes[0][200*512+100] == 2);
    assert(stack.mean.planes[0][0] == 1 && stack.weights[0] == 1);
    // A missed match leaves the stack intact. Repeated misses reset the reference.
    fit = {};
    assert(std::string(stack.add(second, {}, 10, true, 2, fit, 2)) == "SKIPPED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(std::string(stack.add(second, {}, 10, true, 2, fit, 2)) == "RESET");
    assert(stack.count == 1 && stack.exposure == 10);

    // At the default threshold a new field immediately replaces the old
    // preview, and the next matching frame accumulates on the new field.
    LiveStack automatic;
    auto next_field = field(5);
    automatic.add(first, ref, 30, true, 1, fit, 2);
    assert(std::string(automatic.add(second, next_field, 10, true, 1, fit, 2)) == "RESET");
    assert(automatic.count == 1 && automatic.mean.planes[1] == second.planes[1]);
    assert(std::string(automatic.add(first, next_field, 10, true, 1, fit, 2)) == "STACKED");
    assert(automatic.count == 2 && automatic.exposure == 20);
    assert(automatic.mean.planes[1][100*512+315] == 5);

    // Default bin=1 (full sensor resolution): (x,y) maps to (1031-y,x).
    LiveStack full;
    auto frame = image(1, 1024);
    full.add(frame, ref, 30, true, 2, fit);
    frame.planes[1][200*1024+631] = 9;
    full.add(frame, moved, 30, true, 2, fit);
    assert(full.count == 2 && full.mean.planes[1][400*1024+200] == 5);
    assert(cv::norm(fit.map({100,200}) - cv::Point2d(315,100)) < 1e-6);

    // 4x4 binned stacking: (x,y) maps to (257-y,x).
    LiveStack bin4;
    auto small1 = image(1, 256);
    auto small2 = image(3, 256);
    small2.planes[1][50*256+157] = 9;
    assert(std::string(bin4.add(small1, ref, 30, true, 2, fit, 4)) == "STACKED");
    assert(std::string(bin4.add(small2, moved, 30, true, 2, fit, 4)) == "STACKED");
    assert(bin4.count == 2 && bin4.exposure == 60);
    assert(bin4.mean.planes[1][100*256+50] == 5);
    assert(bin4.mean.planes[0][100*256+50] == 2);
    assert(bin4.mean.planes[0][0] == 1 && bin4.weights[0] == 1);

    // Quality filter: rejects FWHM spikes and star-count drops without incrementing
    // slew misses, while still allowing slews to a new sparser field to reset.
    {
        LiveStack qstack;
        Alignment qfit;
        std::string reason;
        auto q1 = image(1, 512);
        auto q2 = image(9, 512);
        assert(std::string(qstack.add(q1, ref, 30, true, 1, qfit, 2, true, 3.0, 100, &reason)) == "STACKED");
        // Blurry frame (FWHM 5.0 > 1.35 * 3.0) -> REJECTED, stack untouched, misses still 0.
        assert(std::string(qstack.add(q2, ref, 30, true, 1, qfit, 2, true, 5.0, 100, &reason)) == "REJECTED");
        assert(qstack.count == 1 && qstack.misses == 0 && qstack.mean.planes[0][0] == 1);
        assert(reason.find("FWHM") != std::string::npos);
        // Cloudy frame (30 stars < 50% of 100) -> REJECTED, stack untouched.
        reason.clear();
        assert(std::string(qstack.add(q2, ref, 30, true, 1, qfit, 2, true, 3.1, 30, &reason)) == "REJECTED");
        assert(qstack.count == 1 && qstack.misses == 0);
        assert(reason.find("stars") != std::string::npos);
        // With filter OFF, blurry frame is accepted as normal.
        assert(std::string(qstack.add(q2, ref, 30, true, 1, qfit, 2, false, 5.0, 100, &reason)) == "STACKED");
        assert(qstack.count == 2);
        // Slewing to a sparser field still triggers RESET even with filter ON.
        assert(std::string(qstack.add(q1, next_field, 10, true, 1, qfit, 2, true, 3.2, 20, &reason)) == "RESET");
        assert(qstack.count == 1 && qstack.exposure == 10);
    }

    std::cout << "Native Bayer, bin 1/2/4, focus, rotation, interpolation, coverage, quality filter, plate solver, DSO catalog and reset tests passed\n";
}
