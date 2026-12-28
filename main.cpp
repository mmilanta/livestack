#include "bayer.hpp"
#include "dir_watcher.hpp"
#include "dso_catalog.hpp"
#include "focus.hpp"
#include "native_stack.hpp"
#include "nef_decode.hpp"
#include "plate_solver.hpp"
#include "star_db.hpp"
#include "viewer.hpp"

#include <QApplication>
#include <QMetaObject>
#include <QTimer>

#ifdef _OPENMP
#include <omp.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using SteadyClock = std::chrono::steady_clock;

static std::atomic<bool> g_running{true};

static void on_signal(int) {
    g_running = false;
}

struct Config {
    fs::path watch_dir;
    fs::path single_file;
    fs::path dark;
    fs::path flat;
    int bin = 1;
    bool shift_only = false;
    bool quality_filter = false;
    int max_misses = 1;
    int max_frames = 0;
    int rolling = 0;
    bool existing = false;
    float stretch = 0.20f;
    float clip = -2.8f;
    StretchMode stretch_mode = StretchMode::MTF;
    bool no_view = false;
    std::string target;
    double focal_mm = 0.0;
    double fov_deg = 0.0;
    double sensor_width_mm = 35.9;
    fs::path catalog_dir;
    bool no_solve = false;
};

static fs::path expand_user(const std::string &raw) {
    if (raw == "~" || (raw.size() >= 2 && raw[0] == '~' && raw[1] == '/')) {
        if (const char *home = std::getenv("HOME"))
            return fs::path(home) / raw.substr(raw.size() == 1 ? 1 : 2);
    }
    return fs::path(raw);
}

static void print_help(std::ostream &out) {
    out <<
R"(usage: livestack [-h] [--bin {1,2,4}] [--dark DARK] [--flat FLAT]
                 [--shift-only] [--quality-filter] [--max-misses MAX_MISSES]
                 [--max-frames MAX_FRAMES] [--rolling ROLLING] [--existing]
                 [--stretch TARGET] [--clip SIGMAS]
                 [--stretch-mode {mtf,asinh,log,linear}] [--no-view]
                 [--target DSO] [--focal MM] [--fov DEG]
                 [--sensor-width MM] [--catalog-dir DIR] [--no-solve]
                 [dir]

Watch a folder and live-stack incoming RGGB NEF images in C++ with Qt.

positional arguments:
  dir                   Folder to watch for incoming .nef images, or a single
                        existing .nef file to view and plate-solve
                        (default: ~/Documents/astro/stream)

options:
  -h, --help            Show this help message and exit

Stacking:
  --bin {1,2,4}         Pixel binning factor: 1=full sensor resolution,
                        2=2x2, 4=4x4 for speed (default: 1)
  --dark DARK           Master dark FITS file for live calibration
  --flat FLAT           Master flat FITS file for live calibration
  --shift-only          Shift-only alignment (faster on EQ mount)
  --quality-filter      Reject frames with degraded FWHM (>1.35x median) or
                        <50% star count (toggle live with F in viewer)

Reset & file handling:
  --max-misses N        After N consecutive misses, show the latest frame and
                        start a new stack (1=switch immediately, default: 1)
  --max-frames N        Reset stack after N frames (0=unlimited, default: 0)
  --rolling N           Keep only the newest N NEF files in watch folder
                        (0=keep all, default: 0)
  --existing            Process images already present in the folder on startup

Stretch & viewer:
  --stretch TARGET      AutoStretch target background (0.05-0.50, default: 0.20)
  --clip SIGMAS         Shadow clip in sigmas (default: -2.8)
  --stretch-mode MODE   Stretch curve: mtf, asinh, log, or linear (default: mtf)
  --no-view             Headless mode; do not open UI window, write live.ppm

Deep sky finder (plate solving):
  --target DSO          Target DSO to locate (e.g. M31, NGC7000, "Orion Nebula")
                        (can also pick live with T in viewer)
  --focal MM            Lens focal length hint in mm (optional; reads EXIF)
  --fov DEG             Horizontal FOV hint in degrees (overrides --focal/EXIF)
  --sensor-width MM     Sensor width in mm for --focal/EXIF (default: 35.9)
  --catalog-dir DIR     Directory containing stars.db and dso.tsv (default: data/)
  --no-solve            Disable plate solving
)";
}

static bool parse_args(int argc, char **argv, Config &cfg) {
    cfg.watch_dir = expand_user("~/Documents/astro/stream");
    bool got_dir = false;

    auto require_value = [&](int &i, const std::string &flag, std::string &val) -> bool {
        auto eq = flag.find('=');
        if (eq != std::string::npos) {
            val = flag.substr(eq + 1);
            return true;
        }
        if (i + 1 >= argc) {
            std::cerr << "livestack: error: " << flag << " requires a value\n";
            return false;
        }
        val = argv[++i];
        return true;
    };

    auto parse_int = [](const std::string &s, int &out) -> bool {
        try {
            size_t pos = 0;
            int v = std::stoi(s, &pos);
            if (pos != s.size()) return false;
            out = v;
            return true;
        } catch (...) {
            return false;
        }
    };

    auto parse_float = [](const std::string &s, float &out) -> bool {
        try {
            size_t pos = 0;
            float v = std::stof(s, &pos);
            if (pos != s.size() || !std::isfinite(v)) return false;
            out = v;
            return true;
        } catch (...) {
            return false;
        }
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string name = arg.substr(0, arg.find('='));
        std::string val;

        if (arg == "-h" || arg == "--help") {
            print_help(std::cout);
            std::exit(0);
        } else if (name == "--bin") {
            if (!require_value(i, arg, val) || !parse_int(val, cfg.bin)
                || (cfg.bin != 1 && cfg.bin != 2 && cfg.bin != 4)) {
                std::cerr << "livestack: error: --bin must be 1, 2, or 4\n";
                return false;
            }
        } else if (name == "--dark") {
            if (!require_value(i, arg, val)) return false;
            cfg.dark = expand_user(val);
        } else if (name == "--flat") {
            if (!require_value(i, arg, val)) return false;
            cfg.flat = expand_user(val);
        } else if (arg == "--shift-only") {
            cfg.shift_only = true;
        } else if (arg == "--quality-filter") {
            cfg.quality_filter = true;
        } else if (name == "--max-misses") {
            if (!require_value(i, arg, val) || !parse_int(val, cfg.max_misses) || cfg.max_misses < 1) {
                std::cerr << "livestack: error: --max-misses must be >= 1\n";
                return false;
            }
        } else if (name == "--max-frames") {
            if (!require_value(i, arg, val) || !parse_int(val, cfg.max_frames) || cfg.max_frames < 0) {
                std::cerr << "livestack: error: --max-frames must be >= 0\n";
                return false;
            }
        } else if (name == "--rolling") {
            if (!require_value(i, arg, val) || !parse_int(val, cfg.rolling) || cfg.rolling < 0) {
                std::cerr << "livestack: error: --rolling must be >= 0\n";
                return false;
            }
        } else if (arg == "--existing") {
            cfg.existing = true;
        } else if (name == "--stretch") {
            if (!require_value(i, arg, val) || !parse_float(val, cfg.stretch)
                || cfg.stretch <= 0.f || cfg.stretch >= 1.f) {
                std::cerr << "livestack: error: --stretch must be between 0 and 1\n";
                return false;
            }
        } else if (name == "--clip") {
            if (!require_value(i, arg, val) || !parse_float(val, cfg.clip)) {
                std::cerr << "livestack: error: invalid --clip value\n";
                return false;
            }
        } else if (name == "--stretch-mode") {
            if (!require_value(i, arg, val)) return false;
            if (val == "mtf") cfg.stretch_mode = StretchMode::MTF;
            else if (val == "asinh") cfg.stretch_mode = StretchMode::Asinh;
            else if (val == "log") cfg.stretch_mode = StretchMode::Log;
            else if (val == "linear") cfg.stretch_mode = StretchMode::Linear;
            else {
                std::cerr << "livestack: error: --stretch-mode must be mtf, asinh, log, or linear\n";
                return false;
            }
        } else if (arg == "--no-view") {
            cfg.no_view = true;
        } else if (name == "--target") {
            if (!require_value(i, arg, val)) return false;
            cfg.target = val;
        } else if (name == "--focal") {
            float v = 0.f;
            if (!require_value(i, arg, val) || !parse_float(val, v) || v <= 0.f) {
                std::cerr << "livestack: error: --focal must be > 0\n";
                return false;
            }
            cfg.focal_mm = double(v);
        } else if (name == "--fov") {
            float v = 0.f;
            if (!require_value(i, arg, val) || !parse_float(val, v) || v <= 0.5f || v >= 150.f) {
                std::cerr << "livestack: error: --fov must be between 0.5 and 150 degrees\n";
                return false;
            }
            cfg.fov_deg = double(v);
        } else if (name == "--sensor-width") {
            float v = 0.f;
            if (!require_value(i, arg, val) || !parse_float(val, v) || v <= 1.f || v >= 200.f) {
                std::cerr << "livestack: error: --sensor-width must be between 1 and 200 mm\n";
                return false;
            }
            cfg.sensor_width_mm = double(v);
        } else if (name == "--catalog-dir") {
            if (!require_value(i, arg, val)) return false;
            cfg.catalog_dir = expand_user(val);
        } else if (arg == "--no-solve") {
            cfg.no_solve = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "livestack: error: unrecognized option '" << arg << "'\n";
            return false;
        } else if (!got_dir) {
            cfg.watch_dir = expand_user(arg);
            got_dir = true;
        } else {
            std::cerr << "livestack: error: unexpected argument '" << arg << "'\n";
            return false;
        }
    }
    return true;
}

struct Calibration {
    ImageData dark, flat;
    std::vector<float> focus_green;
    std::vector<uint16_t> raw_buf;

    Calibration(const fs::path &dark_path, const fs::path &flat_path) {
        auto load = [](const fs::path &path, ImageData &img) {
            if (path.empty()) return;
            if (!load_fits(path.string(), img) || img.c != 1)
                throw std::runtime_error("Expected a single-plane master FITS: " + path.string());
        };
        load(dark_path, dark);
        load(flat_path, flat);
        for (auto &v : dark.planes[0]) v *= 65535.f;
        if (flat.w) {
            auto &values = flat.planes[0];
            double mean = std::accumulate(values.begin(), values.end(), 0.0) / values.size();
            if (!(mean > 0)) throw std::runtime_error("Empty master flat");
            float m = float(mean);
            for (auto &v : values) v = m / std::max(v, m * .01f);
        }
    }

    FocusStats decode(const fs::path &path, ImageData &img, double &seconds,
                      int bin, double sensor_width_mm, double &exif_fov_w_deg,
                      bool want_plate_stars = false) {
        NefRaw raw;
        int rc = raw.open_file(path.c_str());
        if (rc) throw std::runtime_error(libraw_strerror(rc));
        const auto &sz = raw.imgdata.sizes;
        const auto &color = raw.imgdata.color;
        const uint16_t *pixels = nullptr;
        int pitch = 0;
        if (try_fast_nikon_unpack(raw, path.string(), raw_buf, pitch)) {
            pixels = raw_buf.data();
        } else {
            rc = raw.unpack();
            if (rc) throw std::runtime_error(libraw_strerror(rc));
            pixels = raw.imgdata.rawdata.raw_image;
            pitch = sz.raw_pitch ? int(sz.raw_pitch / sizeof(*pixels)) : sz.raw_width;
        }
        const int W = sz.width & ~1, H = sz.height & ~1;
        if (!pixels || W < 32 || H < 32 || raw.COLOR(0,0) != 0 || raw.COLOR(1,1) != 2 ||
            !(raw.COLOR(0,1)&1) || !(raw.COLOR(1,0)&1))
            throw std::runtime_error("Expected RGGB NEF sensor data");
        for (const auto *master : {&dark, &flat})
            if (master->w && (master->w != W || master->h != H))
                throw std::runtime_error("Master dimensions differ from NEF");
        pixels += size_t(sz.top_margin) * pitch + sz.left_margin;
        seconds = raw.imgdata.other.shutter;

        exif_fov_w_deg = 0.0;
        const double fl35 = double(raw.imgdata.lens.FocalLengthIn35mmFormat);
        const double fl = double(raw.imgdata.other.focal_len);
        if (fl35 > 5.0 && fl35 < 5000.0) {
            exif_fov_w_deg = 2.0 * std::atan(36.0 / (2.0 * fl35)) * (180.0 / M_PI);
        } else if (fl > 5.0 && fl < 5000.0 && sensor_width_mm > 1.0) {
            exif_fov_w_deg = 2.0 * std::atan(sensor_width_mm / (2.0 * fl)) * (180.0 / M_PI);
        }
        const float black = color.black;
        const float limit = color.linear_max[1] > 0 ? color.linear_max[1] : color.maximum;
        auto sample = [&](int x, int y) {
            size_t k = size_t(y) * W + x;
            float offset = dark.w ? dark.planes[0][k] : black;
            float gain = flat.w ? flat.planes[0][k] : 1.f;
            return (pixels[size_t(y) * pitch + x] - offset) * gain / 65535.f;
        };
        const float *green = prepare_rggb(img, W, H, bin, focus_green, sample);
        FocusStats stats = measure_focus(green, W / 2, H / 2, [&](int x, int y, bool &clipped) {
            clipped |= limit > 0 && pixels[size_t(y) * pitch + x] >= .98f * limit;
            return sample(x, y);
        });
        if (want_plate_stars)
            stats.plate_stars = extract_plate_stars(green, W / 2, H / 2, 200);
        return stats;
    }
};

static std::string now_hms() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}

static std::string format_focus(int stars, double frame_fwhm, double stack_width) {
    char frame[32], stacked[32], buf[128];
    if (frame_fwhm > 0) std::snprintf(frame, sizeof(frame), "%.2f", frame_fwhm);
    else std::snprintf(frame, sizeof(frame), "—");
    if (stack_width > 0) std::snprintf(stacked, sizeof(stacked), "%.2f", stack_width);
    else std::snprintf(stacked, sizeof(stacked), "—");
    std::snprintf(buf, sizeof(buf), "%d stars · FWHM %s-frame %s-stack", stars, frame, stacked);
    return buf;
}

static std::string format_motion(double exposure, int matches, double rms) {
    char buf[160];
    if (matches > 0) {
        std::snprintf(buf, sizeof(buf),
                      "%.1fs exp · %d matches · RMS %.2f px",
                      exposure, matches, rms);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1fs exp", exposure);
    }
    return buf;
}

static std::string format_sky_radec(double ra_deg, double dec_deg) {
    double ra_h = std::fmod(ra_deg / 15.0 + 24.0, 24.0);
    int rh = int(ra_h);
    double rm = (ra_h - rh) * 60.0;
    char sign = (dec_deg < 0.0) ? '-' : '+';
    double ad = std::abs(dec_deg);
    int dd = int(ad);
    int dm = int(std::lround((ad - dd) * 60.0));
    if (dm == 60) { ++dd; dm = 0; }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%02dh%04.1fm %c%02d°%02d'", rh, rm, sign, dd, dm);
    return buf;
}

static fs::path find_catalog_dir(const Config &cfg, const char *argv0) {
    if (!cfg.catalog_dir.empty()) return fs::weakly_canonical(cfg.catalog_dir);
    std::vector<fs::path> candidates;
    std::error_code ec;
    if (argv0 && *argv0) {
        fs::path exe = fs::weakly_canonical(fs::path(argv0), ec);
        if (!ec && exe.has_parent_path()) {
            candidates.push_back(exe.parent_path() / "data");
            if (exe.parent_path().has_parent_path())
                candidates.push_back(exe.parent_path().parent_path() / "share" / "livestack");
        }
    }
    candidates.push_back(fs::current_path() / "data");
    for (const auto &dir : candidates) {
        if (fs::exists(dir / "stars.db", ec) || fs::exists(dir / "dso.tsv", ec))
            return dir;
    }
    return fs::current_path() / "data";
}

struct SharedTarget {
    std::mutex mtx;
    bool has_target = false;
    astro::DsoObject obj;

    void set(const astro::DsoObject *o) {
        std::lock_guard<std::mutex> lk(mtx);
        if (o) { has_target = true; obj = *o; }
        else { has_target = false; obj = {}; }
    }

    bool get(astro::DsoObject &out) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!has_target) return false;
        out = obj;
        return true;
    }
};

static void run_worker(const Config &cfg, Calibration &calibration,
                       const astro::StarDatabase &star_db,
                       SharedTarget &shared_target,
                       LiveStackWindow *win, std::atomic<bool> &reset_requested,
                       std::atomic<int> &desired_stretch,
                       std::atomic<bool> &desired_filter) {
    const fs::path live_preview = cfg.watch_dir / "live.ppm";
    StretchMode mode = static_cast<StretchMode>(desired_stretch.load());
    bool filter_on = desired_filter.load();

    std::unique_ptr<DirWatcher> watcher;
    bool single_file_pending = !cfg.single_file.empty();
    if (!single_file_pending) {
        watcher = std::make_unique<DirWatcher>(cfg.watch_dir, cfg.existing);
        if (!cfg.existing && watcher->skipped_initial() > 0) {
            std::cout << "Skipping " << watcher->skipped_initial()
                      << " existing files (pass --existing to stack them)." << std::endl;
        }
    }

    LiveStack stack;
    ImageData image;
    astro::PlateSolution stack_solution;
    bool stack_solve_tried = false;
    double last_solved_fov_w = 0.0;
    bool has_last_mtime = false;
    fs::file_time_type last_frame_mtime{};
    bool has_cadence = false;
    double cadence_s = 0.0;
    int total_dropped = 0;

    auto compute_fov_hint = [&](double exif_fov_w) -> double {
        if (cfg.fov_deg > 0.0) return cfg.fov_deg;
        if (cfg.focal_mm > 0.0)
            return 2.0 * std::atan(cfg.sensor_width_mm / (2.0 * cfg.focal_mm)) * (180.0 / M_PI);
        if (exif_fov_w > 0.0) return exif_fov_w;
        if (last_solved_fov_w > 0.0) return last_solved_fov_w;
        return 0.0;
    };

    auto count_queued = [&]() -> int { return watcher ? watcher->count_queued() : (single_file_pending ? 1 : 0); };

    auto timing_status = [&](double proc_s, int dropped_now, bool &is_slow, int &queued_now) {
        queued_now = count_queued();
        char buf[160];
        if (cfg.existing) {
            is_slow = false;
            std::snprintf(buf, sizeof(buf), "%.1fs/frame", proc_s);
            return std::string(buf);
        }
        is_slow = dropped_now > 0 || queued_now > 0 || (has_cadence && proc_s > cadence_s * 0.95);
        char rate[64];
        if (has_cadence)
            std::snprintf(rate, sizeof(rate), "%.1fs / %.1fs", proc_s, cadence_s);
        else
            std::snprintf(rate, sizeof(rate), "%.1fs/frame", proc_s);
        std::string s = is_slow ? (std::string("SLOW ") + rate) : std::string(rate);
        if (total_dropped > 0)
            s += " · dropped " + std::to_string(total_dropped);
        return s;
    };

    auto prune_rolling = [&]() {
        if (cfg.rolling <= 0) return;
        auto files = list_inputs(cfg.watch_dir);
        if (int(files.size()) <= cfg.rolling) return;
        for (size_t i = 0; i + size_t(cfg.rolling) < files.size(); ++i) {
            std::error_code ec;
            fs::remove(files[i].path, ec);
        }
    };

    auto perform_manual_reset = [&]() {
        int prev = stack.count;
        stack = LiveStack{};
        stack_solution = {};
        stack_solve_tried = false;
        total_dropped = 0;
        int q = count_queued();
        if (win) {
            QMetaObject::invokeMethod(win, [win, q]() {
                win->showReset(q);
            }, Qt::QueuedConnection);
        }
        std::cout << "[" << now_hms() << "] Manual reset (was " << prev << "f)" << std::endl;
    };

    auto handle_stretch_change = [&]() {
        StretchMode target = static_cast<StretchMode>(desired_stretch.load());
        if (target == mode) return;
        mode = target;
        std::cout << "[" << now_hms() << "] Stretch: "
                  << stretch_mode_name(mode) << std::endl;
        if (win && stack.count > 0) {
            QImage qimg(stack.mean.w, stack.mean.h, QImage::Format_RGB32);
            if (!qimg.isNull()) {
                stretch_rgb32(stack.mean, cfg.stretch, cfg.clip, mode,
                              qimg.bits(), size_t(qimg.bytesPerLine()));
                QMetaObject::invokeMethod(win, [win, img = std::move(qimg)]() mutable {
                    win->updateImage(std::move(img));
                }, Qt::QueuedConnection);
            }
        }
    };

    auto handle_filter_change = [&]() {
        bool target = desired_filter.load();
        if (target == filter_on) return;
        filter_on = target;
        std::cout << "[" << now_hms() << "] Quality filter: "
                  << (filter_on ? "ON" : "OFF") << std::endl;
    };

    if (!cfg.single_file.empty()) {
        std::cout << "Loading " << cfg.single_file.string() << "..." << std::endl;
    } else {
        std::cout << "Ready. Take pictures into the folder ("
                  << (win ? "[T]arget, [R]eset stack, [S]tretch, [F]ilter, [0] Reset, " : "")
                  << "Ctrl+C to quit)." << std::endl;
    }

    while (g_running) {
        if (reset_requested.exchange(false))
            perform_manual_reset();
        handle_stretch_change();
        handle_filter_change();

        InputEntry latest;
        int dropped_now = 0;
        if (!cfg.single_file.empty()) {
            if (!single_file_pending) {
                if (cfg.no_view) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            single_file_pending = false;
            std::error_code tec;
            latest = {fs::last_write_time(cfg.single_file, tec), cfg.single_file,
                      cfg.single_file.filename().string()};
        } else {
            if (!watcher->next(latest, dropped_now, 50, g_running))
                continue;
        }
        total_dropped += dropped_now;

        if (win) {
            QString fname = QString::fromStdString(latest.name);
            int q = count_queued();
            QMetaObject::invokeMethod(win, [win, fname, q]() {
                win->setIncoming(fname, q);
            }, Qt::QueuedConnection);
        }

        std::error_code mtec;
        auto frame_mtime = fs::last_write_time(latest.path, mtec);
        if (!mtec) {
            if (has_last_mtime) {
                double dt_in = std::chrono::duration<double>(frame_mtime - last_frame_mtime).count();
                if (dt_in > 0.3 && dt_in < 120.0) {
                    cadence_s = has_cadence ? (0.65 * cadence_s + 0.35 * dt_in) : dt_in;
                    has_cadence = true;
                }
            }
            last_frame_mtime = frame_mtime;
            has_last_mtime = true;
        }

        const auto t0 = SteadyClock::now();
        const std::string now = now_hms();

        if (cfg.max_frames > 0 && stack.count >= cfg.max_frames) {
            stack = LiveStack{};
            stack_solution = {};
            stack_solve_tried = false;
        }

        double seconds = 0;
        double exif_fov_w = 0;
        const bool need_plate_stars = !cfg.no_solve && star_db.loaded();
        FocusStats focus;
        try {
            focus = calibration.decode(latest.path, image, seconds, cfg.bin,
                                       cfg.sensor_width_mm, exif_fov_w, need_plate_stars);
        } catch (const std::runtime_error &error) {
            std::cerr << latest.path.string() << ": " << error.what() << std::endl;
            if (win) {
                int q = count_queued();
                QMetaObject::invokeMethod(win, [win, q]() {
                    win->setIdle("NEF decode failed", false, q, true);
                }, Qt::QueuedConnection);
            }
            continue;
        }

        if (reset_requested.exchange(false)) {
            perform_manual_reset();
            prune_rolling();
            continue;
        }

        handle_filter_change();
        Alignment a;
        std::string reject_reason;
        const std::string state = stack.add(image, focus.centroids, seconds,
                                            !cfg.shift_only, cfg.max_misses, a, cfg.bin,
                                            filter_on, focus.fwhm, focus.stars, &reject_reason);
        if (reset_requested.exchange(false)) {
            perform_manual_reset();
            prune_rolling();
            continue;
        }

        if (StretchMode target = static_cast<StretchMode>(desired_stretch.load()); target != mode) {
            mode = target;
            std::cout << "[" << now_hms() << "] Stretch: "
                      << stretch_mode_name(mode) << std::endl;
        }

        double stack_width = 0;
        bool solved_newly = false;
        bool solve_failed_now = false;
        double used_fov_hint = 0.0;
        size_t used_plate_stars = 0;
        QImage qimg;
        if (state != "SKIPPED" && state != "REJECTED") {
            if (state == "RESET" || stack.count == 1) {
                stack_solution = {};
                stack_solve_tried = false;
            }
            if (!cfg.no_solve && star_db.loaded() && !stack_solution.valid) {
                const int det_w = image.w * cfg.bin / 2;
                const int det_h = image.h * cfg.bin / 2;
                Stars solve_stars = !focus.plate_stars.empty() ? focus.plate_stars : focus.centroids;
                used_plate_stars = solve_stars.size();
                if (stack.count > 1 && a.matches > 0) {
                    // Map current frame's centroids back into Frame 1's reference coordinate system.
                    for (auto &pt : solve_stars) {
                        cv::Point2d d = pt - a.t;
                        pt = {a.c * d.x + a.s * d.y, -a.s * d.x + a.c * d.y};
                    }
                }
                astro::SolveOptions sopt;
                sopt.fov_hint_deg = compute_fov_hint(exif_fov_w);
                used_fov_hint = sopt.fov_hint_deg;
                stack_solve_tried = true;
                stack_solution = astro::solve_plate(star_db, solve_stars, det_w, det_h, sopt);
                if (stack_solution.valid) {
                    last_solved_fov_w = stack_solution.fov_w_deg;
                    solved_newly = true;
                } else {
                    solve_failed_now = true;
                }
            }

            stack_width = (cfg.bin == 1 && stack.count == 1)
                ? focus.fwhm
                : stack_fwhm(stack.mean, cfg.bin, calibration.focus_green);
            if (win) {
                qimg = QImage(stack.mean.w, stack.mean.h, QImage::Format_RGB32);
                if (qimg.isNull()) {
                    std::cerr << "Could not allocate preview image buffer\n";
                    continue;
                }
                stretch_rgb32(stack.mean, cfg.stretch, cfg.clip, mode,
                              qimg.bits(), size_t(qimg.bytesPerLine()));
            } else {
                if (!render_stretched_ppm(stack.mean, live_preview.string(),
                                          cfg.stretch, cfg.clip, mode)) {
                    std::cerr << "Could not write " << live_preview.string() << std::endl;
                    continue;
                }
            }
        }

        double proc_s = std::chrono::duration<double>(SteadyClock::now() - t0).count();
        bool slow = false;
        int queued = 0;
        std::string sub = timing_status(proc_s, dropped_now, slow, queued);
        std::string motion = format_motion(stack.exposure, a.matches, a.rms * 2);
        std::string status = motion + " · " + sub;
        std::string focus_str = format_focus(focus.stars, focus.fwhm, stack_width);

        if (win) {
            if (state == "SKIPPED") {
                QMetaObject::invokeMethod(win, [win, queued]() {
                    win->setIdle("alignment failed", false, queued, true);
                }, Qt::QueuedConnection);
            } else if (state == "REJECTED") {
                QString qmsg = QString::fromStdString("rejected (" + reject_reason + ") · " + sub);
                QMetaObject::invokeMethod(win, [win, qmsg, slow, queued]() {
                    win->setIdle(qmsg, slow, queued, false);
                }, Qt::QueuedConnection);
            } else {
                int cnt = stack.count;
                int stars = focus.stars;
                double ffwhm = focus.fwhm;
                bool is_reset = (state == "RESET");
                QString qfocus = QString::fromStdString(focus_str);
                QString qstatus = QString::fromStdString(status);
                astro::PlateSolution sol_copy = stack_solution;
                bool tried = stack_solve_tried;
                int bin_val = cfg.bin;
                QMetaObject::invokeMethod(win, [win, img = std::move(qimg), cnt, stars, ffwhm,
                                                qfocus, qstatus, slow, is_reset, queued,
                                                sol_copy, tried, bin_val]() mutable {
                    win->showFrame(std::move(img), cnt, stars, ffwhm, qfocus, qstatus,
                                   slow, is_reset, queued, sol_copy, tried, bin_val);
                }, Qt::QueuedConnection);
            }
        }

        if (state == "REJECTED") {
            std::cout << "[" << now << "] " << latest.name << " -> REJECTED (" << reject_reason
                      << "): kept " << stack.count << "f · " << sub
                      << " | " << queued << " in queue" << std::endl;
        } else {
            std::cout << "[" << now << "] " << latest.name << " -> " << state << ": "
                      << stack.count << "f · " << focus_str << " · " << status
                      << " | " << queued << " in queue" << std::endl;
            if (solved_newly) {
                std::cout << "  [Plate] " << format_sky_radec(stack_solution.ra_deg, stack_solution.dec_deg)
                          << " · FOV " << stack_solution.fov_w_deg << "°×" << stack_solution.fov_h_deg
                          << "° · " << stack_solution.matched_stars << " stars · RMS "
                          << stack_solution.rms_px << " px (" << stack_solution.solve_ms << " ms)";
                astro::DsoObject tgt;
                if (shared_target.get(tgt)) {
                    auto pr = stack_solution.project_sky(tgt.ra_deg, tgt.dec_deg);
                    if (pr.valid) {
                        std::cout << " | Target " << tgt.primary_label() << ": ";
                        if (pr.in_fov)
                            std::cout << "IN FOV (" << pr.sep_deg << "° from center)";
                        else
                            std::cout << pr.sep_deg << "° away (dir "
                                      << pr.dir_x << ", " << pr.dir_y << ")";
                    }
                }
                std::cout << std::endl;
            } else if (solve_failed_now) {
                std::cout << "  [Plate] unsolved (" << used_plate_stars << " bright stars, ";
                if (used_fov_hint > 0.0) std::cout << "fov_hint=" << used_fov_hint << "°";
                else std::cout << "blind";
                std::cout << ", " << stack_solution.solve_ms << " ms)" << std::endl;
            }
        }
        prune_rolling();
    }
}

int main(int argc, char **argv) {
#ifdef _OPENMP
    if (!std::getenv("OMP_NUM_THREADS")) omp_set_num_threads(4);
#endif

    Config cfg;
    if (!parse_args(argc, argv, cfg)) return 2;

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    try {
        std::error_code ec;
        if (fs::is_regular_file(cfg.watch_dir, ec) && !ec) {
            cfg.single_file = fs::weakly_canonical(cfg.watch_dir);
            cfg.watch_dir = cfg.single_file.parent_path();
        } else {
            fs::create_directories(cfg.watch_dir, ec);
            if (ec) {
                std::cerr << "Could not create watch directory " << cfg.watch_dir << ": " << ec.message() << '\n';
                return 1;
            }
            cfg.watch_dir = fs::weakly_canonical(cfg.watch_dir);
        }
        if (!cfg.dark.empty()) cfg.dark = fs::weakly_canonical(cfg.dark);
        if (!cfg.flat.empty()) cfg.flat = fs::weakly_canonical(cfg.flat);

        std::string resolution = (cfg.bin == 1)
            ? "full resolution"
            : (std::to_string(cfg.bin) + "×" + std::to_string(cfg.bin) + " binned");
        if (!cfg.single_file.empty()) {
            std::cout << "Opening single NEF (" << resolution << "): "
                      << cfg.single_file.string() << std::endl;
        } else {
            std::cout << "Starting native NEF stacker (" << resolution << ")... watching "
                      << cfg.watch_dir.string() << std::endl;
        }

        Calibration calibration(cfg.dark, cfg.flat);

        astro::StarDatabase star_db;
        astro::DsoCatalog dso_catalog;
        const fs::path cat_dir = find_catalog_dir(cfg, argv[0]);
        if (!cfg.no_solve) {
            std::string err;
            if (star_db.load((cat_dir / "stars.db").string(), &err)) {
                std::cout << "Loaded star database (" << star_db.header().num_stars
                          << " stars, " << star_db.header().num_patterns << " quads, FOV "
                          << star_db.header().min_fov_deg << "°–" << star_db.header().max_fov_deg
                          << "°)" << std::endl;
            } else {
                std::cerr << "Note: plate solving disabled (" << err << ")" << std::endl;
            }
        }
        {
            std::string err;
            if (dso_catalog.load((cat_dir / "dso.tsv").string(), &err)) {
                std::cout << "Loaded DSO catalog (" << dso_catalog.size() << " objects)" << std::endl;
            } else if (!cfg.target.empty()) {
                std::cerr << "livestack: error: cannot resolve --target '" << cfg.target
                          << "' (" << err << ")\n";
                return 2;
            }
        }

        SharedTarget shared_target;
        const astro::DsoObject *initial_target = nullptr;
        if (!cfg.target.empty()) {
            initial_target = dso_catalog.find_best(cfg.target);
            if (!initial_target) {
                std::cerr << "livestack: error: unknown DSO target '" << cfg.target << "'\n";
                return 2;
            }
            shared_target.set(initial_target);
            std::cout << "Target locked: " << initial_target->display_name()
                      << " (" << format_sky_radec(initial_target->ra_deg, initial_target->dec_deg)
                      << ")" << std::endl;
        }

        std::atomic<bool> reset_requested{false};
        std::atomic<int> desired_stretch{int(cfg.stretch_mode)};
        std::atomic<bool> desired_filter{cfg.quality_filter};

        if (cfg.no_view) {
            run_worker(cfg, calibration, star_db, shared_target, nullptr,
                       reset_requested, desired_stretch, desired_filter);
            std::cout << "\nStopping..." << std::endl;
            return 0;
        }

        int qt_argc = 1;
        char *qt_argv[] = {argv[0], nullptr};
        QApplication app(qt_argc, qt_argv);
        app.setApplicationName("LiveStack");

        LiveStackWindow win([&]() { reset_requested = true; },
                            [&](StretchMode m) { desired_stretch = int(m); },
                            cfg.stretch_mode,
                            [&](bool on) { desired_filter = on; },
                            cfg.quality_filter,
                            &dso_catalog,
                            [&](const astro::DsoObject *obj) {
                                shared_target.set(obj);
                                if (obj) {
                                    std::cout << "[" << now_hms() << "] Target: "
                                              << obj->display_name() << " ("
                                              << format_sky_radec(obj->ra_deg, obj->dec_deg)
                                              << ")" << std::endl;
                                } else {
                                    std::cout << "[" << now_hms() << "] Target cleared" << std::endl;
                                }
                            });
        win.setPlateSolvingAvailable(!cfg.no_solve && star_db.loaded());
        if (initial_target) win.setTarget(initial_target);
        win.setWaiting(QString("Watching %1 — waiting for images...")
                           .arg(QString::fromStdString(cfg.watch_dir.string())));
        win.show();

        QObject::connect(&app, &QApplication::aboutToQuit, []() { g_running = false; });

        QTimer sig_timer;
        QObject::connect(&sig_timer, &QTimer::timeout, &app, [&]() {
            if (!g_running) app.quit();
        });
        sig_timer.start(100);

        std::thread worker([&]() {
            run_worker(cfg, calibration, star_db, shared_target, &win,
                       reset_requested, desired_stretch, desired_filter);
        });

        int rc = app.exec();
        g_running = false;
        worker.join();
        std::cout << "\nStopping..." << std::endl;
        return rc;
    } catch (const std::exception &error) {
        std::cerr << "LiveStack failed: " << error.what() << '\n';
        return 1;
    }
}
