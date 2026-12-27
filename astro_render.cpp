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

static bool write_ppm(const std::string &path, const std::vector<unsigned char> &rgb, int w, int h) {
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    size_t n = (size_t)w * h * 3;
    bool ok = (std::fwrite(rgb.data(), 1, n, fp) == n);
    std::fclose(fp);
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool render_stretched_ppm(const ImageData &img, const std::string &outpath,
                          int max_w, float target_bg, float shadow_clip, bool linked) {
    int out_w = img.w;
    int out_h = img.h;
    int bin = 1;
    if (max_w > 0 && img.w > max_w) {
        bin = std::max(1, (img.w + max_w - 1) / max_w);
        out_w = img.w / bin;
        out_h = img.h / bin;
    }

    size_t out_n = (size_t)out_w * out_h;
    std::vector<float> reduced[3];
    const auto *ds = bin == 1 ? img.planes : reduced;
    if (bin != 1) {
        for (int ch = 0; ch < img.c; ++ch) {
            reduced[ch].resize(out_n);
            const float inv_area = 1.0f / (float)(bin * bin);
            #pragma omp parallel for schedule(static)
            for (int y = 0; y < out_h; ++y) {
                for (int x = 0; x < out_w; ++x) {
                    float sum = 0.0f;
                    for (int dy = 0; dy < bin; ++dy) {
                        const float *row = img.planes[ch].data() + (size_t)(y * bin + dy) * img.w + x * bin;
                        for (int dx = 0; dx < bin; ++dx) sum += row[dx];
                    }
                    reduced[ch][(size_t)y * out_w + x] = sum * inv_area;
                }
            }
        }
    }

    float shadows[3] = {0, 0, 0};
    float midtones[3] = {0.5f, 0.5f, 0.5f};
    if (linked && img.c == 3) {
        // Use green channel stats across all 3 channels to preserve natural color balance
        float med = 0.0f, mad = 0.0f;
        compute_stats(ds[1].data(), out_n, med, mad);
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
            compute_stats(ds[ch].data(), out_n, med, mad);
            float s = std::max(0.0f, med + shadow_clip * mad);
            float norm_med = std::clamp((med - s) / std::max(1e-6f, 1.0f - s), 1e-5f, 0.9999f);
            float m = std::clamp(mtf(norm_med, target_bg), 1e-5f, 0.9999f);
            shadows[ch] = s;
            midtones[ch] = m;
        }
    }

    std::vector<unsigned char> rgb(out_n * 3);
    #pragma omp parallel for schedule(static)
    for (long long i = 0; i < (long long)out_n; ++i) {
        if (img.c == 3) {
            for (int ch = 0; ch < 3; ++ch) {
                float s = shadows[ch];
                float v = (ds[ch][i] - s) / std::max(1e-6f, 1.0f - s);
                v = mtf(v, midtones[ch]);
                rgb[i * 3 + ch] = (unsigned char)(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        } else {
            float s = shadows[0];
            float v = (ds[0][i] - s) / std::max(1e-6f, 1.0f - s);
            v = mtf(v, midtones[0]);
            unsigned char iv = (unsigned char)(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            rgb[i * 3 + 0] = iv;
            rgb[i * 3 + 1] = iv;
            rgb[i * 3 + 2] = iv;
        }
    }

    return write_ppm(outpath, rgb, out_w, out_h);
}
