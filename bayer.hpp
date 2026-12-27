#pragma once

#include "astro_render.hpp"

// Fill only missing channels, reading exclusively from measured RGGB sites.
// Reflect at the boundaries to keep the Bayer phase of each neighbour.
inline void interpolate_rggb(ImageData &img) {
    const int w = img.w, h = img.h;
    auto &r = img.planes[0], &g = img.planes[1], &b = img.planes[2];
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        int up = y ? -w : w, down = y+1 < h ? w : -w;
        for (int x = 0; x < w; ++x) {
            int i = y*w+x;
            int left = x ? i-1 : i+1, right = x+1 < w ? i+1 : i-1;
            if ((x ^ y) & 1) {
                auto &horizontal = (y & 1) ? b : r;
                auto &vertical = (y & 1) ? r : b;
                horizontal[i] = .5f*(horizontal[left] + horizontal[right]);
                vertical[i] = .5f*(vertical[i+up] + vertical[i+down]);
            } else {
                g[i] = .25f*(g[left] + g[right] + g[i+up] + g[i+down]);
                auto &opposite = (y & 1) ? r : b;
                opposite[i] = .25f*(opposite[left+up] + opposite[right+up]
                                  + opposite[left+down] + opposite[right+down]);
            }
        }
    }
}

// Both modes detect stars on the same pair-averaged green grid. In full
// resolution mode keep each calibrated sensor sample at its own RGB site.
template<class Sample>
const float *prepare_rggb(ImageData &img, int W, int H, bool full_res,
                          std::vector<float> &focus_green, const Sample &sample) {
    const int w = W/2, h = H/2;
    img.w = full_res ? W : w;
    img.h = full_res ? H : h;
    img.c = 3;
    for (auto &p : img.planes) p.resize(size_t(img.w)*img.h);
    if (full_res) focus_green.resize(size_t(w)*h);
    auto &green = full_res ? focus_green : img.planes[1];
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = y*w+x;
            float r = sample(2*x,2*y), g1 = sample(2*x+1,2*y);
            float g2 = sample(2*x,2*y+1), b = sample(2*x+1,2*y+1);
            green[i] = .5f*(g1+g2);
            if (full_res) {
                int j = 2*y*W+2*x;
                img.planes[0][j] = r;
                img.planes[1][j+1] = g1;
                img.planes[1][j+W] = g2;
                img.planes[2][j+W+1] = b;
            } else {
                img.planes[0][i] = r;
                img.planes[2][i] = b;
            }
        }
    }
    if (full_res) interpolate_rggb(img);
    return green.data();
}
