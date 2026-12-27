#include "bayer.hpp"
#include "native_stack.hpp"
#include "focus.hpp"

#include <libraw/libraw.h>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <stdexcept>

struct Calibration {
    ImageData dark, flat;
    std::vector<float> focus_green;

    Calibration(const std::string &dark_path, const std::string &flat_path) {
        auto load = [](const std::string &path, ImageData &img) {
            if (path == "-") return;
            if (!load_fits(path, img) || img.c != 1)
                throw std::runtime_error("Expected a single-plane master FITS: " + path);
        };
        load(dark_path, dark);
        load(flat_path, flat);
        for (auto &v : dark.planes[0]) v *= 65535.f;
        if (flat.w) {
            auto &values = flat.planes[0];
            float mean = std::accumulate(values.begin(), values.end(), 0.0) / values.size();
            if (!(mean > 0)) throw std::runtime_error("Empty master flat");
            for (auto &v : values) v = mean / std::max(v, mean*.01f);
        }
    }

    FocusStats decode(const std::string &path, ImageData &img, double &seconds, int bin) {
        LibRaw raw;
        int rc = raw.open_file(path.c_str());
        if (!rc) rc = raw.unpack();
        if (rc) throw std::runtime_error(libraw_strerror(rc));
        const auto &sz = raw.imgdata.sizes;
        const auto &color = raw.imgdata.color;
        const auto *pixels = raw.imgdata.rawdata.raw_image;
        const int W = sz.width & ~1, H = sz.height & ~1;
        if (!pixels || W < 32 || H < 32 || raw.COLOR(0,0) != 0 || raw.COLOR(1,1) != 2 ||
            !(raw.COLOR(0,1)&1) || !(raw.COLOR(1,0)&1))
            throw std::runtime_error("Expected RGGB NEF sensor data");
        for (const auto *master : {&dark, &flat})
            if (master->w && (master->w != W || master->h != H))
                throw std::runtime_error("Master dimensions differ from NEF");
        int pitch = sz.raw_pitch ? sz.raw_pitch / sizeof(*pixels) : sz.raw_width;
        pixels += sz.top_margin * pitch + sz.left_margin;
        seconds = raw.imgdata.other.shutter;
        const float black = color.black;
        const float limit = color.linear_max[1] > 0 ? color.linear_max[1] : color.maximum;
        auto sample = [&](int x, int y) {
            int k = y*W+x;
            float offset = dark.w ? dark.planes[0][k] : black;
            float gain = flat.w ? flat.planes[0][k] : 1.f;
            return (pixels[y*pitch+x] - offset) * gain / 65535.f;
        };
        const float *green = prepare_rggb(img, W, H, bin, focus_green, sample);
        return measure_focus(green,W/2,H/2,[&](int x,int y,bool &clipped){
            clipped |= limit > 0 && pixels[y*pitch+x] >= .98f*limit;
            return sample(x,y);
        });
    }
};

int main(int argc, char **argv) {
    if (argc != 11) {
        std::cerr << "Use ./livestack to start the native worker\n";
        return 2;
    }
    try {
        Calibration calibration(argv[2], argv[3]);
        int width = std::stoi(argv[4]);
        float stretch = std::stof(argv[5]), clip = std::stof(argv[6]);
        bool linked = std::stoi(argv[7]), rotate = std::stoi(argv[8]);
        int max_misses = std::stoi(argv[9]);
        int bin = std::stoi(argv[10]);
        if (bin != 1 && bin != 2 && bin != 4)
            throw std::invalid_argument("Unsupported bin factor (expected 1, 2, or 4)");
        LiveStack stack;
        double stack_width = 0;
        ImageData image;
        std::cout << "READY" << std::endl;
        std::string path;
        while (std::getline(std::cin,path)) {
            if (path == "RESET") {
                stack = LiveStack{};
                stack_width = 0;
                std::cout << "READY" << std::endl;
                continue;
            }
            double seconds = 0;
            FocusStats focus;
            try {
                focus = calibration.decode(path, image, seconds, bin);
            } catch (const std::runtime_error &error) {
                std::cerr << path << ": " << error.what() << '\n';
                std::cout << "ERROR" << std::endl;
                continue;
            }
            Alignment a;
            std::string status = stack.add(image, focus.centroids, seconds, rotate, max_misses, a, bin);
            if (status != "SKIPPED") {
                stack_width = bin == 1 && stack.count == 1 ? focus.fwhm
                    : stack_fwhm(stack.mean, bin, calibration.focus_green);
                if (!render_stretched_ppm(stack.mean, argv[1], width, stretch, clip, linked))
                    throw std::runtime_error("Could not write live preview");
            }
            cv::Point2d center((image.w*bin/2 - 1)*.5, (image.h*bin/2 - 1)*.5);
            auto shift = (a.map(center) - center) * 2;
            std::cout << status << ' ' << stack.count << ' ' << focus.stars << ' ' << focus.fwhm
                      << ' ' << stack.exposure << ' ' << shift.x << ' ' << shift.y
                      << ' ' << std::atan2(a.s,a.c)*180/CV_PI << ' ' << a.matches
                      << ' ' << a.rms*2 << ' ' << stack_width << std::endl;
        }
    } catch (const std::exception &error) {
        std::cerr << "Native stack failed: " << error.what() << '\n';
        return 1;
    }
}
