#pragma once

#include "astro_render.hpp"
#include <stdexcept>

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

// All binning modes detect stars on the same pair-averaged 2x2 green grid.
// bin=1 keeps each calibrated sensor sample at its own RGB site and demosaics;
// bin=2 groups each 2x2 Bayer block into one RGB pixel;
// bin=4 averages 2x2 Bayer blocks (4x4 sensor pixels) into one RGB pixel.
template<class Sample>
const float *prepare_rggb(ImageData &img, int W, int H, int bin,
                          std::vector<float> &focus_green, const Sample &sample) {
    if (bin != 1 && bin != 2 && bin != 4)
        throw std::invalid_argument("Unsupported bin factor (expected 1, 2, or 4)");
    const int w = W/2, h = H/2;
    img.w = W/bin;
    img.h = H/bin;
    img.c = 3;
    for (auto &p : img.planes) p.resize(size_t(img.w)*img.h);
    if (bin != 2) focus_green.resize(size_t(w)*h);
    auto &green = (bin == 2) ? img.planes[1] : focus_green;
    if (bin == 4) {
        const int bw = img.w, bh = img.h;
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < bh; ++y) {
            for (int x = 0; x < bw; ++x) {
                float r = 0, g = 0, b = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    int by = 2*y + dy;
                    for (int dx = 0; dx < 2; ++dx) {
                        int bx = 2*x + dx;
                        float rv = sample(2*bx, 2*by);
                        float gv = .5f*(sample(2*bx+1, 2*by) + sample(2*bx, 2*by+1));
                        float bv = sample(2*bx+1, 2*by+1);
                        green[size_t(by)*w + bx] = gv;
                        r += rv;
                        g += gv;
                        b += bv;
                    }
                }
                size_t k = size_t(y)*bw + x;
                img.planes[0][k] = .25f*r;
                img.planes[1][k] = .25f*g;
                img.planes[2][k] = .25f*b;
            }
        }
        if (w & 1) {
            for (int by = 0; by < h; ++by) {
                int bx = w - 1;
                green[size_t(by)*w + bx] = .5f*(sample(2*bx+1, 2*by) + sample(2*bx, 2*by+1));
            }
        }
        if (h & 1) {
            int by = h - 1;
            for (int bx = 0; bx < w; ++bx)
                green[size_t(by)*w + bx] = .5f*(sample(2*bx+1, 2*by) + sample(2*bx, 2*by+1));
        }
        return green.data();
    }
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = y*w+x;
            float r = sample(2*x,2*y), g1 = sample(2*x+1,2*y);
            float g2 = sample(2*x,2*y+1), b = sample(2*x+1,2*y+1);
            green[i] = .5f*(g1+g2);
            if (bin == 1) {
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
    if (bin == 1) interpolate_rggb(img);
    return green.data();
}
