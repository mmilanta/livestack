#include "native_stack.hpp"
#include "bayer.hpp"
#include "focus.hpp"
#include <cassert>
#include <random>
#include <iostream>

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
    ImageData binned, full;
    std::vector<float> scratch;
    auto small = prepare_rggb(binned, 8, 6, false, scratch, sample);
    auto green = prepare_rggb(full, 8, 6, true, scratch, sample);
    assert(binned.w == 4 && binned.h == 3 && full.w == 8 && full.h == 6);
    for (int i = 0; i < 12; ++i) {
        int x = 2*(i%4), y = 2*(i/4);
        assert(binned.planes[0][i] == sample(x,y));
        assert(binned.planes[2][i] == sample(x+1,y+1));
        assert(small[i] == .5f*(sample(x+1,y) + sample(x,y+1)));
        assert(small[i] == green[i]);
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
}

static void check_stack_focus() {
    std::vector<float> scratch;
    for (bool full : {true, false}) {
        int step = full ? 1 : 2;
        auto mean = image(.01f, 128/step);
        assert(stack_fwhm(mean, full, scratch) == 0);
        // Sample a Gaussian star on each grid with the same sensor-space width.
        for (double width : {3.8, 4.6}) {
            double sigma = width / 2.35482;
            for (int y = 0; y < mean.h; ++y) {
                for (int x = 0; x < mean.w; ++x) {
                    double dx = step*x - 64.3, dy = step*y - 65.1;
                    mean.planes[1][y*mean.w+x] = .01 + .2*std::exp(-(dx*dx+dy*dy)/(2*sigma*sigma));
                }
            }
            assert(std::abs(stack_fwhm(mean, full, scratch) - width) < .02);
        }
    }
}

int main() {
    check_bayer();
    check_stack_focus();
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

    LiveStack stack;
    Alignment fit;
    auto first = image(1);
    assert(std::string(stack.add(first, ref, 30, true, 2, fit)) == "STACKED");
    auto second = image(3);
    Stars moved;
    // A reference point (x,y) moves to (511-y+4,x) in the new frame.
    for (auto p : ref) moved.emplace_back(515-p.y,p.x);
    second.planes[1][100*512+315] = 9;
    assert(std::string(stack.add(second, moved, 30, true, 2, fit)) == "STACKED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(stack.mean.planes[1][200*512+100] == 5);
    assert(stack.mean.planes[0][200*512+100] == 2);
    assert(stack.mean.planes[0][0] == 1 && stack.weights[0] == 1);
    // A missed match leaves the stack intact. Repeated misses reset the reference.
    fit = {};
    assert(std::string(stack.add(second, {}, 10, true, 2, fit)) == "SKIPPED");
    assert(stack.count == 2 && stack.exposure == 60);
    assert(std::string(stack.add(second, {}, 10, true, 2, fit)) == "RESET");
    assert(stack.count == 1 && stack.exposure == 10);
    // At the default threshold a new field immediately replaces the old
    // preview, and the next matching frame accumulates on the new field.
    LiveStack automatic;
    auto next_field = field(5);
    automatic.add(first, ref, 30, true, 1, fit);
    assert(std::string(automatic.add(second, next_field, 10, true, 1, fit)) == "RESET");
    assert(automatic.count == 1 && automatic.mean.planes[1] == second.planes[1]);
    assert(std::string(automatic.add(first, next_field, 10, true, 1, fit)) == "STACKED");
    assert(automatic.count == 2 && automatic.exposure == 20);
    assert(automatic.mean.planes[1][100*512+315] == 5);
    // The same 90 degree rotation on the sensor grid maps (x,y) to (1031-y,x).
    LiveStack full;
    auto frame = image(1, 1024);
    full.add(frame, ref, 30, true, 2, fit, true);
    frame.planes[1][200*1024+631] = 9;
    full.add(frame, moved, 30, true, 2, fit, true);
    assert(full.count == 2 && full.mean.planes[1][400*1024+200] == 5);
    assert(cv::norm(fit.map({100,200}) - cv::Point2d(315,100)) < 1e-6);
    std::cout << "Native Bayer, focus, rotation, interpolation, coverage and reset tests passed\n";
}
