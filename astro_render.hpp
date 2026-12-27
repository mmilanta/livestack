#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct ImageData {
    int w = 0;
    int h = 0;
    int c = 0; // 1 or 3
    std::vector<float> planes[3]; // Top-down planar float in [0, 1]
};

enum class StretchMode { MTF = 0, Asinh = 1, Log = 2, Linear = 3 };

inline const char *stretch_mode_name(StretchMode mode) {
    switch (mode) {
        case StretchMode::MTF:    return "MTF";
        case StretchMode::Asinh:  return "Asinh";
        case StretchMode::Log:    return "Log";
        case StretchMode::Linear: return "Linear";
    }
    return "MTF";
}

void compute_stats(const float *plane, size_t n, float &median, float &mad);
bool load_fits(const std::string &path, ImageData &img);
void stretch_rgb(const ImageData &img, float target_bg, float shadow_clip, StretchMode mode,
                 unsigned char *dst, size_t row_stride);
void stretch_rgb32(const ImageData &img, float target_bg, float shadow_clip, StretchMode mode,
                   unsigned char *dst, size_t row_stride);
bool write_ppm(const std::string &path, const unsigned char *rgb, int w, int h);
bool render_stretched_ppm(const ImageData &img, const std::string &outpath,
                          float target_bg, float shadow_clip, StretchMode mode = StretchMode::MTF);
