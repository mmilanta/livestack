#include "bayer.hpp"
#include "dir_watcher.hpp"
#include "focus.hpp"
#include "native_stack.hpp"
#include "nef_decode.hpp"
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
                 [dir]

Watch a folder and live-stack incoming RGGB NEF images in C++ with Qt.

positional arguments:
  dir                   Folder to watch for incoming .nef images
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

    FocusStats decode(const fs::path &path, ImageData &img, double &seconds, int bin) {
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
        const float black = color.black;
        const float limit = color.linear_max[1] > 0 ? color.linear_max[1] : color.maximum;
        auto sample = [&](int x, int y) {
            size_t k = size_t(y) * W + x;
            float offset = dark.w ? dark.planes[0][k] : black;
            float gain = flat.w ? flat.planes[0][k] : 1.f;
            return (pixels[size_t(y) * pitch + x] - offset) * gain / 65535.f;
        };
        const float *green = prepare_rggb(img, W, H, bin, focus_green, sample);
        return measure_focus(green, W / 2, H / 2, [&](int x, int y, bool &clipped) {
            clipped |= limit > 0 && pixels[size_t(y) * pitch + x] >= .98f * limit;
            return sample(x, y);
        });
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

static std::string format_motion(double exposure, double dx, double dy,
                                 double angle, int matches, double rms) {
    char buf[256];
    if (matches > 0) {
        std::snprintf(buf, sizeof(buf),
                      "%.1fs exp · rot %+.4f° · shift (%+.1f, %+.1f) px · %d matches · RMS %.2f px",
                      exposure, angle, dx, dy, matches, rms);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1fs exp", exposure);
    }
    return buf;
}

static void run_worker(const Config &cfg, Calibration &calibration,
                       LiveStackWindow *win, std::atomic<bool> &reset_requested,
                       std::atomic<int> &desired_stretch,
                       std::atomic<bool> &desired_filter) {
    const fs::path live_preview = cfg.watch_dir / "live.ppm";
    StretchMode mode = static_cast<StretchMode>(desired_stretch.load());
    bool filter_on = desired_filter.load();

    DirWatcher watcher(cfg.watch_dir, cfg.existing);
    if (!cfg.existing && watcher.skipped_initial() > 0) {
        std::cout << "Skipping " << watcher.skipped_initial()
                  << " existing files (pass --existing to stack them)." << std::endl;
    }

    LiveStack stack;
    ImageData image;
    bool has_last_mtime = false;
    fs::file_time_type last_frame_mtime{};
    bool has_cadence = false;
    double cadence_s = 0.0;
    int total_dropped = 0;

    auto count_queued = [&]() -> int { return watcher.count_queued(); };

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

    std::cout << "Ready. Take pictures into the folder ("
              << (win ? "[R]eset stack, [S]tretch, [F]ilter, [0] Reset, " : "")
              << "Ctrl+C to quit)." << std::endl;

    while (g_running) {
        if (reset_requested.exchange(false))
            perform_manual_reset();
        handle_stretch_change();
        handle_filter_change();

        InputEntry latest;
        int dropped_now = 0;
        if (!watcher.next(latest, dropped_now, 50, g_running))
            continue;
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

        if (cfg.max_frames > 0 && stack.count >= cfg.max_frames)
            stack = LiveStack{};

        double seconds = 0;
        FocusStats focus;
        try {
            focus = calibration.decode(latest.path, image, seconds, cfg.bin);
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
        QImage qimg;
        if (state != "SKIPPED" && state != "REJECTED") {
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

        cv::Point2d center((image.w * cfg.bin / 2 - 1) * .5, (image.h * cfg.bin / 2 - 1) * .5);
        auto shift = (a.map(center) - center) * 2;
        double angle = std::atan2(a.s, a.c) * 180.0 / CV_PI;

        double proc_s = std::chrono::duration<double>(SteadyClock::now() - t0).count();
        bool slow = false;
        int queued = 0;
        std::string sub = timing_status(proc_s, dropped_now, slow, queued);
        std::string motion = format_motion(stack.exposure, shift.x, shift.y, angle, a.matches, a.rms * 2);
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
                QMetaObject::invokeMethod(win, [win, img = std::move(qimg), cnt, stars, ffwhm,
                                                qfocus, qstatus, slow, is_reset, queued]() mutable {
                    win->showFrame(std::move(img), cnt, stars, ffwhm, qfocus, qstatus,
                                   slow, is_reset, queued);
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
        fs::create_directories(cfg.watch_dir, ec);
        if (ec) {
            std::cerr << "Could not create watch directory " << cfg.watch_dir << ": " << ec.message() << '\n';
            return 1;
        }
        cfg.watch_dir = fs::weakly_canonical(cfg.watch_dir);
        if (!cfg.dark.empty()) cfg.dark = fs::weakly_canonical(cfg.dark);
        if (!cfg.flat.empty()) cfg.flat = fs::weakly_canonical(cfg.flat);

        std::string resolution = (cfg.bin == 1)
            ? "full resolution"
            : (std::to_string(cfg.bin) + "×" + std::to_string(cfg.bin) + " binned");
        std::cout << "Starting native NEF stacker (" << resolution << ")... watching "
                  << cfg.watch_dir.string() << std::endl;

        Calibration calibration(cfg.dark, cfg.flat);
        std::atomic<bool> reset_requested{false};
        std::atomic<int> desired_stretch{int(cfg.stretch_mode)};
        std::atomic<bool> desired_filter{cfg.quality_filter};

        if (cfg.no_view) {
            run_worker(cfg, calibration, nullptr, reset_requested, desired_stretch, desired_filter);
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
                            cfg.quality_filter);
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
            run_worker(cfg, calibration, &win, reset_requested, desired_stretch, desired_filter);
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
