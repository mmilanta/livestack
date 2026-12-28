#pragma once

#include "alignment.hpp"
#include "astro_render.hpp"
#include <array>

struct FocusStats {
    int stars = 0;
    double fwhm = 0;  // Median of fitted widths in original sensor pixels.
    Stars centroids;  // Unsaturated peaks for focus & frame-to-frame alignment.
    Stars plate_stars; // Bright stars including saturated/wide-halo stars for plate solving.
};

// Detect on the same half-size green grid in all modes. Fit at the original
// green sites unless the stack itself only has one sample per Bayer block.
enum class FocusGrid { Frame, FullStack, BinnedStack };

template<FocusGrid Grid = FocusGrid::Frame, class Pixel>
static FocusStats measure_focus(const float *green, int w, int h, Pixel sample, int step = 2) {
    constexpr bool binned = Grid == FocusGrid::BinnedStack;
    float sky, noise;
    compute_stats(green, size_t(w) * h, sky, noise);
    std::vector<double> widths;
    struct Peak { double flux; cv::Point2d center; };
    std::vector<Peak> peaks;
    const float thresh9 = sky + 9 * noise;
    const float hmin9 = 9 * noise;
    const float hmin25 = 25 * noise;

    #pragma omp parallel
    {
        std::vector<double> local_widths;
        std::vector<Peak> local_peaks;
        #pragma omp for schedule(dynamic, 32) nowait
        for (int y = 5; y < h - 5; ++y) {
            for (int x = 5; x < w - 5; ++x) {
                const float *p = green + size_t(y) * w + x;
                const float v0 = *p;
                if (v0 < thresh9) continue;
                if (p[-1] >= v0 || p[1] >= v0 || p[-w] >= v0 || p[w] >= v0) continue;
                bool peak = true;
                for (int j = -2; j <= 2 && peak; ++j)
                    for (int i = -2; i <= 2; ++i)
                        if ((i || j) && p[j*w+i] >= v0) { peak = false; break; }
                if (!peak) continue;

                // Estimate local sky on a square ring and reject nearby blends.
                std::array<float, 32> ring;
                int n = 0;
                for (int j = -4; j <= 4; ++j)
                    for (int i = -4; i <= 4; ++i)
                        if (std::max(std::abs(i), std::abs(j)) == 4)
                            ring[n++] = p[j*w+i];
                std::nth_element(ring.begin(), ring.begin()+16, ring.end());
                const float bg = ring[16], height = v0 - bg;
                if (height < hmin9 || *std::max_element(ring.begin(), ring.end()) > bg + .5f * height)
                    continue;

                // Integrated brightness gives more stable rankings than the peak
                // value. Exclude isolated hot pixels which do not move with stars.
                cv::Point2d moment{};
                double flux = 0;
                for (int j = -2; j <= 2; ++j) {
                    for (int i = -2; i <= 2; ++i) {
                        double v = std::max(0.f, p[j*w+i] - bg - 2*noise);
                        flux += v;
                        moment += cv::Point2d(i,j)*v;
                    }
                }
                if (flux < 1.35*height) continue;
                if constexpr (Grid == FocusGrid::Frame)
                    local_peaks.push_back({flux, cv::Point2d(x,y) + moment*(1.0/flux)});
                if (height < hmin25) continue;

                // The log of an elliptical Gaussian is quadratic. Fit that surface
                // with signal weighting, ignoring the noisy wings and clipped stars.
                cv::Matx<double,6,6> normal = cv::Matx<double,6,6>::zeros();
                cv::Vec<double,6> rhs = cv::Vec<double,6>::all(0);
                int used = 0;
                bool clipped = false;
                constexpr int lo = binned ? -2 : -4, hi = binned ? 2 : 5;
                for (int j = lo; j <= hi; ++j) {
                    for (int i = lo; i <= hi; ++i) {
                        if (!binned && (i+j)%2 == 0) continue;  // RGGB green sites
                        double v = (binned ? sample(x+i, y+j, clipped)
                                           : sample(2*x+i, 2*y+j, clipped)) - bg;
                        if (v < .08 * height) continue;
                        // Express all fits in sensor pixels.
                        const double a = binned ? step*i : i - .5;
                        const double b = binned ? step*j : j - .5;
                        const cv::Vec<double,6> f(1, a, b, -.5*a*a, -a*b, -.5*b*b);
                        const double weight = v/height;
                        normal += (f * f.t()) * weight;
                        rhs += f * (weight * std::log(weight));
                        ++used;
                    }
                }
                if (clipped || used < 8) continue;
                cv::Vec<double,6> fit;
                if (!cv::solve(normal, rhs, fit, cv::DECOMP_CHOLESKY)) continue;
                const double mid = .5*(fit[3]+fit[5]);
                const double spread = std::hypot(.5*(fit[3]-fit[5]), fit[4]);
                if (mid <= spread) continue;
                const double minor = 2.35482 / std::sqrt(mid + spread);
                const double major = 2.35482 / std::sqrt(mid - spread);
                if (minor >= 1.4 && major <= 8 && minor >= .4*major)
                    local_widths.push_back(.5*(minor+major));
            }
        }
        #pragma omp critical
        {
            widths.insert(widths.end(), local_widths.begin(), local_widths.end());
            peaks.insert(peaks.end(), local_peaks.begin(), local_peaks.end());
        }
    }
    FocusStats result;
    if (!widths.empty()) {
        auto middle = widths.begin() + widths.size()/2;
        std::nth_element(widths.begin(), middle, widths.end());
        result.stars = int(widths.size());
        result.fwhm = *middle;
    }
    const size_t count = std::min<size_t>(200, peaks.size());
    std::partial_sort(peaks.begin(), peaks.begin()+count, peaks.end(),
                      [](const Peak &a, const Peak &b) { return a.flux > b.flux; });
    for (size_t i = 0; i < count; ++i) result.centroids.push_back(peaks[i].center);
    return result;
}

// Extract bright stars for plate solving directly from the half-size green grid.
// Unlike measure_focus (which rejects clipped/wide-halo stars to keep FWHM accurate),
// this removes local vignetting/sky gradients and extracts saturated bright stars via
// connected components ranked by integrated halo flux, so bright catalog stars (mag 1-8)
// are preserved in true brightness order even on deep 15-60s exposures.
inline Stars extract_plate_stars(const float *green, int w, int h, size_t max_stars = 200) {
    Stars out;
    if (!green || w < 32 || h < 32) return out;

    // 1. Estimate local background & noise on a coarse tile grid (removes vignetting/gradients).
    const int gx = 24, gy = 16;
    std::vector<float> tile_bg(size_t(gx * gy), 0.f);
    std::vector<float> tile_sig(size_t(gx * gy), 0.f);
    std::vector<float> all_sigs;
    all_sigs.reserve(size_t(gx * gy));

    #pragma omp parallel
    {
        std::vector<float> samples;
        samples.reserve(1024);
        #pragma omp for schedule(static)
        for (int ty = 0; ty < gy; ++ty) {
            int y0 = (ty * h) / gy;
            int y1 = ((ty + 1) * h) / gy;
            for (int tx = 0; tx < gx; ++tx) {
                int x0 = (tx * w) / gx;
                int x1 = ((tx + 1) * w) / gx;
                samples.clear();
                const int step = std::max(1, std::min(x1 - x0, y1 - y0) / 24);
                for (int y = y0; y < y1; y += step) {
                    const float *row = green + size_t(y) * w;
                    for (int x = x0; x < x1; x += step)
                        samples.push_back(row[x]);
                }
                if (samples.empty()) continue;
                auto mid = samples.begin() + samples.size() / 2;
                std::nth_element(samples.begin(), mid, samples.end());
                float med = *mid;
                for (float &v : samples) v = std::abs(v - med);
                std::nth_element(samples.begin(), mid, samples.end());
                float sig = 1.4826f * (*mid);
                tile_bg[size_t(ty) * gx + tx] = med;
                tile_sig[size_t(ty) * gx + tx] = sig;
            }
        }
    }
    for (float s : tile_sig) if (s > 0.f) all_sigs.push_back(s);
    if (all_sigs.empty()) return out;
    auto smid = all_sigs.begin() + all_sigs.size() / 2;
    std::nth_element(all_sigs.begin(), smid, all_sigs.end());
    const float global_sig = std::max(*smid, 1e-6f);

    auto sample_bg_sig = [&](double x, double y, float &bg, float &sig) {
        double fx = (x + 0.5) * double(gx) / double(w) - 0.5;
        double fy = (y + 0.5) * double(gy) / double(h) - 0.5;
        int x0 = std::clamp(int(std::floor(fx)), 0, gx - 1);
        int y0 = std::clamp(int(std::floor(fy)), 0, gy - 1);
        int x1 = std::min(gx - 1, x0 + 1);
        int y1 = std::min(gy - 1, y0 + 1);
        float tx = float(std::clamp(fx - x0, 0.0, 1.0));
        float ty = float(std::clamp(fy - y0, 0.0, 1.0));
        auto bilerp = [&](const std::vector<float> &g) {
            float v00 = g[size_t(y0) * gx + x0], v01 = g[size_t(y0) * gx + x1];
            float v10 = g[size_t(y1) * gx + x0], v11 = g[size_t(y1) * gx + x1];
            return (v00 * (1.f - tx) + v01 * tx) * (1.f - ty)
                 + (v10 * (1.f - tx) + v11 * tx) * ty;
        };
        bg = bilerp(tile_bg);
        sig = std::max(bilerp(tile_sig), 0.5f * global_sig);
    };

    // 2. Build 2x2-averaged background-subtracted detection map.
    //    2x2 averaging suppresses 1-pixel hot pixels by 4x while preserving full star flux.
    const int bw = w / 2, bh = h / 2;
    std::vector<float> res(size_t(bw) * bh, 0.f);
    std::vector<uint8_t> mask(size_t(bw) * bh, 0);

    #pragma omp parallel for schedule(static)
    for (int by = 2; by < bh - 2; ++by) {
        const float *r0 = green + size_t(2 * by) * w;
        const float *r1 = r0 + w;
        float *dst = res.data() + size_t(by) * bw;
        uint8_t *mdst = mask.data() + size_t(by) * bw;
        for (int bx = 2; bx < bw - 2; ++bx) {
            float avg = 0.25f * (r0[2 * bx] + r0[2 * bx + 1] + r1[2 * bx] + r1[2 * bx + 1]);
            float bg, sig;
            sample_bg_sig(2.0 * bx + 0.5, 2.0 * by + 0.5, bg, sig);
            float v = avg - bg;
            if (v > 4.5f * sig) {
                dst[bx] = v;
                mdst[bx] = 1;
            }
        }
    }

    // 3. Connected-component extraction on the 2x2 map, followed by full-grid centroiding.
    struct Blob {
        double flux;
        cv::Point2d center;
    };
    std::vector<Blob> blobs;
    blobs.reserve(1024);
    std::vector<int> stack;
    stack.reserve(256);

    for (int by = 2; by < bh - 2; ++by) {
        for (int bx = 2; bx < bw - 2; ++bx) {
            int start = by * bw + bx;
            if (!mask[start]) continue;

            mask[start] = 0;
            stack.clear();
            stack.push_back(start);

            int area = 0;
            int min_x = bx, max_x = bx, min_y = by, max_y = by;
            double bflux = 0.0, bsx = 0.0, bsy = 0.0;
            float bpeak = 0.f;
            int pk_x = bx, pk_y = by;

            while (!stack.empty()) {
                int idx = stack.back();
                stack.pop_back();
                int cy = idx / bw;
                int cx = idx - cy * bw;
                float v = res[idx];
                ++area;
                bflux += v;
                bsx += double(cx) * v;
                bsy += double(cy) * v;
                if (v > bpeak) { bpeak = v; pk_x = cx; pk_y = cy; }
                if (cx < min_x) min_x = cx;
                if (cx > max_x) max_x = cx;
                if (cy < min_y) min_y = cy;
                if (cy > max_y) max_y = cy;

                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = cy + dy;
                    if (ny < 2 || ny >= bh - 2) continue;
                    int row = ny * bw;
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = cx + dx;
                        if (nx < 2 || nx >= bw - 2) continue;
                        int nidx = row + nx;
                        if (mask[nidx]) {
                            mask[nidx] = 0;
                            stack.push_back(nidx);
                        }
                    }
                }
            }

            const int span_x = max_x - min_x + 1;
            const int span_y = max_y - min_y + 1;
            // Skip huge diffuse regions (clouds / giant galaxy disks) and long satellite trails.
            if (span_x > 80 || span_y > 80) continue;
            if (area > 20 && std::max(span_x, span_y) > 4 * std::min(span_x, span_y)) continue;

            // Refine centroid & integrated flux on the full half-res green grid.
            int rx0 = std::max(2, 2 * min_x - 2);
            int rx1 = std::min(w - 3, 2 * max_x + 3);
            int ry0 = std::max(2, 2 * min_y - 2);
            int ry1 = std::min(h - 3, 2 * max_y + 3);
            // Clamp huge halo boxes around the blob's flux centroid to avoid nearby blends.
            double approx_x = (bflux > 0.0) ? (2.0 * (bsx / bflux) + 0.5) : (2.0 * pk_x + 0.5);
            double approx_y = (bflux > 0.0) ? (2.0 * (bsy / bflux) + 0.5) : (2.0 * pk_y + 0.5);
            rx0 = std::max(rx0, int(std::floor(approx_x)) - 24);
            rx1 = std::min(rx1, int(std::ceil(approx_x)) + 24);
            ry0 = std::max(ry0, int(std::floor(approx_y)) - 24);
            ry1 = std::min(ry1, int(std::ceil(approx_y)) + 24);

            float bg, sig;
            sample_bg_sig(approx_x, approx_y, bg, sig);
            const float floor_v = bg + 2.5f * sig;

            double full_flux = 0.0, sx = 0.0, sy = 0.0;
            float full_peak = 0.f;
            int lit_pixels = 0;
            for (int y = ry0; y <= ry1; ++y) {
                const float *row = green + size_t(y) * w;
                for (int x = rx0; x <= rx1; ++x) {
                    float v = row[x] - floor_v;
                    if (v > 0.f) {
                        full_flux += v;
                        sx += double(x) * v;
                        sy += double(y) * v;
                        if (v > full_peak) full_peak = v;
                        ++lit_pixels;
                    }
                }
            }
            // Reject isolated single-pixel hot pixels (real stars spread across >= 2 pixels).
            if (lit_pixels < 2 || full_flux < 1.35 * double(full_peak)) continue;
            blobs.push_back({full_flux, {sx / full_flux, sy / full_flux}});
        }
    }

    const size_t keep = std::min(max_stars, blobs.size());
    if (keep == 0) return out;
    std::partial_sort(blobs.begin(), blobs.begin() + keep, blobs.end(),
                      [](const Blob &a, const Blob &b) { return a.flux > b.flux; });
    out.reserve(keep);
    for (size_t i = 0; i < keep; ++i) out.push_back(blobs[i].center);
    return out;
}

// Measure the linear, registered mean before stretching or preview resizing.
// The frame's detection buffer is reusable once registration has finished.
inline double stack_fwhm(const ImageData &mean, int bin, std::vector<float> &scratch) {
    const auto &green = mean.planes[1];
    auto sample = [&](int x, int y, bool &) { return green[y*mean.w+x]; };
    if (bin != 1)
        return measure_focus<FocusGrid::BinnedStack>(green.data(), mean.w, mean.h, sample, bin).fwhm;

    const int w = mean.w/2, h = mean.h/2;
    scratch.resize(size_t(w)*h);
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = 2*y*mean.w + 2*x;
            scratch[y*w+x] = .5f*(green[i+1] + green[i+mean.w]);
        }
    }
    return measure_focus<FocusGrid::FullStack>(scratch.data(), w, h, sample).fwhm;
}
