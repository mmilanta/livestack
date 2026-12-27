#include "astro_render.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <fitsio.h>

static inline float mtf(float x, float m) {
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return ((m - 1.0f) * x) / (((2.0f * m - 1.0f) * x) - m);
}

void compute_stats(const float *plane, size_t n, float &med_out, float &mad_out) {
    const size_t max_samples = 65536;
    size_t step = std::max<size_t>(1, n / max_samples);
    std::vector<float> samp;
    samp.reserve(n / step + 1);
    for (size_t i = 0; i < n; i += step) {
        float v = plane[i];
        if (std::isfinite(v) && v > 0.0f) samp.push_back(v);
    }
    if (samp.empty()) {
        for (size_t i = 0; i < n; i += step) {
            float v = plane[i];
            if (std::isfinite(v)) samp.push_back(v);
        }
    }
    if (samp.empty()) {
        med_out = 0.0f;
        mad_out = 1e-5f;
        return;
    }
    size_t mid = samp.size() / 2;
    std::nth_element(samp.begin(), samp.begin() + mid, samp.end());
    float med = samp[mid];

    std::vector<float> dev(samp.size());
    for (size_t i = 0; i < samp.size(); ++i) {
        dev[i] = std::fabs(samp[i] - med);
    }
    std::nth_element(dev.begin(), dev.begin() + mid, dev.end());
    float mad = dev[mid] * 1.4826f;
    if (mad < 1e-6f) mad = 1e-6f;
    med_out = med;
    mad_out = mad;
}

bool load_fits(const std::string &path, ImageData &img) {
    fitsfile *fptr = nullptr;
    int status = 0;
    if (fits_open_file(&fptr, path.c_str(), READONLY, &status)) {
        fits_report_error(stderr, status);
        return false;
    }

    int bitpix = 0, naxis = 0;
    long naxes[3] = {1, 1, 1};
    if (fits_get_img_param(fptr, 3, &bitpix, &naxis, naxes, &status)) {
        fits_report_error(stderr, status);
        fits_close_file(fptr, &status);
        return false;
    }

    img.w = (int)naxes[0];
    img.h = (int)naxes[1];
    img.c = (naxis >= 3 && naxes[2] >= 3) ? 3 : 1;
    size_t npix = (size_t)img.w * img.h;

    float scale = 1.0f;
    if (bitpix == 16) scale = 1.0f / 65535.0f;
    else if (bitpix == 8) scale = 1.0f / 255.0f;
    else if (bitpix == 32) scale = 1.0f / 4294967295.0f;

    for (int ch = 0; ch < img.c; ++ch) {
        img.planes[ch].resize(npix);
        long fpixel[3] = {1, 1, ch + 1};
        if (fits_read_pix(fptr, TFLOAT, fpixel, (long long)npix, nullptr, img.planes[ch].data(), nullptr, &status)) {
            fits_report_error(stderr, status);
            fits_close_file(fptr, &status);
            return false;
        }
        if (scale != 1.0f) {
            #pragma omp parallel for schedule(static)
            for (long long i = 0; i < (long long)npix; ++i) {
                img.planes[ch][i] *= scale;
            }
        }
    }

    if (bitpix < 0) {
        float maxv = 0.0f;
        size_t step = std::max<size_t>(1, npix / 16384);
        for (size_t i = 0; i < npix; i += step) {
            if (img.planes[0][i] > maxv) maxv = img.planes[0][i];
        }
        if (maxv > 2.0f) {
            float inv = 1.0f / 65535.0f;
            for (int ch = 0; ch < img.c; ++ch) {
                #pragma omp parallel for schedule(static)
                for (long long i = 0; i < (long long)npix; ++i) {
                    img.planes[ch][i] *= inv;
                }
            }
        }
    }

    // FITS is bottom-up -> flip vertically to top-down
    for (int ch = 0; ch < img.c; ++ch) {
        for (int y = 0; y < img.h / 2; ++y) {
            float *row1 = img.planes[ch].data() + (size_t)y * img.w;
            float *row2 = img.planes[ch].data() + (size_t)(img.h - 1 - y) * img.w;
            std::swap_ranges(row1, row1 + img.w, row2);
        }
    }

    fits_close_file(fptr, &status);
    return true;
}

namespace {

// Background-neutralized linked parameters: each channel subtracts its own sky
// pedestal so sky is neutral dark gray, while all 3 channels share one curve
// so star and galaxy colors stay natural without per-channel warping.
struct LinkedStretch {
    float shadows[3] = {0.f, 0.f, 0.f};
    float inv_span = 1.f;
    float norm_med = 0.01f;
    // Sqrt-spaced 65536-entry LUT keeps sub-LSB precision down to ~1e-6.
    unsigned char lut[65536];
    float asinh_gain[65536];
};

static double solve_asinh_beta(double norm_med, double target_bg) {
    if (norm_med >= target_bg) return 1e-3;
    double lo = -2.0, hi = 18.0; // search log(beta)
    for (int it = 0; it < 32; ++it) {
        double mid = 0.5 * (lo + hi);
        double beta = std::exp(mid);
        double val = std::asinh(beta * norm_med) / std::asinh(beta);
        if (val < target_bg) lo = mid;
        else hi = mid;
    }
    return std::exp(0.5 * (lo + hi));
}

static double solve_log_k(double norm_med, double target_bg) {
    if (norm_med >= target_bg) return 1e-3;
    double lo = -2.0, hi = 20.0; // search log(k)
    for (int it = 0; it < 32; ++it) {
        double mid = 0.5 * (lo + hi);
        double k = std::exp(mid);
        double val = std::log1p(k * norm_med) / std::log1p(k);
        if (val < target_bg) lo = mid;
        else hi = mid;
    }
    return std::exp(0.5 * (lo + hi));
}

static void build_stretch(const ImageData &img, float target_bg, float shadow_clip,
                          StretchMode mode, LinkedStretch &st) {
    const size_t n = (size_t)img.w * img.h;
    float med[3] = {0.f, 0.f, 0.f};
    float mad[3] = {1e-5f, 1e-5f, 1e-5f};
    for (int ch = 0; ch < img.c; ++ch)
        compute_stats(img.planes[ch].data(), n, med[ch], mad[ch]);

    float mad_ref = mad[0];
    if (img.c == 3) {
        // Use the median of the 3 channel MADs so no noisy channel clips sky to 0.
        float m[3] = {mad[0], mad[1], mad[2]};
        std::sort(m, m + 3);
        mad_ref = m[1];
    }
    const float pedestal = std::max(1e-6f, -shadow_clip * mad_ref);
    float max_s = 0.0f;
    for (int ch = 0; ch < img.c; ++ch) {
        st.shadows[ch] = med[ch] - pedestal;
        max_s = std::max(max_s, st.shadows[ch]);
    }
    st.inv_span = 1.0f / std::max(1e-6f, 1.0f - max_s);
    st.norm_med = std::clamp(pedestal * st.inv_span, 1e-6f, 0.9999f);

    constexpr double inv_n = 1.0 / 65535.0;
    if (mode == StretchMode::MTF) {
        const float m = std::clamp(mtf(st.norm_med, target_bg), 1e-6f, 0.9999f);
        for (int i = 0; i < 65536; ++i) {
            double t = i * inv_n;
            float v = mtf(float(t * t), m);
            st.lut[i] = (unsigned char)(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    } else if (mode == StretchMode::Log) {
        const double k = solve_log_k(st.norm_med, target_bg);
        const double inv_denom = 1.0 / std::log1p(k);
        for (int i = 0; i < 65536; ++i) {
            double t = i * inv_n;
            double v = std::log1p(k * t * t) * inv_denom;
            st.lut[i] = (unsigned char)(std::clamp(v, 0.0, 1.0) * 255.0 + 0.5);
        }
    } else if (mode == StretchMode::Asinh) {
        const double beta = solve_asinh_beta(st.norm_med, target_bg);
        const double inv_denom = 1.0 / std::asinh(beta);
        st.asinh_gain[0] = float(beta * inv_denom);
        for (int i = 1; i < 65536; ++i) {
            double t = i * inv_n;
            double L = t * t;
            st.asinh_gain[i] = float((std::asinh(beta * L) * inv_denom) / L);
        }
    }
}

template <bool RGB32>
static inline void write_pixel(unsigned char *out, int x, unsigned char r, unsigned char g, unsigned char b) {
    if constexpr (RGB32) {
        reinterpret_cast<unsigned int *>(out)[x] =
            0xFF000000u | (unsigned(r) << 16) | (unsigned(g) << 8) | unsigned(b);
    } else {
        out[x * 3 + 0] = r;
        out[x * 3 + 1] = g;
        out[x * 3 + 2] = b;
    }
}

template <bool RGB32>
static void stretch_impl(const ImageData &img, float target_bg, float shadow_clip,
                         StretchMode mode, unsigned char *dst, size_t row_stride) {
    const int w = img.w;
    const int h = img.h;

    if (mode == StretchMode::Linear) {
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; ++y) {
            unsigned char *__restrict out = dst + (size_t)y * row_stride;
            const size_t row = (size_t)y * w;
            if (img.c == 3) {
                const float *__restrict r = img.planes[0].data() + row;
                const float *__restrict g = img.planes[1].data() + row;
                const float *__restrict b = img.planes[2].data() + row;
                for (int x = 0; x < w; ++x) {
                    write_pixel<RGB32>(out, x,
                        (unsigned char)(std::clamp(r[x], 0.f, 1.f) * 255.f + 0.5f),
                        (unsigned char)(std::clamp(g[x], 0.f, 1.f) * 255.f + 0.5f),
                        (unsigned char)(std::clamp(b[x], 0.f, 1.f) * 255.f + 0.5f));
                }
            } else {
                const float *__restrict p = img.planes[0].data() + row;
                for (int x = 0; x < w; ++x) {
                    unsigned char iv = (unsigned char)(std::clamp(p[x], 0.f, 1.f) * 255.f + 0.5f);
                    write_pixel<RGB32>(out, x, iv, iv, iv);
                }
            }
        }
        return;
    }

    LinkedStretch st;
    build_stretch(img, target_bg, shadow_clip, mode, st);
    const float s0 = st.shadows[0], s1 = st.shadows[1], s2 = st.shadows[2];
    const float inv = st.inv_span;

    if (mode == StretchMode::Asinh) {
        const float *__restrict gain = st.asinh_gain;
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; ++y) {
            unsigned char *__restrict out = dst + (size_t)y * row_stride;
            const size_t row = (size_t)y * w;
            if (img.c == 3) {
                const float *__restrict r = img.planes[0].data() + row;
                const float *__restrict g = img.planes[1].data() + row;
                const float *__restrict b = img.planes[2].data() + row;
                for (int x = 0; x < w; ++x) {
                    const float rv = std::max(0.f, (r[x] - s0) * inv);
                    const float gv = std::max(0.f, (g[x] - s1) * inv);
                    const float bv = std::max(0.f, (b[x] - s2) * inv);
                    const float L = 0.2126f * rv + 0.7152f * gv + 0.0722f * bv;
                    const int idx = (int)(std::sqrt(std::min(L, 1.0f)) * 65535.0f);
                    const float k = gain[idx];
                    float mr = rv * k, mg = gv * k, mb = bv * k;
                    const float mx = std::max(mr, std::max(mg, mb));
                    if (mx > 1.0f) {
                        const float sc = 1.0f / mx;
                        mr *= sc; mg *= sc; mb *= sc;
                    }
                    write_pixel<RGB32>(out, x,
                        (unsigned char)(mr * 255.f + 0.5f),
                        (unsigned char)(mg * 255.f + 0.5f),
                        (unsigned char)(mb * 255.f + 0.5f));
                }
            } else {
                const float *__restrict p = img.planes[0].data() + row;
                for (int x = 0; x < w; ++x) {
                    const float v = std::max(0.f, (p[x] - s0) * inv);
                    const int idx = (int)(std::sqrt(std::min(v, 1.0f)) * 65535.0f);
                    const float mv = std::min(1.0f, v * gain[idx]);
                    unsigned char iv = (unsigned char)(mv * 255.f + 0.5f);
                    write_pixel<RGB32>(out, x, iv, iv, iv);
                }
            }
        }
        return;
    }

    // MTF or Log (shared sqrt-spaced LUT across all 3 channels)
    const unsigned char *__restrict lut = st.lut;
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        unsigned char *__restrict out = dst + (size_t)y * row_stride;
        const size_t row = (size_t)y * w;
        if (img.c == 3) {
            const float *__restrict r = img.planes[0].data() + row;
            const float *__restrict g = img.planes[1].data() + row;
            const float *__restrict b = img.planes[2].data() + row;
            for (int x = 0; x < w; ++x) {
                const int i0 = (int)(std::sqrt(std::clamp((r[x] - s0) * inv, 0.f, 1.f)) * 65535.f);
                const int i1 = (int)(std::sqrt(std::clamp((g[x] - s1) * inv, 0.f, 1.f)) * 65535.f);
                const int i2 = (int)(std::sqrt(std::clamp((b[x] - s2) * inv, 0.f, 1.f)) * 65535.f);
                write_pixel<RGB32>(out, x, lut[i0], lut[i1], lut[i2]);
            }
        } else {
            const float *__restrict p = img.planes[0].data() + row;
            for (int x = 0; x < w; ++x) {
                const int i0 = (int)(std::sqrt(std::clamp((p[x] - s0) * inv, 0.f, 1.f)) * 65535.f);
                unsigned char iv = lut[i0];
                write_pixel<RGB32>(out, x, iv, iv, iv);
            }
        }
    }
}

} // namespace

void stretch_rgb(const ImageData &img, float target_bg, float shadow_clip, StretchMode mode,
                 unsigned char *dst, size_t row_stride) {
    stretch_impl<false>(img, target_bg, shadow_clip, mode, dst, row_stride);
}

void stretch_rgb32(const ImageData &img, float target_bg, float shadow_clip, StretchMode mode,
                   unsigned char *dst, size_t row_stride) {
    stretch_impl<true>(img, target_bg, shadow_clip, mode, dst, row_stride);
}

bool write_ppm(const std::string &path, const unsigned char *rgb, int w, int h) {
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    size_t n = (size_t)w * h * 3;
    bool ok = (std::fwrite(rgb, 1, n, fp) == n);
    std::fclose(fp);
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool render_stretched_ppm(const ImageData &img, const std::string &outpath,
                          float target_bg, float shadow_clip, StretchMode mode) {
    std::vector<unsigned char> rgb((size_t)img.w * img.h * 3);
    stretch_rgb(img, target_bg, shadow_clip, mode, rgb.data(), (size_t)img.w * 3);
    return write_ppm(outpath, rgb.data(), img.w, img.h);
}
