#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

struct InputEntry {
    fs::file_time_type mtime{};
    fs::path path;
    std::string name;
};

inline bool is_nef_extension(const fs::path &p) {
    std::string ext = p.extension().string();
    for (char &c : ext)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return ext == ".nef";
}

inline std::vector<InputEntry> list_inputs(const fs::path &watch_dir) {
    std::vector<InputEntry> files;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(watch_dir, ec)) {
        std::error_code fec;
        if (!entry.is_regular_file(fec) || fec) continue;
        const auto &p = entry.path();
        std::string name = p.filename().string();
        if (name.rfind("live.", 0) == 0 || !is_nef_extension(p)) continue;
        auto mt = entry.last_write_time(fec);
        if (fec) continue;
        files.push_back({mt, p, std::move(name)});
    }
    std::sort(files.begin(), files.end(), [](const InputEntry &a, const InputEntry &b) {
        if (a.mtime != b.mtime) return a.mtime < b.mtime;
        return a.name < b.name;
    });
    return files;
}

class DirWatcher {
public:
    static constexpr std::uintmax_t kMinNefBytes = 10000;

    DirWatcher(const fs::path &dir, bool process_existing)
        : watch_dir_(dir), process_existing_(process_existing) {
#ifdef __linux__
        // Arm inotify BEFORE scanning existing files so no arrival can slip through.
        ifd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (ifd_ >= 0) {
            wd_ = ::inotify_add_watch(ifd_, watch_dir_.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO);
            if (wd_ < 0) {
                ::close(ifd_);
                ifd_ = -1;
            }
        }
#endif
        auto initial = list_inputs(watch_dir_);
        if (process_existing_) {
            for (auto &e : initial) {
                if (queued_names_.insert(e.name).second)
                    ready_.push_back(std::move(e));
            }
        } else {
            skipped_initial_ = initial.size();
            for (const auto &e : initial) seen_.insert(e.name);
        }
    }

    ~DirWatcher() {
#ifdef __linux__
        if (ifd_ >= 0) ::close(ifd_);
#endif
    }

    DirWatcher(const DirWatcher &) = delete;
    DirWatcher &operator=(const DirWatcher &) = delete;

    bool using_inotify() const {
#ifdef __linux__
        return ifd_ >= 0;
#else
        return false;
#endif
    }

    size_t skipped_initial() const { return skipped_initial_; }

    int count_queued() {
        drain_events();
        if (!using_inotify()) {
            int q = 0;
            for (const auto &e : list_inputs(watch_dir_))
                if (!seen_.count(e.name)) ++q;
            return q;
        }
        return int(ready_.size());
    }

    // Waits up to timeout_ms for a completed NEF file.
    // On Linux with inotify, files arrive via IN_CLOSE_WRITE / IN_MOVED_TO
    // with zero wait_stable sleep (<1 ms wakeup).
    bool next(InputEntry &out, int &dropped_now, int timeout_ms, const std::atomic<bool> &running) {
        dropped_now = 0;
        if (using_inotify()) {
            drain_events();
            if (ready_.empty()) {
#ifdef __linux__
                struct pollfd pfd{ifd_, POLLIN, 0};
                int rc = ::poll(&pfd, 1, timeout_ms);
                if (rc > 0 && (pfd.revents & POLLIN))
                    drain_events();
#endif
            }
            if (ready_.empty()) return false;

            if (!process_existing_ && ready_.size() > 1) {
                dropped_now = int(ready_.size()) - 1;
                while (ready_.size() > 1) {
                    seen_.insert(ready_.front().name);
                    queued_names_.erase(ready_.front().name);
                    ready_.pop_front();
                }
            }
            out = std::move(ready_.front());
            ready_.pop_front();
            queued_names_.erase(out.name);
            seen_.insert(out.name);
            return true;
        }

        // Portable polling fallback (non-Linux or if inotify unavailable).
        std::vector<InputEntry> unseen;
        for (auto &e : list_inputs(watch_dir_))
            if (!seen_.count(e.name)) unseen.push_back(std::move(e));
        if (unseen.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
            return false;
        }
        if (!process_existing_ && unseen.size() > 1) {
            dropped_now = int(unseen.size()) - 1;
            for (size_t i = 0; i + 1 < unseen.size(); ++i)
                seen_.insert(unseen[i].name);
            out = std::move(unseen.back());
        } else {
            out = std::move(unseen.front());
        }
        seen_.insert(out.name);
        if (!process_existing_ && !wait_stable(out.path, running))
            return false;
        return true;
    }

private:
    void enqueue_if_ready(const std::string &name) {
        if (name.empty() || name.rfind("live.", 0) == 0) return;
        if (seen_.count(name) || queued_names_.count(name)) return;
        fs::path p = watch_dir_ / name;
        if (!is_nef_extension(p)) return;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec) || ec) return;
        auto sz = fs::file_size(p, ec);
        if (ec || sz <= kMinNefBytes) return;
        auto mt = fs::last_write_time(p, ec);
        if (ec) return;
        queued_names_.insert(name);
        ready_.push_back({mt, std::move(p), name});
    }

    void drain_events() {
#ifdef __linux__
        if (ifd_ < 0) return;
        alignas(struct inotify_event) char buf[8192];
        bool overflow = false;
        while (true) {
            ssize_t n = ::read(ifd_, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            const char *ptr = buf;
            while (ptr < buf + n) {
                const auto *ev = reinterpret_cast<const struct inotify_event *>(ptr);
                if (ev->mask & IN_Q_OVERFLOW) {
                    overflow = true;
                } else if (ev->len > 0 && !(ev->mask & IN_ISDIR)) {
                    enqueue_if_ready(std::string(ev->name));
                }
                ptr += sizeof(struct inotify_event) + ev->len;
            }
        }
        if (overflow) {
            for (auto &e : list_inputs(watch_dir_))
                enqueue_if_ready(e.name);
        }
#endif
    }

    static bool wait_stable(const fs::path &path, const std::atomic<bool> &running, double timeout_s = 10.0) {
        using Clock = std::chrono::steady_clock;
        const auto end = Clock::now() + std::chrono::duration<double>(timeout_s);
        std::uintmax_t last_sz = 0;
        bool have_last = false;
        int stable = 0;
        while (running && Clock::now() < end) {
            std::error_code ec;
            auto sz = fs::file_size(path, ec);
            if (ec) return false;
            if (sz > kMinNefBytes && have_last && sz == last_sz) {
                if (++stable >= 2) return true;
            } else {
                stable = 0;
            }
            last_sz = sz;
            have_last = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::error_code ec;
        return running && fs::exists(path, ec) && fs::file_size(path, ec) > kMinNefBytes;
    }

    fs::path watch_dir_;
    bool process_existing_ = false;
    size_t skipped_initial_ = 0;
    std::unordered_set<std::string> seen_;
    std::unordered_set<std::string> queued_names_;
    std::deque<InputEntry> ready_;
#ifdef __linux__
    int ifd_ = -1;
    int wd_ = -1;
#endif
};
