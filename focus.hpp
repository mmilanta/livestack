#pragma once

#include "alignment.hpp"
#include "astro_render.hpp"
#include <array>

struct FocusStats {
    int stars = 0;
    double fwhm = 0;  // Median of fitted widths in original sensor pixels.
    Stars centroids;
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
