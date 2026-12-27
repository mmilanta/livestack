#pragma once

#include <libraw/libraw.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

struct NefRaw : LibRaw {
    const unpacker_data_t &unpacker() const { return libraw_internal_data.unpacker_data; }
};

struct NikonLosslessTables {
    struct HuffEntry8 {
        uint8_t code_len;
        uint8_t diff_bits;
    };
    struct FastEntry12 {
        int16_t diff;
        uint8_t total_bits; // 0 = slow path (code_len + diff_bits > 12)
        uint8_t pad;
    };

    HuffEntry8 huff8[256]{};
    FastEntry12 fast12[4096]{};

    explicit NikonLosslessTables(const uint8_t *tree) {
        uint32_t code = 0;
        int sym_idx = 0;
        for (int len = 1; len <= 16; ++len) {
            int count = tree[len - 1];
            for (int i = 0; i < count; ++i) {
                uint8_t sym = tree[16 + sym_idx++];
                uint32_t fill8 = 1u << (8 - len);
                uint32_t base8 = code << (8 - len);
                for (uint32_t j = 0; j < fill8; ++j)
                    huff8[base8 + j] = {uint8_t(len), sym};

                int total = len + sym;
                if (total <= 12) {
                    uint32_t diff_count = 1u << sym;
                    uint32_t tail_fill = 1u << (12 - total);
                    for (uint32_t d = 0; d < diff_count; ++d) {
                        int32_t diff = int32_t(d);
                        if (sym > 0 && !(d & (1u << (sym - 1))))
                            diff -= int32_t((1u << sym) - 1);
                        uint32_t prefix = ((code << sym) | d) << (12 - total);
                        for (uint32_t t = 0; t < tail_fill; ++t)
                            fast12[prefix + t] = {int16_t(diff), uint8_t(total), 0};
                    }
                }
                ++code;
            }
            code <<= 1;
        }
    }
};

inline const NikonLosslessTables &nikon_lossless_tables_12() {
    static constexpr uint8_t kTree12[29] = {
        0,1,4,2,3,1,2,0,0,0,0,0,0,0,0,0,
        5,4,6,3,7,2,8,1,9,0,10,11,12
    };
    static const NikonLosslessTables tbl(kTree12);
    return tbl;
}

inline const NikonLosslessTables &nikon_lossless_tables_14() {
    static constexpr uint8_t kTree14[31] = {
        0,1,4,2,2,3,1,2,0,0,0,0,0,0,0,0,
        7,6,8,5,9,4,10,3,11,12,2,0,1,13,14
    };
    static const NikonLosslessTables tbl(kTree14);
    return tbl;
}

inline bool decode_nikon_lossless_stream(const NikonLosslessTables &tbl,
                                         const uint8_t *src, size_t src_len,
                                         const uint16_t init_vpred[2][2],
                                         int raw_w, int raw_h, int bps,
                                         uint16_t *dst) {
    if (raw_w < 2 || (raw_w & 1) || raw_h < 2 || src_len == 0) return false;
    const uint32_t max_val = (1u << bps) - 1u;

    auto load_be32 = [](const uint8_t *q) -> uint32_t {
        uint32_t v;
        std::memcpy(&v, q, sizeof(v));
        return __builtin_bswap32(v);
    };

    const uint8_t *p = src;
    const uint8_t *const end = src + src_len;
    const uint8_t *const safe_end = src_len >= 4 ? end - 4 : src;

    uint64_t bitbuf = 0;
    int bits_left = 0;
    while (bits_left <= 56 && p < end) {
        bitbuf |= uint64_t(*p++) << (56 - bits_left);
        bits_left += 8;
    }

    auto refill = [&]() {
        if (__builtin_expect(p <= safe_end, 1)) {
            bitbuf |= uint64_t(load_be32(p)) << (32 - bits_left);
            p += 4;
            bits_left += 32;
        } else {
            while (bits_left <= 56 && p < end) {
                bitbuf |= uint64_t(*p++) << (56 - bits_left);
                bits_left += 8;
            }
        }
    };

    auto next_diff = [&]() -> int32_t {
        if (__builtin_expect(bits_left < 24, 0)) refill();
        auto fe = tbl.fast12[bitbuf >> 52];
        if (__builtin_expect(fe.total_bits != 0, 1)) {
            bitbuf <<= fe.total_bits;
            bits_left -= fe.total_bits;
            return fe.diff;
        }
        auto e = tbl.huff8[bitbuf >> 56];
        bitbuf <<= e.code_len;
        int len = e.diff_bits;
        int32_t v = int32_t((bitbuf >> 1) >> (63 - len));
        int32_t neg = ~int32_t(int64_t(bitbuf) >> 63);
        int32_t diff = v - (neg & ((1 << len) - 1));
        bitbuf <<= len;
        bits_left -= (e.code_len + len);
        return diff;
    };

    int32_t vpred[2][2] = {
        {init_vpred[0][0], init_vpred[0][1]},
        {init_vpred[1][0], init_vpred[1][1]}
    };

    for (int r = 0; r < raw_h; ++r) {
        int32_t h0 = (vpred[r & 1][0] += next_diff());
        int32_t h1 = (vpred[r & 1][1] += next_diff());
        uint32_t bad = uint32_t(h0) | uint32_t(h1);
        uint16_t *row = dst + size_t(r) * raw_w;
        row[0] = uint16_t(h0);
        row[1] = uint16_t(h1);
        for (int c = 2; c < raw_w; c += 2) {
            h0 += next_diff();
            h1 += next_diff();
            bad |= uint32_t(h0) | uint32_t(h1);
            row[c]     = uint16_t(h0);
            row[c + 1] = uint16_t(h1);
        }
        if (__builtin_expect(bad > max_val || bits_left < 0, 0)) return false;
    }
    return true;
}

inline bool try_fast_nikon_unpack(const NefRaw &raw, const std::string &path,
                                  std::vector<uint16_t> &out, int &pitch) {
    const auto &sz = raw.imgdata.sizes;
    const auto &nk = raw.imgdata.makernotes.nikon;
    const auto &ud = raw.unpacker();

    if (nk.NEFCompression != 3 || ud.tiff_compress != 34713 ||
        ud.zero_after_ff != 0 || ud.load_flags != 0 ||
        (ud.order != 0x4949 && ud.order != 0x4d4d) ||
        sz.raw_width < 2 || (sz.raw_width & 1) || sz.raw_height < 2 ||
        ud.meta_offset < 0 || ud.data_offset < 0 || ud.data_size < 16)
        return false;

    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return false;
    }
    const size_t file_size = size_t(st.st_size);
    if (size_t(ud.meta_offset) + 10 > file_size ||
        size_t(ud.data_offset) + size_t(ud.data_size) > file_size) {
        ::close(fd);
        return false;
    }

    void *map = ::mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED) return false;
    struct UnmapGuard {
        void *ptr;
        size_t len;
        ~UnmapGuard() { ::munmap(ptr, len); }
    } guard{map, file_size};

    ::madvise(map, file_size, MADV_SEQUENTIAL);
    const auto *base = static_cast<const uint8_t *>(map);
    const uint8_t *meta = base + ud.meta_offset;
    const uint8_t ver0 = meta[0], ver1 = meta[1];

    const NikonLosslessTables *tbl = nullptr;
    int bps = 0;
    if (ver0 == 0x46 && ver1 == 0x30 && ud.tiff_bps == 14) {
        tbl = &nikon_lossless_tables_14();
        bps = 14;
    } else if (ver0 == 0x44 && (ver1 == 0x20 || ver1 == 0x30) && ud.tiff_bps == 12) {
        tbl = &nikon_lossless_tables_12();
        bps = 12;
    } else {
        return false;
    }

    auto read_u16 = [&](const uint8_t *q) -> uint16_t {
        if (ud.order == 0x4949) return uint16_t(q[0] | (q[1] << 8));
        return uint16_t((q[0] << 8) | q[1]);
    };
    uint16_t vpred[2][2] = {
        {read_u16(meta + 2), read_u16(meta + 4)},
        {read_u16(meta + 6), read_u16(meta + 8)}
    };

    out.resize(size_t(sz.raw_width) * sz.raw_height);
    if (!decode_nikon_lossless_stream(*tbl, base + ud.data_offset, size_t(ud.data_size),
                                      vpred, sz.raw_width, sz.raw_height, bps, out.data()))
        return false;

    pitch = sz.raw_width;
    return true;
}
