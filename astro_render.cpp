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

static bool write_farbfeld(const std::string &path, const std::vector<uint16_t> &rgba16_be, int w, int h) {
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    unsigned char hdr[16] = {'f','a','r','b','f','e','l','d', 0,0,0,0, 0,0,0,0};
    uint32_t uw = (uint32_t)w, uh = (uint32_t)h;
    hdr[8]  = (uw >> 24) & 0xFF; hdr[9]  = (uw >> 16) & 0xFF; hdr[10] = (uw >> 8) & 0xFF; hdr[11] = uw & 0xFF;
    hdr[12] = (uh >> 24) & 0xFF; hdr[13] = (uh >> 16) & 0xFF; hdr[14] = (uh >> 8) & 0xFF; hdr[15] = uh & 0xFF;
    bool ok = (std::fwrite(hdr, 1, 16, fp) == 16);
    size_t nbytes = rgba16_be.size() * sizeof(uint16_t);
    if (ok) ok = (std::fwrite(rgba16_be.data(), 1, nbytes, fp) == nbytes);
    std::fclose(fp);
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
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
    // Disable 4:2:0 chroma subsampling (use 4:4:4) to avoid blocky color artifacts on dark skies
    cinfo.comp_info[0].h_samp_factor = 1;
    cinfo.comp_info[0].v_samp_factor = 1;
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

    if (ends_with_ci(outpath, ".ff")) {
        // True 16-bit lossless big-endian RGBA farbfeld for imv (zero banding, zero compression)
        auto bswap16 = [](uint16_t v) -> uint16_t { return (uint16_t)((v << 8) | (v >> 8)); };
        std::vector<uint16_t> rgba(out_n * 4);
        #pragma omp parallel for schedule(static)
        for (long long i = 0; i < (long long)out_n; ++i) {
            if (img.c == 3) {
                for (int ch = 0; ch < 3; ++ch) {
                    float s = shadows[ch];
                    float v = (ds[ch][i] - s) / std::max(1e-6f, 1.0f - s);
                    v = mtf(v, midtones[ch]);
                    uint16_t u = (uint16_t)(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f);
                    rgba[i * 4 + ch] = bswap16(u);
                }
            } else {
                float s = shadows[0];
                float v = (ds[0][i] - s) / std::max(1e-6f, 1.0f - s);
                v = mtf(v, midtones[0]);
                uint16_t u = bswap16((uint16_t)(std::clamp(v, 0.0f, 1.0f) * 65535.0f + 0.5f));
                rgba[i * 4 + 0] = u;
                rgba[i * 4 + 1] = u;
                rgba[i * 4 + 2] = u;
            }
            rgba[i * 4 + 3] = 0xFFFF;
        }
        return write_farbfeld(outpath, rgba, out_w, out_h);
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

    if (ends_with_ci(outpath, ".ppm")) {
        return write_ppm(outpath, rgb, out_w, out_h);
    }
    return write_jpeg(outpath, rgb, out_w, out_h, 95);
}

static bool write_cfa_fits_and_preview(
    const std::string &raw_path,
    const std::string &fits_out,
    const std::string &jpg_out, // empty if not needed
    int max_w, float target_bg, float shadow_clip, bool linked
) {
    LibRaw raw;
    if (raw.open_file(raw_path.c_str()) != LIBRAW_SUCCESS) return false;
    if (raw.unpack() != LIBRAW_SUCCESS) return false;

    const auto &sz = raw.imgdata.sizes;
    const uint16_t *raw_img = raw.imgdata.rawdata.raw_image;
    if (!raw_img || sz.width <= 0 || sz.height <= 0) return false;

    // Make width & height even so Bayer 2x2 grid aligns cleanly
    int w = sz.width & ~1;
    int h = sz.height & ~1;
    int left = sz.left_margin;
    int top = sz.top_margin;
    int stride = sz.raw_width;

    // Determine exact 2x2 Bayer pattern at active origin (0,0)
    auto color_char = [&](int r, int c) -> char {
        int fc = raw.COLOR(r, c);
        if (fc == 0) return 'R';
        if (fc == 2) return 'B';
        return 'G';
    };
    char bayer[5] = {
        color_char(0, 0),
        color_char(0, 1),
        color_char(1, 0),
        color_char(1, 1),
        '\0'
    };

    // 1. Write 1-layer 16-bit CFA FITS (fast, exact native data for Siril!)
    if (!fits_out.empty()) {
        std::string spec = "!" + fits_out;
        fitsfile *fptr = nullptr;
        int status = 0;
        if (fits_create_file(&fptr, spec.c_str(), &status)) {
            fits_report_error(stderr, status);
            return false;
        }
        long naxes[2] = {w, h};
        if (fits_create_img(fptr, USHORT_IMG, 2, naxes, &status)) {
            fits_report_error(stderr, status);
            fits_close_file(fptr, &status);
            return false;
        }
        char roworder[] = "TOP-DOWN";
        fits_update_key(fptr, TSTRING, "BAYERPAT", bayer, "Bayer color pattern", &status);
        fits_update_key(fptr, TSTRING, "ROWORDER", roworder, "Row order", &status);

        size_t npix = (size_t)w * h;
        std::vector<uint16_t> buf(npix);
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; ++y) {
            const uint16_t *src = raw_img + (size_t)(top + y) * stride + left;
            uint16_t *dst = buf.data() + (size_t)y * w;
            std::memcpy(dst, src, (size_t)w * sizeof(uint16_t));
        }
        long fpixel[2] = {1, 1};
        if (fits_write_pix(fptr, TUSHORT, fpixel, (long long)npix, buf.data(), &status)) {
            fits_report_error(stderr, status);
            fits_close_file(fptr, &status);
            return false;
        }
        fits_close_file(fptr, &status);
        if (status != 0) return false;
    }

    // 2. Fast in-memory 2x2 Bayer -> RGB AutoStretch preview JPEG (zero dcraw_process overhead!)
    if (!jpg_out.empty()) {
        int hw = w / 2;
        int hh = h / 2;
        size_t hnpix = (size_t)hw * hh;
        ImageData prev;
        prev.w = hw;
        prev.h = hh;
        prev.c = 3;
        for (int ch = 0; ch < 3; ++ch) prev.planes[ch].resize(hnpix);

        float black = (float)raw.imgdata.color.black;
        float maxv = (float)raw.imgdata.color.maximum;
        if (maxv <= black + 1.0f) maxv = 16383.0f;
        float inv_span = 1.0f / (maxv - black);

        // Map Bayer 2x2 offsets (dy,dx) to R/G/B
        int r_dy = 0, r_dx = 0, b_dy = 1, b_dx = 1;
        int g1_dy = 0, g1_dx = 1, g2_dy = 1, g2_dx = 0;
        int gcount = 0;
        for (int dy = 0; dy < 2; ++dy) {
            for (int dx = 0; dx < 2; ++dx) {
                char c = color_char(dy, dx);
                if (c == 'R') { r_dy = dy; r_dx = dx; }
                else if (c == 'B') { b_dy = dy; b_dx = dx; }
                else if (gcount == 0) { g1_dy = dy; g1_dx = dx; gcount++; }
                else { g2_dy = dy; g2_dx = dx; }
            }
        }

        #pragma omp parallel for schedule(static)
        for (int y = 0; y < hh; ++y) {
            const uint16_t *row0 = raw_img + (size_t)(top + y * 2) * stride + left;
            const uint16_t *row1 = raw_img + (size_t)(top + y * 2 + 1) * stride + left;
            const uint16_t *rows[2] = {row0, row1};
            size_t out_row = (size_t)y * hw;
            for (int x = 0; x < hw; ++x) {
                int bx = x * 2;
                float r = ((float)rows[r_dy][bx + r_dx] - black) * inv_span;
                float g = (0.5f * ((float)rows[g1_dy][bx + g1_dx] + (float)rows[g2_dy][bx + g2_dx]) - black) * inv_span;
                float b = ((float)rows[b_dy][bx + b_dx] - black) * inv_span;
                prev.planes[0][out_row + x] = std::clamp(r, 0.0f, 1.0f);
                prev.planes[1][out_row + x] = std::clamp(g, 0.0f, 1.0f);
                prev.planes[2][out_row + x] = std::clamp(b, 0.0f, 1.0f);
            }
        }
        if (!render_stretched_jpg(prev, jpg_out, max_w, target_bg, shadow_clip, linked)) return false;
    }

    return true;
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
    (void)full_res; // Native CFA FITS is always full sensor resolution!

    if (mode == "raw2fits") {
        if (pos.size() < 2) {
            std::fprintf(stderr, "Usage: %s --raw2fits <in.nef> <out.fit>\n", argv[0]);
            return 1;
        }
        return write_cfa_fits_and_preview(pos[0], pos[1], "", 1920, 0.20f, -2.8f, linked) ? 0 : 2;
    }

    if (mode == "prepare") {
        if (pos.size() < 3) {
            std::fprintf(stderr, "Usage: %s --prepare [--linked] <in.nef|in.fit> <out.fit> <out.jpg> [max_w] [target_bg] [clip]\n", argv[0]);
            return 1;
        }
        int max_w = (pos.size() >= 4) ? std::atoi(pos[3].c_str()) : 1920;
        float target_bg = (pos.size() >= 5) ? std::strtof(pos[4].c_str(), nullptr) : 0.20f;
        float shadow_clip = (pos.size() >= 6) ? std::strtof(pos[5].c_str(), nullptr) : -2.8f;
        bool is_fits = ends_with_ci(pos[0], ".fit") || ends_with_ci(pos[0], ".fits") || ends_with_ci(pos[0], ".fts");
        if (!is_fits) {
            return write_cfa_fits_and_preview(pos[0], pos[1], pos[2], max_w, target_bg, shadow_clip, linked) ? 0 : 2;
        }
        ImageData img;
        if (!load_fits(pos[0], img)) return 2;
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
