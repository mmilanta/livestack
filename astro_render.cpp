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

void stretch_rgb(const ImageData &img, float target_bg, float shadow_clip, bool linked,
                 unsigned char *dst, size_t row_stride) {
    const int w = img.w;
    const int h = img.h;
    const size_t n = (size_t)w * h;

    float shadows[3] = {0, 0, 0};
    float midtones[3] = {0.5f, 0.5f, 0.5f};
    if (linked && img.c == 3) {
        // Use green channel stats across all 3 channels to preserve natural color balance
        float med = 0.0f, mad = 0.0f;
        compute_stats(img.planes[1].data(), n, med, mad);
        float s = std::max(0.0f, med + shadow_clip * mad);
        float norm_med = std::clamp((med - s) / std::max(1e-6f, 1.0f - s), 1e-5f, 0.9999f);
        float m = std::clamp(mtf(norm_med, target_bg), 1e-5f, 0.9999f);
        for (int ch = 0; ch < 3; ++ch) {
            shadows[ch] = s;
            midtones[ch] = m;
        }
    } else {
        for (int ch = 0; ch < img.c; ++ch) {
            float med = 0.0f, mad = 0.0f;
            compute_stats(img.planes[ch].data(), n, med, mad);
            float s = std::max(0.0f, med + shadow_clip * mad);
            float norm_med = std::clamp((med - s) / std::max(1e-6f, 1.0f - s), 1e-5f, 0.9999f);
            float m = std::clamp(mtf(norm_med, target_bg), 1e-5f, 0.9999f);
            shadows[ch] = s;
            midtones[ch] = m;
        }
    }

    #pragma omp parallel for schedule(static)
    for (int y = 0; y < h; ++y) {
        unsigned char *out = dst + (size_t)y * row_stride;
        const size_t row = (size_t)y * w;
        if (img.c == 3) {
            const float *r = img.planes[0].data() + row;
            const float *g = img.planes[1].data() + row;
            const float *b = img.planes[2].data() + row;
            const float inv0 = 1.0f / std::max(1e-6f, 1.0f - shadows[0]);
            const float inv1 = 1.0f / std::max(1e-6f, 1.0f - shadows[1]);
            const float inv2 = 1.0f / std::max(1e-6f, 1.0f - shadows[2]);
            for (int x = 0; x < w; ++x) {
                float v0 = mtf((r[x] - shadows[0]) * inv0, midtones[0]);
                float v1 = mtf((g[x] - shadows[1]) * inv1, midtones[1]);
                float v2 = mtf((b[x] - shadows[2]) * inv2, midtones[2]);
                out[x * 3 + 0] = (unsigned char)(std::clamp(v0, 0.0f, 1.0f) * 255.0f + 0.5f);
                out[x * 3 + 1] = (unsigned char)(std::clamp(v1, 0.0f, 1.0f) * 255.0f + 0.5f);
                out[x * 3 + 2] = (unsigned char)(std::clamp(v2, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        } else {
            const float *p = img.planes[0].data() + row;
            const float inv0 = 1.0f / std::max(1e-6f, 1.0f - shadows[0]);
            for (int x = 0; x < w; ++x) {
                float v = mtf((p[x] - shadows[0]) * inv0, midtones[0]);
                unsigned char iv = (unsigned char)(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
                out[x * 3 + 0] = iv;
                out[x * 3 + 1] = iv;
                out[x * 3 + 2] = iv;
            }
        }
    }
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
                          float target_bg, float shadow_clip, bool linked) {
    std::vector<unsigned char> rgb((size_t)img.w * img.h * 3);
    stretch_rgb(img, target_bg, shadow_clip, linked, rgb.data(), (size_t)img.w * 3);
    return write_ppm(outpath, rgb.data(), img.w, img.h);
}
