#pragma once

#include "alignment.hpp"
#include "astro_render.hpp"

struct LiveStack {
    ImageData mean;
    std::vector<unsigned> weights;
    Stars reference;
    int count = 0, misses = 0;
    double exposure = 0;

    // Sample the original incoming frame once. Count valid contributions
    // separately at each pixel so rotating corners never introduce black data.
    void integrate(const ImageData &img, const Alignment &a) {
        const int w = img.w, h = img.h;
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; ++y) {
            auto start = a.map({0., double(y)});
            for (int x = 0; x < w; ++x) {
                double u = start.x + a.c*x, v = start.y + a.s*x;
                if (u < 0 || v < 0 || u > w-1 || v > h-1) continue;
                int ix = std::min(int(u),w-2), iy = std::min(int(v),h-2);
                float fx = u-ix, fy = v-iy;
                int i = y*w+x;
                float alpha = 1.f / ++weights[i];
                for (int ch = 0; ch < 3; ++ch) {
                    const float *p = img.planes[ch].data() + iy*w+ix;
                    float value = (p[0]*(1-fx)+p[1]*fx)*(1-fy)
                                + (p[w]*(1-fx)+p[w+1]*fx)*fy;
                    float &out = mean.planes[ch][i];
                    out += (value-out)*alpha;
                }
            }
        }
    }

    // Stars and the returned alignment always use the 2x2 detection grid.
    const char *add(const ImageData &img, const Stars &stars, double seconds,
                    bool rotate, int max_misses, Alignment &a, int bin = 1) {
        a = {};
        if (count && img.w == mean.w && img.h == mean.h)
            a = register_stars(reference, stars, img.w*bin/2, img.h*bin/2, rotate);
        if (!a.matches) {
            if (count && ++misses < max_misses) return "SKIPPED";
            bool reset = count > 0;
            reference = stars;
            mean = img;
            weights.assign(size_t(img.w)*img.h, 1);
            count = 1;
            misses = 0;
            exposure = seconds;
            return reset ? "RESET" : "STACKED";
        }
        Alignment sampling = a;
        if (bin != 2) {
            // Output pixel b is centered at detection coordinate (bin/2)*b + (bin-2)/4.
            const double alpha = bin * .5;
            const cv::Point2d delta((bin - 2) * .25, (bin - 2) * .25);
            sampling.t = (a.t + a.rotate(delta) - delta) * (1.0 / alpha);
        }
        integrate(img, sampling);
        ++count;
        misses = 0;
        exposure += seconds;
        return "STACKED";
    }
};
