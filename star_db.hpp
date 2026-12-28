#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace astro {

static constexpr char kStarDbMagic[8] = {'L', 'S', 'T', 'R', 'D', 'B', '0', '1'};
static constexpr uint32_t kStarDbVersion = 1;
static constexpr uint32_t kEmptyQuadKey = 0xFFFFFFFFu;

struct StarDbHeader {
    char magic[8];
    uint32_t version;
    uint32_t num_stars;
    uint32_t num_pattern_stars;
    uint32_t hash_size;      // power of 2
    uint32_t num_patterns;
    uint32_t num_bins;       // ratio quantization bins (<= 63)
    float min_fov_deg;
    float max_fov_deg;
    uint32_t grid_n;         // cube-sphere grid per face
    uint32_t reserved[5];
};
static_assert(sizeof(StarDbHeader) == 64, "StarDbHeader must be 64 bytes");

struct CatalogStar {
    float x, y, z;           // J2000 unit vector
    float mag;               // Visual magnitude (sorted ascending)
};
static_assert(sizeof(CatalogStar) == 16, "CatalogStar must be 16 bytes");

struct QuadEntry {
    uint32_t hash_key;       // packed 5 quantized ratios (6 bits each), or kEmptyQuadKey
    uint16_t s[4];           // star indices into CatalogStar[], (s[0], s[1]) is longest edge
    uint16_t max_chord;      // quantized chord length in [0, 2] -> [0, 65535]
    uint16_t scale_id;       // scale band index
};
static_assert(sizeof(QuadEntry) == 16, "QuadEntry must be 16 bytes");

inline uint32_t pack_quad_key(uint32_t b0, uint32_t b1, uint32_t b2, uint32_t b3, uint32_t b4) {
    return (b0 & 63u) | ((b1 & 63u) << 6) | ((b2 & 63u) << 12)
         | ((b3 & 63u) << 18) | ((b4 & 63u) << 24);
}

inline uint32_t hash_quad_key(uint32_t key) {
    key ^= key >> 16;
    key *= 0x7feb352du;
    key ^= key >> 15;
    key *= 0x846ca68bu;
    key ^= key >> 16;
    return key;
}

inline uint16_t encode_chord(double chord) {
    double scaled = std::clamp(chord * (65535.0 / 2.0), 0.0, 65535.0);
    return uint16_t(std::lround(scaled));
}

inline double decode_chord(uint16_t q) {
    return double(q) * (2.0 / 65535.0);
}

// Map a unit vector (x, y, z) to a cube-sphere cell in [0, 6 * n * n).
inline uint32_t cube_sphere_cell(double x, double y, double z, uint32_t n) {
    double ax = std::abs(x), ay = std::abs(y), az = std::abs(z);
    uint32_t face = 0;
    double u = 0, v = 0, ma = 1;
    if (ax >= ay && ax >= az) {
        ma = ax;
        if (x >= 0) { face = 0; u = y; v = z; }
        else        { face = 1; u = -y; v = z; }
    } else if (ay >= ax && ay >= az) {
        ma = ay;
        if (y >= 0) { face = 2; u = -x; v = z; }
        else        { face = 3; u = x; v = z; }
    } else {
        ma = az;
        if (z >= 0) { face = 4; u = x; v = y; }
        else        { face = 5; u = x; v = -y; }
    }
    double fu = 0.5 * (u / ma + 1.0);
    double fv = 0.5 * (v / ma + 1.0);
    uint32_t iu = uint32_t(std::clamp(int(std::floor(fu * n)), 0, int(n) - 1));
    uint32_t iv = uint32_t(std::clamp(int(std::floor(fv * n)), 0, int(n) - 1));
    return (face * n + iv) * n + iu;
}

// Compute approximate center unit vector and half-angular-radius of a cube-sphere cell.
inline void cube_cell_center(uint32_t face, uint32_t iu, uint32_t iv, uint32_t n,
                             double &cx, double &cy, double &cz) {
    double u = (2.0 * (iu + 0.5) / n) - 1.0;
    double v = (2.0 * (iv + 0.5) / n) - 1.0;
    double x = 0, y = 0, z = 0;
    switch (face) {
        case 0: x =  1; y =  u; z =  v; break;
        case 1: x = -1; y = -u; z =  v; break;
        case 2: x = -u; y =  1; z =  v; break;
        case 3: x =  u; y = -1; z =  v; break;
        case 4: x =  u; y =  v; z =  1; break;
        default: x = u; y = -v; z = -1; break;
    }
    double inv = 1.0 / std::sqrt(x * x + y * y + z * z);
    cx = x * inv;
    cy = y * inv;
    cz = z * inv;
}

class StarDatabase {
public:
    StarDatabase() = default;
    ~StarDatabase() { close(); }

    StarDatabase(const StarDatabase &) = delete;
    StarDatabase &operator=(const StarDatabase &) = delete;

    StarDatabase(StarDatabase &&other) noexcept { move_from(other); }
    StarDatabase &operator=(StarDatabase &&other) noexcept {
        if (this != &other) {
            close();
            move_from(other);
        }
        return *this;
    }

    bool load(const std::string &path, std::string *err = nullptr) {
        close();
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            if (err) *err = "cannot open star database: " + path;
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < ssize_t(sizeof(StarDbHeader))) {
            ::close(fd);
            if (err) *err = "invalid star database file size: " + path;
            return false;
        }
        size_t fsize = size_t(st.st_size);
        void *ptr = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (ptr == MAP_FAILED) {
            if (err) *err = "mmap failed for star database: " + path;
            return false;
        }

        const auto *base = static_cast<const uint8_t *>(ptr);
        StarDbHeader hdr{};
        std::memcpy(&hdr, base, sizeof(hdr));
        if (std::memcmp(hdr.magic, kStarDbMagic, 8) != 0 || hdr.version != kStarDbVersion) {
            ::munmap(ptr, fsize);
            if (err) *err = "unrecognized star database header: " + path;
            return false;
        }
        if (hdr.hash_size == 0 || (hdr.hash_size & (hdr.hash_size - 1)) != 0 ||
            hdr.grid_n == 0 || hdr.num_bins == 0 || hdr.num_bins > 63) {
            ::munmap(ptr, fsize);
            if (err) *err = "corrupt star database parameters: " + path;
            return false;
        }

        const size_t num_cells = 6ull * hdr.grid_n * hdr.grid_n;
        const size_t off_stars = sizeof(StarDbHeader);
        const size_t off_offsets = off_stars + size_t(hdr.num_stars) * sizeof(CatalogStar);
        const size_t off_cell_stars = off_offsets + (num_cells + 1) * sizeof(uint32_t);
        // Align quad table to 16 bytes
        const size_t off_quads = (off_cell_stars + size_t(hdr.num_stars) * sizeof(uint32_t) + 15ull) & ~15ull;
        const size_t expected_size = off_quads + size_t(hdr.hash_size) * sizeof(QuadEntry);
        if (fsize < expected_size) {
            ::munmap(ptr, fsize);
            if (err) *err = "truncated star database: " + path;
            return false;
        }

        map_ptr_ = ptr;
        map_size_ = fsize;
        hdr_ = hdr;
        stars_ = reinterpret_cast<const CatalogStar *>(base + off_stars);
        cell_offsets_ = reinterpret_cast<const uint32_t *>(base + off_offsets);
        cell_stars_ = reinterpret_cast<const uint32_t *>(base + off_cell_stars);
        quads_ = reinterpret_cast<const QuadEntry *>(base + off_quads);
        return true;
    }

    void close() {
        if (map_ptr_) {
            ::munmap(map_ptr_, map_size_);
            map_ptr_ = nullptr;
            map_size_ = 0;
        }
        hdr_ = {};
        stars_ = nullptr;
        cell_offsets_ = nullptr;
        cell_stars_ = nullptr;
        quads_ = nullptr;
    }

    bool loaded() const { return map_ptr_ != nullptr; }
    const StarDbHeader &header() const { return hdr_; }
    const CatalogStar *stars() const { return stars_; }
    const QuadEntry *quads() const { return quads_; }
    uint32_t hash_mask() const { return hdr_.hash_size - 1; }

    // Collect catalog star indices within cone angle `radius_rad` of unit vector (bx, by, bz),
    // returning at most `max_stars` brightest stars (sorted ascending by magnitude / index).
    void query_cone(double bx, double by, double bz, double radius_rad,
                    size_t max_stars, std::vector<uint32_t> &out) const {
        out.clear();
        if (!loaded()) return;
        const uint32_t n = hdr_.grid_n;
        // Max half-diagonal of a cube cell on the unit sphere is bounded by sqrt(2) / n rad.
        const double cell_pad = 1.5 / double(n);
        const double cos_cell = std::cos(std::min(M_PI, radius_rad + cell_pad));
        const double cos_r = std::cos(std::min(M_PI, radius_rad));

        for (uint32_t face = 0; face < 6; ++face) {
            for (uint32_t iv = 0; iv < n; ++iv) {
                for (uint32_t iu = 0; iu < n; ++iu) {
                    double cx, cy, cz;
                    cube_cell_center(face, iu, iv, n, cx, cy, cz);
                    if (cx * bx + cy * by + cz * bz < cos_cell) continue;
                    uint32_t cell = (face * n + iv) * n + iu;
                    uint32_t beg = cell_offsets_[cell];
                    uint32_t end = cell_offsets_[cell + 1];
                    for (uint32_t i = beg; i < end; ++i) {
                        uint32_t idx = cell_stars_[i];
                        const auto &s = stars_[idx];
                        if (double(s.x) * bx + double(s.y) * by + double(s.z) * bz >= cos_r)
                            out.push_back(idx);
                    }
                }
            }
        }
        // Keep the brightest `max_stars` by magnitude.
        auto brighter = [&](uint32_t a, uint32_t b) { return stars_[a].mag < stars_[b].mag; };
        if (out.size() > max_stars) {
            std::nth_element(out.begin(), out.begin() + max_stars, out.end(), brighter);
            out.resize(max_stars);
        }
        std::sort(out.begin(), out.end(), brighter);
    }

private:
    void move_from(StarDatabase &other) noexcept {
        map_ptr_ = other.map_ptr_;
        map_size_ = other.map_size_;
        hdr_ = other.hdr_;
        stars_ = other.stars_;
        cell_offsets_ = other.cell_offsets_;
        cell_stars_ = other.cell_stars_;
        quads_ = other.quads_;
        other.map_ptr_ = nullptr;
        other.map_size_ = 0;
        other.stars_ = nullptr;
        other.cell_offsets_ = nullptr;
        other.cell_stars_ = nullptr;
        other.quads_ = nullptr;
    }

    void *map_ptr_ = nullptr;
    size_t map_size_ = 0;
    StarDbHeader hdr_{};
    const CatalogStar *stars_ = nullptr;
    const uint32_t *cell_offsets_ = nullptr;
    const uint32_t *cell_stars_ = nullptr;
    const QuadEntry *quads_ = nullptr;
};

} // namespace astro
