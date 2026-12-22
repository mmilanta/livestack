#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fitsio.h>
#include <jpeglib.h>
#include <libraw/libraw.h>

static bool ends_with_ci(const std::string &s, const std::string &suffix) {
    if (s.size() < suffix.size()) return false;
    size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        char a = s[off + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
    }
    return true;
}

static inline float mtf(float x, float m) {
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return ((m - 1.0f) * x) / (((2.0f * m - 1.0f) * x) - m);
}

static void compute_stats(const float *plane, size_t n, float &med_out, float &mad_out) {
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

struct ImageData {
    int w = 0;
    int h = 0;
    int c = 0; // 1 or 3
    std::vector<float> planes[3]; // Top-down planar float in [0, 1]
};

static bool load_fits(const std::string &path, ImageData &img) {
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

static bool load_raw(const std::string &path, ImageData &img, bool full_res) {
    LibRaw raw;
    raw.imgdata.params.half_size = full_res ? 0 : 1;
    raw.imgdata.params.use_camera_wb = 1;
    raw.imgdata.params.output_bps = 16;
    raw.imgdata.params.no_auto_bright = 1;
    raw.imgdata.params.gamm[0] = 1.0;
    raw.imgdata.params.gamm[1] = 1.0;

    if (raw.open_file(path.c_str()) != LIBRAW_SUCCESS) return false;
    if (raw.unpack() != LIBRAW_SUCCESS) return false;
    if (raw.dcraw_process() != LIBRAW_SUCCESS) return false;

    int err = 0;
    libraw_processed_image_t *p = raw.dcraw_make_mem_image(&err);
    if (!p || p->type != LIBRAW_IMAGE_BITMAP || p->colors < 3 || p->bits != 16) {
        if (p) LibRaw::dcraw_clear_mem(p);
        return false;
    }

    img.w = p->width;
    img.h = p->height;
    img.c = 3;
    size_t npix = (size_t)img.w * img.h;
    for (int ch = 0; ch < 3; ++ch) img.planes[ch].resize(npix);

    const uint16_t *src = reinterpret_cast<const uint16_t *>(p->data);
    const float inv = 1.0f / 65535.0f;
    #pragma omp parallel for schedule(static)
    for (long long i = 0; i < (long long)npix; ++i) {
        img.planes[0][i] = src[i * 3 + 0] * inv;
        img.planes[1][i] = src[i * 3 + 1] * inv;
        img.planes[2][i] = src[i * 3 + 2] * inv;
    }

    LibRaw::dcraw_clear_mem(p);
    return true;
}

static bool write_fits_rgb16(const std::string &path, const ImageData &img) {
    std::string spec = "!" + path;
    fitsfile *fptr = nullptr;
    int status = 0;
    if (fits_create_file(&fptr, spec.c_str(), &status)) {
        fits_report_error(stderr, status);
        return false;
    }
    long naxes[3] = {img.w, img.h, img.c};
    int naxis = (img.c == 3) ? 3 : 2;
    if (fits_create_img(fptr, USHORT_IMG, naxis, naxes, &status)) {
        fits_report_error(stderr, status);
        fits_close_file(fptr, &status);
        return false;
    }
    size_t npix = (size_t)img.w * img.h;
    std::vector<uint16_t> buf(npix);
    for (int ch = 0; ch < img.c; ++ch) {
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < img.h; ++y) {
            const float *src_row = img.planes[ch].data() + (size_t)(img.h - 1 - y) * img.w;
            uint16_t *dst_row = buf.data() + (size_t)y * img.w;
            for (int x = 0; x < img.w; ++x) {
                float v = std::clamp(src_row[x], 0.0f, 1.0f);
                dst_row[x] = (uint16_t)(v * 65535.0f + 0.5f);
            }
        }
        long fpixel[3] = {1, 1, ch + 1};
        if (fits_write_pix(fptr, TUSHORT, fpixel, (long long)npix, buf.data(), &status)) {
            fits_report_error(stderr, status);
            fits_close_file(fptr, &status);
            return false;
        }
    }
    fits_close_file(fptr, &status);
    return status == 0;
}

static bool write_jpeg(const std::string &path, const std::vector<unsigned char> &rgb, int w, int h, int quality) {
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;

    jpeg_compress_struct cinfo;
    jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(&rgb[(size_t)cinfo.next_scanline * w * 3]);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

static bool render_stretched_jpg(const ImageData &img, const std::string &outpath,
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
    std::vector<float> ds[3];
    for (int ch = 0; ch < img.c; ++ch) {
        if (bin == 1) {
            ds[ch] = img.planes[ch];
        } else {
            ds[ch].resize(out_n);
            const float inv_area = 1.0f / (float)(bin * bin);
            #pragma omp parallel for schedule(static)
            for (int y = 0; y < out_h; ++y) {
                for (int x = 0; x < out_w; ++x) {
                    float sum = 0.0f;
                    for (int dy = 0; dy < bin; ++dy) {
                        const float *row = img.planes[ch].data() + (size_t)(y * bin + dy) * img.w + x * bin;
                        for (int dx = 0; dx < bin; ++dx) sum += row[dx];
                    }
                    ds[ch][(size_t)y * out_w + x] = sum * inv_area;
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

    return write_jpeg(outpath, rgb, out_w, out_h, 88);
}

int main(int argc, char **argv) {
    bool full_res = false;
    bool linked = false;
    std::string mode = "jpg";
    std::vector<std::string> pos;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--raw2fits") mode = "raw2fits";
        else if (a == "--prepare") mode = "prepare"; // input -> out.fit + out.jpg in one pass
        else if (a == "--full-res") full_res = true;
        else if (a == "--linked") linked = true;
        else pos.push_back(a);
    }

    if (mode == "raw2fits") {
        if (pos.size() < 2) {
            std::fprintf(stderr, "Usage: %s --raw2fits [--full-res] <in.nef> <out.fit>\n", argv[0]);
            return 1;
        }
        ImageData img;
        if (!load_raw(pos[0], img, full_res)) return 2;
        if (!write_fits_rgb16(pos[1], img)) return 3;
        return 0;
    }

    if (mode == "prepare") {
        if (pos.size() < 3) {
            std::fprintf(stderr, "Usage: %s --prepare [--full-res] [--linked] <in.nef|in.fit> <out.fit> <out.jpg> [max_w] [target_bg] [clip]\n", argv[0]);
            return 1;
        }
        int max_w = (pos.size() >= 4) ? std::atoi(pos[3].c_str()) : 1920;
        float target_bg = (pos.size() >= 5) ? std::strtof(pos[4].c_str(), nullptr) : 0.20f;
        float shadow_clip = (pos.size() >= 6) ? std::strtof(pos[5].c_str(), nullptr) : -2.8f;
        bool is_fits = ends_with_ci(pos[0], ".fit") || ends_with_ci(pos[0], ".fits") || ends_with_ci(pos[0], ".fts");
        ImageData img;
        bool ok = is_fits ? load_fits(pos[0], img) : load_raw(pos[0], img, full_res);
        if (!ok) return 2;
        if (!is_fits && !write_fits_rgb16(pos[1], img)) return 3;
        if (!render_stretched_jpg(img, pos[2], max_w, target_bg, shadow_clip, linked)) return 4;
        return 0;
    }

    if (pos.size() < 2) {
        std::fprintf(stderr, "Usage: %s [--linked] [--full-res] <input.fit|input.nef> <output.jpg> [max_width=1920] [target_bg=0.20] [shadow_clip=-2.8]\n", argv[0]);
        return 1;
    }

    int max_w = (pos.size() >= 3) ? std::atoi(pos[2].c_str()) : 1920;
    float target_bg = (pos.size() >= 4) ? std::strtof(pos[3].c_str(), nullptr) : 0.20f;
    float shadow_clip = (pos.size() >= 5) ? std::strtof(pos[4].c_str(), nullptr) : -2.8f;

    ImageData img;
    bool is_fits = ends_with_ci(pos[0], ".fit") || ends_with_ci(pos[0], ".fits") || ends_with_ci(pos[0], ".fts");
    bool ok = is_fits ? load_fits(pos[0], img) : load_raw(pos[0], img, full_res);
    if (!ok || img.w <= 0 || img.h <= 0) {
        std::fprintf(stderr, "Failed to load image: %s\n", pos[0].c_str());
        return 2;
    }
    if (!render_stretched_jpg(img, pos[1], max_w, target_bg, shadow_clip, linked)) {
        std::fprintf(stderr, "Failed to write JPEG: %s\n", pos[1].c_str());
        return 3;
    }
    return 0;
}
