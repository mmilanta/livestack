#pragma once

#include "alignment.hpp"
#include "astro_render.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct QualityHistory {
    std::vector<double> fwhms;
    std::vector<int> star_counts;

    void clear() {
        fwhms.clear();
        star_counts.clear();
    }

    void record(double fwhm, int stars) {
        if (fwhm > 0) fwhms.push_back(fwhm);
        if (stars > 0) star_counts.push_back(stars);
    }

    double median_fwhm() const {
        if (fwhms.empty()) return 0;
        auto v = fwhms;
        auto mid = v.begin() + v.size() / 2;
        std::nth_element(v.begin(), mid, v.end());
        return *mid;
    }

    int median_stars() const {
        if (star_counts.empty()) return 0;
        auto v = star_counts;
        auto mid = v.begin() + v.size() / 2;
        std::nth_element(v.begin(), mid, v.end());
        return *mid;
    }

    bool should_reject(double fwhm, int stars, std::string &reason) const {
        const double mf = median_fwhm();
        if (mf > 0 && fwhm > mf * 1.35) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "FWHM %.2f > %.2f", fwhm, mf * 1.35);
            reason = buf;
            return true;
        }
        const int ms = median_stars();
        if (ms >= 10 && stars < ms / 2) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%d stars < %d", stars, ms / 2);
            reason = buf;
            return true;
        }
        return false;
    }
};

struct LiveStack {
    ImageData mean;
    std::vector<uint16_t> weights;
    Stars reference;
    QualityHistory quality;
    int count = 0, misses = 0;
    double exposure = 0;

    static void clamp_interval(double p0, double step, double hi_val, int &x_lo, int &x_hi) {
        if (std::abs(step) < 1e-12) {
            if (p0 < 0.0 || p0 > hi_val) x_hi = x_lo;
            return;
        }
        double a = -p0 / step;
        double b = (hi_val - p0) / step;
        if (a > b) std::swap(a, b);
        int lo = int(std::ceil(a)) - 1;
        int hi = int(std::floor(b)) + 2;
        if (lo > x_lo) x_lo = lo;
        if (hi < x_hi) x_hi = hi;
    }

    // Sample the original incoming frame once. Count valid contributions
    // separately at each pixel so rotating corners never introduce black data.
    void integrate(const ImageData &img, const Alignment &a) {
        const int w = img.w, h = img.h;
        const double w1 = w - 1, h1 = h - 1;
        const int w2 = w - 2, h2 = h - 2;

        std::vector<float> inv_w(size_t(std::min(count + 2, 65535)) + 1);
        for (size_t k = 1; k < inv_w.size(); ++k) inv_w[k] = 1.f / float(k);

        const float *__restrict s0 = img.planes[0].data();
        const float *__restrict s1 = img.planes[1].data();
        const float *__restrict s2 = img.planes[2].data();
        float *__restrict m0 = mean.planes[0].data();
        float *__restrict m1 = mean.planes[1].data();
        float *__restrict m2 = mean.planes[2].data();
        uint16_t *__restrict wts = weights.data();

        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; ++y) {
            const auto start = a.map({0., double(y)});
            int x_lo = 0, x_hi = w;
            clamp_interval(start.x, a.c, w1, x_lo, x_hi);
            clamp_interval(start.y, a.s, h1, x_lo, x_hi);
            while (x_lo < x_hi) {
                double u = start.x + a.c * x_lo, v = start.y + a.s * x_lo;
                if (u >= 0.0 && v >= 0.0 && u <= w1 && v <= h1) break;
                ++x_lo;
            }
            while (x_hi > x_lo) {
                double u = start.x + a.c * (x_hi - 1), v = start.y + a.s * (x_hi - 1);
                if (u >= 0.0 && v >= 0.0 && u <= w1 && v <= h1) break;
                --x_hi;
            }
            if (x_lo >= x_hi) continue;

            const size_t row = size_t(y) * w;
            float *__restrict d0 = m0 + row;
            float *__restrict d1 = m1 + row;
            float *__restrict d2 = m2 + row;
            uint16_t *__restrict wrow = wts + row;

            for (int x = x_lo; x < x_hi; ++x) {
                const double u = start.x + a.c * x;
                const double v = start.y + a.s * x;
                const int ix = std::min(int(u), w2);
                const int iy = std::min(int(v), h2);
                const float fx = float(u - ix), fy = float(v - iy);
                const float ifx = 1.f - fx, ify = 1.f - fy;
                const float w00 = ifx * ify, w01 = fx * ify;
                const float w10 = ifx * fy,  w11 = fx * fy;

                uint16_t nw = wrow[x] < 65535 ? uint16_t(wrow[x] + 1) : uint16_t(65535);
                wrow[x] = nw;
                const float alpha = inv_w[nw];

                const size_t off0 = size_t(iy) * w + ix;
                const size_t off1 = off0 + w;

                const float v0 = s0[off0]*w00 + s0[off0+1]*w01 + s0[off1]*w10 + s0[off1+1]*w11;
                const float v1 = s1[off0]*w00 + s1[off0+1]*w01 + s1[off1]*w10 + s1[off1+1]*w11;
                const float v2 = s2[off0]*w00 + s2[off0+1]*w01 + s2[off1]*w10 + s2[off1+1]*w11;

                d0[x] += (v0 - d0[x]) * alpha;
                d1[x] += (v1 - d1[x]) * alpha;
                d2[x] += (v2 - d2[x]) * alpha;
            }
        }
    }

    // Stars and the returned alignment always use the 2x2 detection grid.
    const char *add(const ImageData &img, const Stars &stars, double seconds,
                    bool rotate, int max_misses, Alignment &a, int bin = 1,
                    bool quality_filter = false, double frame_fwhm = 0,
                    int frame_stars = 0, std::string *reject_reason = nullptr) {
        a = {};
        if (count && img.w == mean.w && img.h == mean.h)
            a = register_stars(reference, stars, img.w*bin/2, img.h*bin/2, rotate);
        if (!a.matches) {
            if (count && ++misses < max_misses) return "SKIPPED";
            bool reset = count > 0;
            reference = stars;
            mean = img;
            weights.assign(size_t(img.w)*img.h, 1);
            quality.clear();
            quality.record(frame_fwhm, frame_stars);
            count = 1;
            misses = 0;
            exposure = seconds;
            return reset ? "RESET" : "STACKED";
        }
        if (quality_filter) {
            std::string reason;
            if (quality.should_reject(frame_fwhm, frame_stars, reason)) {
                if (reject_reason) *reject_reason = std::move(reason);
                return "REJECTED";
            }
        }
        Alignment sampling = a;
        if (bin != 2) {
            // Output pixel b is centered at detection coordinate (bin/2)*b + (bin-2)/4.
            const double alpha = bin * .5;
            const cv::Point2d delta((bin - 2) * .25, (bin - 2) * .25);
            sampling.t = (a.t + a.rotate(delta) - delta) * (1.0 / alpha);
        }
        integrate(img, sampling);
        quality.record(frame_fwhm, frame_stars);
        ++count;
        misses = 0;
        exposure += seconds;
        return "STACKED";
    }
};
