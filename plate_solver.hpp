#pragma once

#include "alignment.hpp"
#include "star_db.hpp"

#include <opencv2/core.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace astro {

struct SolveOptions {
    double fov_hint_deg = 0.0;        // Optional horizontal FOV hint (deg); 0 = blind
    double fov_tol_frac = 0.28;       // Fractional FOV tolerance around hint
    bool allow_blind_fallback = true; // Fall back to blind solve if hint fails
    int max_pattern_stars = 30;       // Brightest stars used to build query quads
    double ratio_tol = 0.014;         // Edge-ratio matching tolerance
    double max_mismatch_prob = 1e-7;  // Binomial false-positive ceiling
    int min_matches = 8;              // Minimum matched catalog stars
    double timeout_ms = 600.0;        // Max solve wall time per search pass
};

struct SkyProjection {
    bool valid = false;
    bool in_fov = false;
    double px = 0.0;       // Detection-grid X (valid when v_z > 0)
    double py = 0.0;       // Detection-grid Y (valid when v_z > 0)
    double dir_x = 0.0;    // Unit screen-space vector toward target along shortest great circle
    double dir_y = 0.0;
    double sep_deg = 0.0;  // Angular distance from optical axis (degrees)
    double off_x_fov = 0.0; // Signed horizontal offset in units of horizontal FOV (approx)
    double off_y_fov = 0.0; // Signed vertical offset in units of vertical FOV (approx)
};

struct PlateSolution {
    bool valid = false;
    cv::Matx33d R = cv::Matx33d::eye(); // Maps J2000 sky unit vector -> camera frame (x right, y down, z out)
    double focal_px = 0.0;              // Focal length in detection-grid pixels
    double k1 = 0.0;                    // Radial distortion coefficient (x_d = x_n * (1 + k1 * r^2))
    double cx = 0.0, cy = 0.0;          // Optical center in detection-grid pixels
    int det_w = 0, det_h = 0;           // Detection-grid dimensions

    double ra_deg = 0.0;                // Center J2000 RA [0, 360)
    double dec_deg = 0.0;               // Center J2000 Dec [-90, +90]
    double roll_deg = 0.0;              // Camera roll angle (deg, North-up = 0)
    double fov_w_deg = 0.0;             // Solved horizontal FOV (deg)
    double fov_h_deg = 0.0;             // Solved vertical FOV (deg)
    int matched_stars = 0;
    double rms_px = 0.0;                // Reprojection RMS in detection-grid pixels
    double mismatch_prob = 1.0;
    double solve_ms = 0.0;

    static cv::Vec3d radec_to_vec(double ra_d, double dec_d) {
        const double ra = ra_d * (M_PI / 180.0);
        const double dec = dec_d * (M_PI / 180.0);
        const double cd = std::cos(dec);
        return {cd * std::cos(ra), cd * std::sin(ra), std::sin(dec)};
    }

    SkyProjection project_sky(double target_ra_deg, double target_dec_deg) const {
        SkyProjection out;
        if (!valid || focal_px <= 0.0 || det_w <= 0 || det_h <= 0) return out;
        out.valid = true;

        const cv::Vec3d u = radec_to_vec(target_ra_deg, target_dec_deg);
        const cv::Vec3d v = R * u;
        const double vz_clamped = std::clamp(v[2], -1.0, 1.0);
        out.sep_deg = std::acos(vz_clamped) * (180.0 / M_PI);

        const double rho = std::hypot(v[0], v[1]);
        if (rho > 1e-12) {
            out.dir_x = v[0] / rho;
            out.dir_y = v[1] / rho;
        } else {
            out.dir_x = 0.0;
            out.dir_y = -1.0;
        }

        // Approximate directional offsets in FOV fractions for intuitive pan readouts.
        if (fov_w_deg > 1e-6 && fov_h_deg > 1e-6) {
            out.off_x_fov = (out.dir_x * out.sep_deg) / fov_w_deg;
            out.off_y_fov = (out.dir_y * out.sep_deg) / fov_h_deg;
        }

        if (v[2] > 0.05) {
            const double xn = v[0] / v[2];
            const double yn = v[1] / v[2];
            const double r2 = xn * xn + yn * yn;
            const double dist = 1.0 + k1 * r2;
            out.px = cx + focal_px * dist * xn;
            out.py = cy + focal_px * dist * yn;
            out.in_fov = (out.px >= 0.0 && out.px < double(det_w) &&
                          out.py >= 0.0 && out.py < double(det_h));
        }
        return out;
    }

    // Convert a detection-grid pixel (det_w x det_h) into display-image pixel coordinates
    // for a given binning factor (1, 2, or 4), matching native_stack.hpp's exact grid geometry.
    static cv::Point2d det_to_display(double px, double py, int bin) {
        if (bin == 2) return {px, py};
        const double delta = (bin - 2) * 0.25;
        const double inv_alpha = 2.0 / double(bin);
        return {(px - delta) * inv_alpha, (py - delta) * inv_alpha};
    }
};

namespace detail {

// Upper tail of Binomial(n, p): P(X >= k), computed stably in log-space.
inline double binomial_upper_tail(int n, int k, double p) {
    if (k <= 0) return 1.0;
    if (k > n) return 0.0;
    if (p <= 0.0) return 0.0;
    if (p >= 1.0) return 1.0;
    if (double(k) <= double(n) * p) return 1.0;

    const double log_p = std::log(p);
    const double log_q = std::log1p(-p);
    const double lgamma_n1 = std::lgamma(double(n + 1));

    double max_log = -std::numeric_limits<double>::infinity();
    std::vector<double> terms;
    terms.reserve(size_t(n - k + 1));
    for (int i = k; i <= n; ++i) {
        double lt = lgamma_n1 - std::lgamma(double(i + 1)) - std::lgamma(double(n - i + 1))
                  + double(i) * log_p + double(n - i) * log_q;
        terms.push_back(lt);
        if (lt > max_log) max_log = lt;
        // Terms decrease rapidly once past k > n*p; stop when negligible.
        if (lt < max_log - 40.0) break;
    }
    double sum = 0.0;
    for (double lt : terms) sum += std::exp(lt - max_log);
    return std::min(1.0, sum * std::exp(max_log));
}

inline cv::Matx33d kabsch_so3(const std::array<cv::Vec3d, 4> &sky,
                              const std::array<cv::Vec3d, 4> &cam) {
    cv::Matx33d B = cv::Matx33d::zeros();
    for (int i = 0; i < 4; ++i) {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                B(r, c) += cam[i][r] * sky[i][c];
    }
    cv::Matx33d U, Vt;
    cv::Vec3d W;
    cv::SVD::compute(B, W, U, Vt);
    cv::Matx33d R = U * Vt;
    if (cv::determinant(R) < 0.0) {
        cv::Matx33d D = cv::Matx33d::eye();
        D(2, 2) = -1.0;
        R = U * D * Vt;
    }
    return R;
}

inline cv::Matx33d rodrigues_so3(const cv::Vec3d &w) {
    const double theta = cv::norm(w);
    if (theta < 1e-12) {
        return cv::Matx33d(
            1.0,  -w[2],  w[1],
            w[2],  1.0,  -w[0],
           -w[1],  w[0],  1.0);
    }
    const cv::Vec3d a = w * (1.0 / theta);
    const double c = std::cos(theta), s = std::sin(theta), t = 1.0 - c;
    const double x = a[0], y = a[1], z = a[2];
    return cv::Matx33d(
        t*x*x + c,     t*x*y - s*z,   t*x*z + s*y,
        t*x*y + s*z,   t*y*y + c,     t*y*z - s*x,
        t*x*z - s*y,   t*y*z + s*x,   t*z*z + c);
}

inline double vec_chord(const cv::Vec3d &a, const cv::Vec3d &b) {
    return cv::norm(a - b);
}

inline void populate_derived_fields(PlateSolution &sol) {
    // Camera optical axis (+z in camera frame) in J2000 sky coordinates is row 2 of R.
    const cv::Vec3d b(sol.R(2, 0), sol.R(2, 1), sol.R(2, 2));
    double ra = std::atan2(b[1], b[0]) * (180.0 / M_PI);
    if (ra < 0.0) ra += 360.0;
    double dec = std::asin(std::clamp(b[2], -1.0, 1.0)) * (180.0 / M_PI);
    sol.ra_deg = ra;
    sol.dec_deg = dec;

    // North tangent vector at (ra, dec) projected into camera frame gives roll angle.
    const double ra_r = ra * (M_PI / 180.0);
    const double dec_r = dec * (M_PI / 180.0);
    const cv::Vec3d north(-std::sin(dec_r) * std::cos(ra_r),
                          -std::sin(dec_r) * std::sin(ra_r),
                           std::cos(dec_r));
    const cv::Vec3d n_cam = sol.R * north;
    // Upright North-up has n_cam along (0, -1, 0).
    sol.roll_deg = std::atan2(n_cam[0], -n_cam[1]) * (180.0 / M_PI);

    sol.fov_w_deg = 2.0 * std::atan(0.5 * double(sol.det_w) / sol.focal_px) * (180.0 / M_PI);
    sol.fov_h_deg = 2.0 * std::atan(0.5 * double(sol.det_h) / sol.focal_px) * (180.0 / M_PI);
}

} // namespace detail

inline PlateSolution solve_plate(const StarDatabase &db, const Stars &centroids,
                                 int det_w, int det_h, const SolveOptions &opt = {}) {
    PlateSolution best;
    if (!db.loaded() || centroids.size() < 4 || det_w <= 0 || det_h <= 0) return best;

    const auto t_start = std::chrono::steady_clock::now();
    auto pass_start = t_start;
    double pass_budget_ms = opt.timeout_ms;
    auto timed_out = [&]() {
        double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - pass_start).count();
        return ms > pass_budget_ms;
    };

    const auto &hdr = db.header();
    const CatalogStar *cat_stars = db.stars();
    const QuadEntry *quads = db.quads();
    const uint32_t mask = db.hash_mask();
    const int B = int(hdr.num_bins);

    const double cx = (det_w - 1) * 0.5;
    const double cy = (det_h - 1) * 0.5;
    const double diag_px = std::hypot(double(det_w), double(det_h));
    const int n_det = int(centroids.size());
    const int n_pat = std::min(n_det, std::max(4, opt.max_pattern_stars));

    // Reuse scratch buffers across candidate verifications.
    std::vector<uint32_t> cat_cone;
    cat_cone.reserve(512);
    struct StarPair { cv::Vec3d u; cv::Point2d p; };
    std::vector<StarPair> matched_pairs;
    matched_pairs.reserve(256);
    std::vector<uint8_t> det_used(size_t(n_det), 0);

    auto verify_and_refine = [&](cv::Matx33d R, double f, PlateSolution &out) -> bool {
        if (!(f > 0.0) || !std::isfinite(f)) return false;
        const double fov_w = 2.0 * std::atan(0.5 * det_w / f) * (180.0 / M_PI);
        if (fov_w < hdr.min_fov_deg * 0.55 || fov_w > hdr.max_fov_deg * 1.45) return false;

        double k1 = 0.0;
        const double half_diag_rad = std::atan(0.52 * diag_px / f);
        const double init_rad = std::max(8.0, 0.0085 * diag_px);

        auto match_stars = [&](double radius, int &cat_in_fov, double &rms_out) {
            matched_pairs.clear();
            cat_in_fov = 0;
            rms_out = 0.0;
            std::fill(det_used.begin(), det_used.end(), 0);

            const cv::Vec3d bore(R(2, 0), R(2, 1), R(2, 2));
            db.query_cone(bore[0], bore[1], bore[2],
                          std::min(M_PI * 0.49, half_diag_rad * 1.15), 260, cat_cone);

            const double r2_lim = radius * radius;
            double sq_sum = 0.0;
            for (uint32_t idx : cat_cone) {
                const auto &s = cat_stars[idx];
                const cv::Vec3d u(s.x, s.y, s.z);
                const cv::Vec3d v = R * u;
                if (v[2] <= 0.05) continue;
                const double xn = v[0] / v[2];
                const double yn = v[1] / v[2];
                const double dist = 1.0 + k1 * (xn * xn + yn * yn);
                const double px = cx + f * dist * xn;
                const double py = cy + f * dist * yn;
                if (px < -radius || px > det_w + radius || py < -radius || py > det_h + radius)
                    continue;
                ++cat_in_fov;

                double best_d2 = r2_lim;
                int best_j = -1;
                for (int j = 0; j < n_det; ++j) {
                    if (det_used[j]) continue;
                    double dx = centroids[j].x - px;
                    if (std::abs(dx) > radius) continue;
                    double dy = centroids[j].y - py;
                    double d2 = dx * dx + dy * dy;
                    if (d2 < best_d2) {
                        best_d2 = d2;
                        best_j = j;
                    }
                }
                if (best_j >= 0) {
                    det_used[best_j] = 1;
                    matched_pairs.push_back({u, centroids[best_j]});
                    sq_sum += best_d2;
                }
            }
            if (!matched_pairs.empty())
                rms_out = std::sqrt(sq_sum / double(matched_pairs.size()));
        };

        int cat_in_fov = 0;
        double rms = 0.0;
        match_stars(init_rad, cat_in_fov, rms);
        if (int(matched_pairs.size()) < opt.min_matches || cat_in_fov <= 0) return false;

        // Binomial false-positive test (excluding the 4 stars that formed the seed quad).
        const double area_frac = std::min(0.5, (M_PI * init_rad * init_rad) / (double(det_w) * double(det_h)));
        const double p_hit = 1.0 - std::pow(1.0 - area_frac, double(cat_in_fov));
        const double prob0 = detail::binomial_upper_tail(
            std::max(0, n_det - 4), int(matched_pairs.size()) - 4, p_hit);
        if (prob0 > opt.max_mismatch_prob) return false;

        // Gauss-Newton joint refinement of (omega_x, omega_y, omega_z, f, k1).
        const double radii[5] = {
            init_rad,
            std::max(5.0, 0.0045 * diag_px),
            std::max(3.5, 0.0028 * diag_px),
            std::max(2.5, 0.0020 * diag_px),
            std::max(2.5, 0.0020 * diag_px)
        };
        for (int iter = 0; iter < 5; ++iter) {
            if (iter > 0) match_stars(radii[iter], cat_in_fov, rms);
            if (int(matched_pairs.size()) < opt.min_matches) return false;

            const bool fit_k1 = (matched_pairs.size() >= 14) && (fov_w > 12.0);
            cv::Matx<double, 5, 5> H = cv::Matx<double, 5, 5>::zeros();
            cv::Vec<double, 5> g = cv::Vec<double, 5>::all(0.0);

            for (const auto &mp : matched_pairs) {
                const cv::Vec3d v = R * mp.u;
                if (v[2] <= 0.05) continue;
                const double inv_z = 1.0 / v[2];
                const double xn = v[0] * inv_z;
                const double yn = v[1] * inv_z;
                const double r2 = xn * xn + yn * yn;
                const double dist = 1.0 + k1 * r2;

                const double pred_x = cx + f * dist * xn;
                const double pred_y = cy + f * dist * yn;
                const double ex = pred_x - mp.p.x;
                const double ey = pred_y - mp.p.y;

                // Derivatives of (xn, yn) wrt small camera-frame rotation delta_w:
                // delta_v = delta_w x v = (wy*vz - wz*vy, wz*vx - wx*vz, wx*vy - wy*vx)
                const double dxn_dwx = -xn * yn;
                const double dxn_dwy = 1.0 + xn * xn;
                const double dxn_dwz = -yn;
                const double dyn_dwx = -(1.0 + yn * yn);
                const double dyn_dwy = xn * yn;
                const double dyn_dwz = xn;

                // Chain rule through distortion x_d = (1 + k1*r^2) * x_n
                const double dxd_dxn = dist + 2.0 * k1 * xn * xn;
                const double dxd_dyn = 2.0 * k1 * xn * yn;
                const double dyd_dxn = 2.0 * k1 * xn * yn;
                const double dyd_dyn = dist + 2.0 * k1 * yn * yn;

                cv::Vec<double, 5> Jx(
                    f * (dxd_dxn * dxn_dwx + dxd_dyn * dyn_dwx),
                    f * (dxd_dxn * dxn_dwy + dxd_dyn * dyn_dwy),
                    f * (dxd_dxn * dxn_dwz + dxd_dyn * dyn_dwz),
                    dist * xn,
                    fit_k1 ? (f * r2 * xn) : 0.0);
                cv::Vec<double, 5> Jy(
                    f * (dyd_dxn * dxn_dwx + dyd_dyn * dyn_dwx),
                    f * (dyd_dxn * dxn_dwy + dyd_dyn * dyn_dwy),
                    f * (dyd_dxn * dxn_dwz + dyd_dyn * dyn_dwz),
                    dist * yn,
                    fit_k1 ? (f * r2 * yn) : 0.0);

                H += Jx * Jx.t() + Jy * Jy.t();
                g += Jx * ex + Jy * ey;
            }
            // Light Levenberg-Marquardt damping; freeze k1 when not fitting it.
            H(0, 0) += 1e-6;
            H(1, 1) += 1e-6;
            H(2, 2) += 1e-6;
            H(3, 3) += 1e-6;
            H(4, 4) += fit_k1 ? 10.0 : 1e12;

            cv::Vec<double, 5> step;
            if (!cv::solve(H, -g, step, cv::DECOMP_CHOLESKY)) break;

            R = detail::rodrigues_so3({step[0], step[1], step[2]}) * R;
            f = std::max(10.0, f + step[3]);
            if (fit_k1) k1 = std::clamp(k1 + step[4], -0.25, 0.25);
        }

        // Final match count & probability at tightened radius.
        const double final_rad = std::max(2.5, 0.0025 * diag_px);
        match_stars(final_rad, cat_in_fov, rms);
        if (int(matched_pairs.size()) < opt.min_matches || cat_in_fov <= 0) return false;

        const double final_area = std::min(0.5, (M_PI * final_rad * final_rad) / (double(det_w) * double(det_h)));
        const double final_p = 1.0 - std::pow(1.0 - final_area, double(cat_in_fov));
        const double final_prob = detail::binomial_upper_tail(
            std::max(0, n_det - 4), int(matched_pairs.size()) - 4, final_p);
        if (final_prob > opt.max_mismatch_prob) return false;

        out.valid = true;
        out.R = R;
        out.focal_px = f;
        out.k1 = k1;
        out.cx = cx;
        out.cy = cy;
        out.det_w = det_w;
        out.det_h = det_h;
        out.matched_stars = int(matched_pairs.size());
        out.rms_px = rms;
        out.mismatch_prob = final_prob;
        detail::populate_derived_fields(out);
        return true;
    };

    // Run one search pass. If proj_fov_deg > 0, pre-project centroids onto the unit sphere
    // with that trial FOV (eliminates gnomonic distortion for wide-angle lenses!).
    // If chord_min_scale / chord_max_scale > 0, filter catalog quads by expected angular chord.
    auto run_pass = [&](double proj_fov_deg, double fov_lo_deg, double fov_hi_deg,
                        double ratio_tol) -> bool {
        const bool spherical = proj_fov_deg > 0.0;
        const double f_proj = spherical
            ? (0.5 * det_w / std::tan(0.5 * proj_fov_deg * M_PI / 180.0))
            : 0.0;

        std::vector<cv::Vec3d> unit_rays;
        if (spherical) {
            unit_rays.resize(size_t(n_pat));
            for (int i = 0; i < n_pat; ++i) {
                cv::Vec3d v(centroids[i].x - cx, centroids[i].y - cy, f_proj);
                unit_rays[i] = v * (1.0 / cv::norm(v));
            }
        }

        const double f_min = (fov_hi_deg > 0.0)
            ? (0.5 * det_w / std::tan(0.5 * std::min(150.0, fov_hi_deg) * M_PI / 180.0))
            : (0.5 * det_w / std::tan(0.5 * std::min(150.0, hdr.max_fov_deg * 1.35) * M_PI / 180.0));
        const double f_max = (fov_lo_deg > 0.0)
            ? (0.5 * det_w / std::tan(0.5 * std::max(1.0, fov_lo_deg) * M_PI / 180.0))
            : (0.5 * det_w / std::tan(0.5 * std::max(1.0, hdr.min_fov_deg * 0.65) * M_PI / 180.0));

        const double min_px_edge = 0.05 * std::min(det_w, det_h);

        auto try_quad = [&](int i0, int i1, int i2, int i3) -> bool {
            const int idx[4] = {i0, i1, i2, i3};
            struct Edge { int a, b; double d; };
            Edge edges[6];
            int ei = 0;
            for (int a = 0; a < 4; ++a) {
                for (int b = a + 1; b < 4; ++b) {
                    double d = spherical
                        ? detail::vec_chord(unit_rays[idx[a]], unit_rays[idx[b]])
                        : cv::norm(centroids[idx[a]] - centroids[idx[b]]);
                    edges[ei++] = {a, b, d};
                }
            }
            std::sort(edges, edges + 6, [](const Edge &p, const Edge &q) { return p.d < q.d; });
            const double dmax = edges[5].d;
            if (dmax <= 1e-9 || edges[0].d < 0.065 * dmax) return false;
            if (!spherical && dmax < min_px_edge) return false;

            // Compute quantized 5-ratio neighborhood.
            int lo[5], hi[5];
            double img_ratios[5];
            for (int e = 0; e < 5; ++e) {
                img_ratios[e] = edges[e].d / dmax;
                lo[e] = std::clamp(int(std::floor((img_ratios[e] - ratio_tol) * B)), 0, B - 1);
                hi[e] = std::clamp(int(std::floor((img_ratios[e] + ratio_tol) * B)), 0, B - 1);
            }

            // Compute exact pixel distance of the longest edge for scale pre-filtering.
            const int ia0 = edges[5].a, ib0 = edges[5].b;
            const double dmax_px = cv::norm(centroids[idx[ia0]] - centroids[idx[ib0]]);
            const double min_expected_chord = spherical
                ? (dmax * (fov_lo_deg / proj_fov_deg) * 0.78)
                : (2.0 * std::sin(std::atan(0.5 * dmax_px / f_max)) * 0.80);
            const double max_expected_chord = spherical
                ? (dmax * (fov_hi_deg / proj_fov_deg) * 1.28)
                : (2.0 * std::sin(std::atan(0.5 * dmax_px / f_min)) * 1.25);

            // Identify candidate longest-edge indices (handle near-tie on 2nd longest edge).
            int long_edges[2] = {5, -1};
            int n_long = 1;
            if (edges[4].d > 0.96 * dmax) {
                long_edges[1] = 4;
                n_long = 2;
            }

            // Precompute pairwise distances among the 4 image vertices for fast ratio checks.
            double img_d[4][4];
            for (int a = 0; a < 4; ++a) {
                img_d[a][a] = 0.0;
                for (int b = a + 1; b < 4; ++b) {
                    double d = spherical
                        ? detail::vec_chord(unit_rays[idx[a]], unit_rays[idx[b]])
                        : cv::norm(centroids[idx[a]] - centroids[idx[b]]);
                    img_d[a][b] = img_d[b][a] = d;
                }
            }

            for (int b0 = lo[0]; b0 <= hi[0]; ++b0)
            for (int b1 = std::max(b0, lo[1]); b1 <= hi[1]; ++b1)
            for (int b2 = std::max(b1, lo[2]); b2 <= hi[2]; ++b2)
            for (int b3 = std::max(b2, lo[3]); b3 <= hi[3]; ++b3)
            for (int b4 = std::max(b3, lo[4]); b4 <= hi[4]; ++b4) {
                const uint32_t key = pack_quad_key(uint32_t(b0), uint32_t(b1),
                                                   uint32_t(b2), uint32_t(b3), uint32_t(b4));
                uint32_t slot = hash_quad_key(key) & mask;
                while (true) {
                    const auto &qe = quads[slot];
                    if (qe.hash_key == kEmptyQuadKey) break;
                    if (qe.hash_key == key) {
                        const double cat_max = decode_chord(qe.max_chord);
                        if (cat_max >= min_expected_chord && cat_max <= max_expected_chord) {
                            cv::Vec3d u[4];
                            for (int t = 0; t < 4; ++t) {
                                const auto &cs = cat_stars[qe.s[t]];
                                u[t] = {cs.x, cs.y, cs.z};
                            }
                            double cat_d[4][4];
                            for (int a = 0; a < 4; ++a) {
                                cat_d[a][a] = 0.0;
                                for (int b = a + 1; b < 4; ++b)
                                    cat_d[a][b] = cat_d[b][a] = detail::vec_chord(u[a], u[b]);
                            }
                            const double cat_dmax = cat_d[0][1];
                            const double inv_cat = 1.0 / cat_dmax;
                            const double inv_img = 1.0 / dmax;
                            const double tol_check = ratio_tol * 1.85;

                            for (int le = 0; le < n_long; ++le) {
                                const int ia = edges[long_edges[le]].a;
                                const int ib = edges[long_edges[le]].b;
                                int rem[2], rn = 0;
                                for (int t = 0; t < 4; ++t)
                                    if (t != ia && t != ib) rem[rn++] = t;
                                const int perms[4][4] = {
                                    {ia, ib, rem[0], rem[1]},
                                    {ib, ia, rem[0], rem[1]},
                                    {ia, ib, rem[1], rem[0]},
                                    {ib, ia, rem[1], rem[0]},
                                };
                                for (const auto &pm : perms) {
                                    // Verify all 5 remaining pairwise ratios match under this assignment.
                                    if (std::abs(img_d[pm[0]][pm[2]] * inv_img - cat_d[0][2] * inv_cat) > tol_check) continue;
                                    if (std::abs(img_d[pm[0]][pm[3]] * inv_img - cat_d[0][3] * inv_cat) > tol_check) continue;
                                    if (std::abs(img_d[pm[1]][pm[2]] * inv_img - cat_d[1][2] * inv_cat) > tol_check) continue;
                                    if (std::abs(img_d[pm[1]][pm[3]] * inv_img - cat_d[1][3] * inv_cat) > tol_check) continue;
                                    if (std::abs(img_d[pm[2]][pm[3]] * inv_img - cat_d[2][3] * inv_cat) > tol_check) continue;

                                    // Estimate focal length from the 4 matched vertices (2 scalar refinement steps).
                                    cv::Point2d pts[4];
                                    for (int t = 0; t < 4; ++t) pts[t] = centroids[idx[pm[t]]];

                                    double f_est = spherical
                                        ? f_proj * (dmax / cat_dmax)
                                        : (cv::norm(pts[0] - pts[1]) / (2.0 * std::tan(std::asin(std::min(0.999, 0.5 * cat_dmax)))));
                                    if (!(f_est >= f_min * 0.75 && f_est <= f_max * 1.35)) continue;

                                    std::array<cv::Vec3d, 4> cam_v;
                                    for (int it = 0; it < 2; ++it) {
                                        for (int t = 0; t < 4; ++t) {
                                            cv::Vec3d v(pts[t].x - cx, pts[t].y - cy, f_est);
                                            cam_v[t] = v * (1.0 / cv::norm(v));
                                        }
                                        double sum_img = 0.0, sum_cat = 0.0;
                                        for (int a = 0; a < 4; ++a) {
                                            for (int b = a + 1; b < 4; ++b) {
                                                sum_img += detail::vec_chord(cam_v[a], cam_v[b]);
                                                sum_cat += cat_d[a][b];
                                            }
                                        }
                                        if (sum_cat > 1e-9 && sum_img > 1e-9)
                                            f_est *= (sum_img / sum_cat);
                                    }
                                    if (!(f_est >= f_min * 0.8 && f_est <= f_max * 1.25)) continue;

                                    for (int t = 0; t < 4; ++t) {
                                        cv::Vec3d v(pts[t].x - cx, pts[t].y - cy, f_est);
                                        cam_v[t] = v * (1.0 / cv::norm(v));
                                    }
                                    std::array<cv::Vec3d, 4> sky_v = {u[0], u[1], u[2], u[3]};
                                    cv::Matx33d R = detail::kabsch_so3(sky_v, cam_v);

                                    // Fast 4-star reprojection gate (also rejects mirror reflections!).
                                    const double gate = std::max(14.0, 0.014 * diag_px);
                                    const double gate2 = gate * gate;
                                    bool quad_ok = true;
                                    for (int t = 0; t < 4; ++t) {
                                        cv::Vec3d pv = R * sky_v[t];
                                        if (pv[2] <= 0.05) { quad_ok = false; break; }
                                        double ex = cx + f_est * (pv[0] / pv[2]) - pts[t].x;
                                        double ey = cy + f_est * (pv[1] / pv[2]) - pts[t].y;
                                        if (ex * ex + ey * ey > gate2) { quad_ok = false; break; }
                                    }
                                    if (!quad_ok) continue;

                                    PlateSolution candidate;
                                    if (verify_and_refine(R, f_est, candidate)) {
                                        best = candidate;
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                    slot = (slot + 1) & mask;
                }
            }
            return false;
        };

        // Progressive brightest-first 4-star quad enumeration.
        int checks = 0;
        for (int n = 3; n < n_pat; ++n) {
            for (int i = 0; i < n - 2; ++i) {
                for (int j = i + 1; j < n - 1; ++j) {
                    for (int k = j + 1; k < n; ++k) {
                        if ((++checks & 63) == 0 && timed_out()) return false;
                        if (try_quad(i, j, k, n)) return true;
                    }
                }
            }
        }
        return false;
    };

    bool solved = false;
    if (opt.fov_hint_deg > 0.0) {
        pass_start = std::chrono::steady_clock::now();
        pass_budget_ms = std::min(opt.timeout_ms, 350.0);
        const double lo = opt.fov_hint_deg * (1.0 - opt.fov_tol_frac);
        const double hi = opt.fov_hint_deg * (1.0 + opt.fov_tol_frac);
        solved = run_pass(opt.fov_hint_deg, lo, hi, opt.ratio_tol);
    }
    if (!solved && (opt.fov_hint_deg <= 0.0 || opt.allow_blind_fallback)) {
        // Blind pass 1: pixel-space ratios (covers ~5°–32° FOV fast).
        pass_start = std::chrono::steady_clock::now();
        pass_budget_ms = opt.timeout_ms;
        solved = run_pass(0.0, 0.0, 0.0, opt.ratio_tol * 1.15);
    }
    if (!solved && (opt.fov_hint_deg <= 0.0 || opt.allow_blind_fallback)) {
        // Blind pass 2: wide-angle spherical pre-projection (covers ~26°–62° FOV where gnomonic stretch is large).
        pass_start = std::chrono::steady_clock::now();
        pass_budget_ms = std::min(opt.timeout_ms, 350.0);
        solved = run_pass(42.0, 26.0, 62.0, opt.ratio_tol * 1.25);
    }

    best.solve_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t_start).count();
    return best;
}

} // namespace astro
