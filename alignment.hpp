#pragma once

#include <algorithm>
#include <cmath>
#include <vector>
#include <opencv2/core.hpp>

// Inverse mapping: a reference pixel p samples the incoming frame at R*p+t.
// Keeping unit scale and no shear prevents noisy detections distorting the sky.
struct Alignment {
    double c = 1, s = 0;
    cv::Point2d t{};
    int matches = 0;
    double rms = 0;

    cv::Point2d rotate(cv::Point2d p) const {
        return {c*p.x - s*p.y, s*p.x + c*p.y};
    }
    cv::Point2d map(cv::Point2d p) const { return rotate(p) + t; }
};

using Stars = std::vector<cv::Point2d>;
struct Match { cv::Point2d ref, frame; };

inline std::vector<Match> correspondences(const Stars &ref, const Stars &frame,
                                           const Alignment &a, double radius) {
    std::vector<Match> pairs;
    std::vector<bool> used(frame.size());
    for (auto p : ref) {
        auto expected = a.map(p);
        double best = radius*radius;
        size_t index = frame.size();
        for (size_t j = 0; j < frame.size(); ++j) {
            double dx = frame[j].x - expected.x;
            if (std::abs(dx) > radius) continue;
            double dy = frame[j].y - expected.y;
            double d = dx*dx + dy*dy;
            if (d < best && !used[j]) {
                best = d;
                index = j;
            }
        }
        if (index < frame.size()) {
            used[index] = true;
            pairs.push_back({p, frame[index]});
        }
    }
    return pairs;
}

// Find a coarse transform from widely spaced pairs of bright stars. Their
// separation is invariant under rotation, even when brightness order changes.
inline Alignment register_stars(const Stars &ref, const Stars &frame, int w, int h,
                                bool rotate = true) {
    const int available = int(std::min(ref.size(), frame.size()));
    const int minimum = std::clamp(available / 8, 6, 18);
    if (available < minimum) return {};
    const double baseline = .2 * std::min(w, h);
    Alignment best;
    auto score = [&](cv::Point2d p, cv::Point2d q, double c, double s) {
        Alignment a;
        a.c = c;
        a.s = s;
        a.t = q - a.rotate(p);
        a.matches = int(correspondences(ref, frame, a, 2.5).size());
        if (a.matches > best.matches) best = a;
    };
    const int nr = std::min(32, int(ref.size()));
    const int nf = std::min(40, int(frame.size()));
    const int enough = std::max(minimum, available / 2);
    for (int i = 0; i < nr && best.matches < enough; ++i) {
        if (!rotate) {
            for (int k = 0; k < nf && best.matches < enough; ++k)
                score(ref[i], frame[k], 1, 0);
            continue;
        }
        for (int j = 0; j < i && best.matches < enough; ++j) {
            auto u = ref[j] - ref[i];
            double d = cv::norm(u);
            if (d < baseline) continue;
            for (int k = 0; k < nf && best.matches < enough; ++k) {
                for (int l = 0; l < k; ++l) {
                    auto v = frame[l] - frame[k];
                    double len = cv::norm(v);
                    if (len == 0 || std::abs(d-len) > 2) continue;
                    double c = u.dot(v)/(d*len), s = u.cross(v)/(d*len);
                    score(ref[i], frame[k], c, s);
                    score(ref[i], frame[l], -c, -s);
                }
            }
        }
    }
    if (best.matches < minimum) return {};

    // Refit to all inliers, narrowing the search to remove spurious matches.
    for (double radius : {2.5, 1.5, 1.0}) {
        auto pairs = correspondences(ref, frame, best, radius);
        if (int(pairs.size()) < minimum) return {};
        cv::Point2d p{}, q{};
        for (auto m : pairs) { p += m.ref; q += m.frame; }
        p *= 1.0 / pairs.size();
        q *= 1.0 / pairs.size();
        double dot = 0, cross = 0, spread = 0;
        for (auto m : pairs) {
            auto u = m.ref - p, v = m.frame - q;
            dot += u.dot(v);
            cross += u.cross(v);
            spread += u.dot(u);
        }
        double norm = std::hypot(dot, cross);
        if (norm == 0 || spread < pairs.size()*baseline*baseline/4) return {};
        if (rotate) {
            best.c = dot/norm;
            best.s = cross/norm;
        }
        best.t = q - best.rotate(p);
        best.matches = int(pairs.size());
        double squared = 0;
        for (auto m : pairs) {
            auto err = best.map(m.ref) - m.frame;
            squared += err.dot(err);
        }
        best.rms = std::sqrt(squared / pairs.size());
    }
    return best;
}
