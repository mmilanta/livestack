#include "native_stack.hpp"
#include "bayer.hpp"
#include "focus.hpp"
#include <cassert>
#include <cmath>
#include <iostream>
#include <random>
#include <stdexcept>

static Stars field(unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> pos(40, 470);
    Stars stars;
    for (int i = 0; i < 100; ++i) stars.emplace_back(pos(rng), pos(rng));
    return stars;
}

static ImageData image(float value, int side = 512) {
    ImageData img{side, side, 3, {}};
    for (auto &p : img.planes) p.assign(img.w * img.h, value);
    return img;
}

static void check_bayer() {
    // Different linear gradients per channel are exactly recoverable inside.
    auto value = [](int ch, int x, int y) { return float(100*ch + (ch+1)*x + 10*y); };
    auto sample = [&](int x, int y) { return value((x&1)+(y&1), x, y); };
    ImageData full, bin2, bin4;
    std::vector<float> scratch_full, scratch_bin2, scratch_bin4;
    auto green_full = prepare_rggb(full, 8, 6, 1, scratch_full, sample);
    auto green_bin2 = prepare_rggb(bin2, 8, 6, 2, scratch_bin2, sample);
    auto green_bin4 = prepare_rggb(bin4, 8, 6, 4, scratch_bin4, sample);
    assert(full.w == 8 && full.h == 6);
    assert(bin2.w == 4 && bin2.h == 3);
    assert(bin4.w == 2 && bin4.h == 1);
    for (int i = 0; i < 12; ++i) {
        int x = 2*(i%4), y = 2*(i/4);
        assert(bin2.planes[0][i] == sample(x,y));
        assert(bin2.planes[2][i] == sample(x+1,y+1));
        assert(green_bin2[i] == .5f*(sample(x+1,y) + sample(x,y+1)));
        assert(green_bin2[i] == green_full[i]);
        assert(green_bin2[i] == green_bin4[i]);
    }
    for (int x = 0; x < 2; ++x) {
        for (int ch = 0; ch < 3; ++ch) {
            float expected = .25f * (bin2.planes[ch][2*x] + bin2.planes[ch][2*x+1]
                                   + bin2.planes[ch][4+2*x] + bin2.planes[ch][4+2*x+1]);
            assert(std::abs(bin4.planes[ch][x] - expected) < 1e-5f);
        }
    }
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 8; ++x) {
            assert(full.planes[(x&1)+(y&1)][8*y+x] == sample(x,y));
            if (x && x < 7 && y && y < 5)
                for (int c = 0; c < 3; ++c)
                    assert(full.planes[c][8*y+x] == value(c,x,y));
        }
    }
    assert(full.planes[2][0] == sample(1,1));
    assert(full.planes[0][47] == sample(6,4));

    // Odd Bayer-block width (10x8 -> w=5, bw=2, bh=2) populates full focus_green too.
    ImageData odd_w;
    std::vector<float> scratch_odd;
    auto green_odd = prepare_rggb(odd_w, 10, 8, 4, scratch_odd, sample);
    assert(odd_w.w == 2 && odd_w.h == 2);
    for (int by = 0; by < 4; ++by)
        for (int bx = 0; bx < 5; ++bx)
            assert(green_odd[by*5+bx] == .5f*(sample(2*bx+1, 2*by) + sample(2*bx, 2*by+1)));

    bool rejected = false;
    try {
        prepare_rggb(bin4, 8, 6, 3, scratch_bin4, sample);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    assert(rejected);
}

static void check_stack_focus() {
    std::vector<float> scratch;
    for (int bin : {1, 2, 4}) {
        auto mean = image(.01f, 256/bin);
        assert(stack_fwhm(mean, bin, scratch) == 0);
        // Sample a Gaussian star on each grid with the same sensor-space width.
        auto widths = (bin == 4) ? std::vector<double>{6.8, 7.6} : std::vector<double>{3.8, 4.6};
        for (double width : widths) {
            double sigma = width / 2.35482;
            for (int y = 0; y < mean.h; ++y) {
                for (int x = 0; x < mean.w; ++x) {
                    double dx = bin*x - 128.3, dy = bin*y - 129.1;
                    mean.planes[1][y*mean.w+x] = .01 + .2*std::exp(-(dx*dx+dy*dy)/(2*sigma*sigma));
                }
            }
            assert(std::abs(stack_fwhm(mean, bin, scratch) - width) < .03);
        }
    }
}

static void check_stretch_stride() {
    // Non-4-multiple width (5 px => 15 bytes/row) with 4-byte-aligned QImage stride (16 bytes).
    ImageData img{5, 3, 3, {}};
    for (int ch = 0; ch < 3; ++ch) {
        img.planes[ch].resize(15);
        for (int i = 0; i < 15; ++i) img.planes[ch][i] = 0.05f + 0.01f * i;
    }
    const size_t stride = 16;
    std::vector<unsigned char> buf(stride * img.h, 0xA5);
    stretch_rgb(img, 0.20f, -2.8f, false, buf.data(), stride);
    for (int y = 0; y < img.h; ++y) {
        assert(buf[y * stride + 15] == 0xA5); // padding byte untouched
        assert(buf[y * stride + 0] <= buf[y * stride + 12]); // monotonic across row
    }
}

int main() {
    check_bayer();
    check_stack_focus();
    check_stretch_stride();
    auto ref = field(1);
    cv::Point2d center(255.5, 255.5);
    for (double degrees : {0., .005, -1.5, 6., 90., -152.}) {
        double angle = degrees*CV_PI/180;
        Alignment target;
        target.c = std::cos(angle);
        target.s = std::sin(angle);
        target.t = center - target.rotate(center) + cv::Point2d(5.1, -3.2);
        Stars input;
        for (auto p : ref) input.push_back(target.map(p));
        // Change brightness order, drop stars and introduce unrelated detections.
        std::shuffle(input.begin(), input.end(), std::mt19937(2));
        input.resize(80);
        auto other = field(3);
        input.insert(input.begin(), other.begin(), other.begin()+10);
        Alignment fit = register_stars(ref, input, 512, 512);
        assert(fit.matches >= 80);
        for (auto p : ref) assert(cv::norm(fit.map(p) - target.map(p)) < .1);
        if (!degrees)
            assert(register_stars(ref, input, 512, 512, false).matches >= 80);
    }
    assert(!register_stars(ref, field(5), 512, 512).matches);
    assert(!register_stars(ref, {}, 512, 512).matches);

    // 2x2 binned stacking, coverage, skip and reset.
    LiveStack stack;
    Alignment fit;
    auto first = image(1);
    assert(std::string(stack.add(first, ref, 30, true, 2, fit, 2)) == "STACKED");
    auto second = image(3);
    Stars moved;
    // A reference point (x,y) moves to (511-y+4,x) in the new frame.
    for (auto p : ref) moved.emplace_back(515-p.y,p.x);
    second.planes[1][100*512+315] = 9;
    assert(std::string(stack.add(second, moved, 30, true, 2, fit, 2)) == "STACKED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(stack.mean.planes[1][200*512+100] == 5);
    assert(stack.mean.planes[0][200*512+100] == 2);
    assert(stack.mean.planes[0][0] == 1 && stack.weights[0] == 1);
    // A missed match leaves the stack intact. Repeated misses reset the reference.
    fit = {};
    assert(std::string(stack.add(second, {}, 10, true, 2, fit, 2)) == "SKIPPED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(std::string(stack.add(second, {}, 10, true, 2, fit, 2)) == "RESET");
    assert(stack.count == 1 && stack.exposure == 10);

    // At the default threshold a new field immediately replaces the old
    // preview, and the next matching frame accumulates on the new field.
    LiveStack automatic;
    auto next_field = field(5);
    automatic.add(first, ref, 30, true, 1, fit, 2);
    assert(std::string(automatic.add(second, next_field, 10, true, 1, fit, 2)) == "RESET");
    assert(automatic.count == 1 && automatic.mean.planes[1] == second.planes[1]);
    assert(std::string(automatic.add(first, next_field, 10, true, 1, fit, 2)) == "STACKED");
    assert(automatic.count == 2 && automatic.exposure == 20);
    assert(automatic.mean.planes[1][100*512+315] == 5);

    // Default bin=1 (full sensor resolution): (x,y) maps to (1031-y,x).
    LiveStack full;
    auto frame = image(1, 1024);
    full.add(frame, ref, 30, true, 2, fit);
    frame.planes[1][200*1024+631] = 9;
    full.add(frame, moved, 30, true, 2, fit);
    assert(full.count == 2 && full.mean.planes[1][400*1024+200] == 5);
    assert(cv::norm(fit.map({100,200}) - cv::Point2d(315,100)) < 1e-6);

    // 4x4 binned stacking: (x,y) maps to (257-y,x).
    LiveStack bin4;
    auto small1 = image(1, 256);
    auto small2 = image(3, 256);
    small2.planes[1][50*256+157] = 9;
    assert(std::string(bin4.add(small1, ref, 30, true, 2, fit, 4)) == "STACKED");
    assert(std::string(bin4.add(small2, moved, 30, true, 2, fit, 4)) == "STACKED");
    assert(bin4.count == 2 && bin4.exposure == 60);
    assert(bin4.mean.planes[1][100*256+50] == 5);
    assert(bin4.mean.planes[0][100*256+50] == 2);
    assert(bin4.mean.planes[0][0] == 1 && bin4.weights[0] == 1);

    std::cout << "Native Bayer, bin 1/2/4, focus, rotation, interpolation, coverage and reset tests passed\n";
}
