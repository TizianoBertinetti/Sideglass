// Generador mínimo de códigos QR para el emparejamiento: modo byte, corrección M, versiones 1 a 10
// (hasta 213 bytes). La salida se verifica decodificándola con ZXing en los tests de Android.
// Sigue la forma del generador de Project Nayuki (MIT): su aviso está en THIRD_PARTY_NOTICES.md.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace twinscreen::qr {

struct Code {
    int size = 0;
    std::vector<uint8_t> modules; // size*size, 1 = oscuro
    [[nodiscard]] bool dark(int x, int y) const { return modules[static_cast<size_t>(y) * size + x] != 0; }
};

namespace detail {

inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    int r = 0;
    for (int i = 7; i >= 0; --i) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        r ^= ((b >> i) & 1) * a;
    }
    return static_cast<uint8_t>(r);
}

inline std::vector<uint8_t> reed_solomon(const std::vector<uint8_t>& data, int degree) {
    std::vector<uint8_t> divisor(static_cast<size_t>(degree), 0);
    divisor.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            divisor[j] = gf_mul(divisor[j], root);
            if (j + 1 < degree) divisor[j] ^= divisor[j + 1];
        }
        root = gf_mul(root, 2);
    }
    std::vector<uint8_t> rem(static_cast<size_t>(degree), 0);
    for (uint8_t b : data) {
        const uint8_t factor = b ^ rem.front();
        rem.erase(rem.begin());
        rem.push_back(0);
        for (int i = 0; i < degree; ++i) rem[i] ^= gf_mul(divisor[i], factor);
    }
    return rem;
}

struct Version {
    int ecc_per_block;
    int blocks;
    int total_codewords;
};
inline constexpr std::array<Version, 10> kVersions = {{{10, 1, 26}, {16, 1, 44}, {26, 1, 70}, {18, 2, 100},
                                                       {24, 2, 134}, {16, 4, 172}, {18, 4, 196}, {22, 4, 242},
                                                       {22, 5, 292}, {26, 5, 346}}};

struct Grid {
    int size;
    std::vector<uint8_t> dark;
    std::vector<uint8_t> fixed; // patrones de función: no llevan datos ni máscara
    explicit Grid(int s) : size(s), dark(static_cast<size_t>(s) * s), fixed(static_cast<size_t>(s) * s) {}
    void set(int x, int y, bool v) {
        dark[static_cast<size_t>(y) * size + x] = v;
        fixed[static_cast<size_t>(y) * size + x] = 1;
    }
};

inline void draw_format(Grid& g, int mask) {
    const int data = mask; // bits de corrección M = 00
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    const int bits = ((data << 10) | rem) ^ 0x5412;
    auto bit = [bits](int i) { return ((bits >> i) & 1) != 0; };
    const int s = g.size;
    for (int i = 0; i <= 5; ++i) g.set(8, i, bit(i));
    g.set(8, 7, bit(6));
    g.set(8, 8, bit(7));
    g.set(7, 8, bit(8));
    for (int i = 9; i < 15; ++i) g.set(14 - i, 8, bit(i));
    for (int i = 0; i < 8; ++i) g.set(s - 1 - i, 8, bit(i));
    for (int i = 8; i < 15; ++i) g.set(8, s - 15 + i, bit(i));
    g.set(8, s - 8, true);
}

inline void draw_function_patterns(Grid& g, int version) {
    const int s = g.size;
    for (int i = 0; i < s; ++i) {
        g.set(6, i, i % 2 == 0);
        g.set(i, 6, i % 2 == 0);
    }
    auto finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                const int x = cx + dx, y = cy + dy;
                if (x < 0 || y < 0 || x >= s || y >= s) continue;
                const int d = std::max(dx < 0 ? -dx : dx, dy < 0 ? -dy : dy);
                g.set(x, y, d != 2 && d != 4);
            }
        }
    };
    finder(3, 3);
    finder(s - 4, 3);
    finder(3, s - 4);

    std::vector<int> pos;
    if (version >= 2) {
        const int count = version / 7 + 2;
        const int step = (version * 4 + count * 2 + 1) / (count * 2 - 2) * 2;
        pos.assign(static_cast<size_t>(count), 6);
        for (int i = count - 1, p = s - 7; i > 0; --i, p -= step) pos[i] = p;
    }
    const int n = static_cast<int>(pos.size());
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) {
            if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0)) continue;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    g.set(pos[i] + dx, pos[j] + dy, std::max(dx < 0 ? -dx : dx, dy < 0 ? -dy : dy) != 1);
                }
            }
        }
    }
    draw_format(g, 0); // reserva el lugar; se redibuja al elegir la máscara
    if (version >= 7) {
        int rem = version;
        for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
        const long bits = (static_cast<long>(version) << 12) | rem;
        for (int i = 0; i < 18; ++i) {
            const bool v = ((bits >> i) & 1) != 0;
            const int a = s - 11 + i % 3, b = i / 3;
            g.set(a, b, v);
            g.set(b, a, v);
        }
    }
}

inline bool mask_bit(int mask, int x, int y) {
    switch (mask) {
        case 0: return (x + y) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (x + y) % 3 == 0;
        case 4: return (x / 3 + y / 2) % 2 == 0;
        case 5: return x * y % 2 + x * y % 3 == 0;
        case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
        default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

// Penalidad simplificada (rachas, bloques 2x2 y balance): alcanza para elegir una máscara legible.
inline int penalty(const Grid& g) {
    const int s = g.size;
    auto at = [&](int x, int y) { return g.dark[static_cast<size_t>(y) * s + x]; };
    int score = 0, dark = 0;
    for (int axis = 0; axis < 2; ++axis) {
        for (int a = 0; a < s; ++a) {
            int run = 0, last = -1;
            for (int b = 0; b < s; ++b) {
                const int v = axis ? at(a, b) : at(b, a);
                if (v == last) {
                    ++run;
                    if (run == 5) score += 3;
                    else if (run > 5) ++score;
                } else {
                    last = v;
                    run = 1;
                }
            }
        }
    }
    for (int y = 0; y < s; ++y) {
        for (int x = 0; x < s; ++x) {
            dark += at(x, y);
            if (x + 1 < s && y + 1 < s && at(x, y) == at(x + 1, y) && at(x, y) == at(x, y + 1) &&
                at(x, y) == at(x + 1, y + 1)) {
                score += 3;
            }
        }
    }
    const int percent = dark * 100 / (s * s);
    score += (percent > 50 ? percent - 50 : 50 - percent) / 5 * 10;
    return score;
}

} // namespace detail

inline std::optional<Code> encode(std::string_view text) {
    using namespace detail;
    int version = 0;
    int data_len = 0;
    for (int v = 1; v <= 10; ++v) {
        const auto& info = kVersions[v - 1];
        const int capacity = info.total_codewords - info.ecc_per_block * info.blocks;
        const int count_bits = v < 10 ? 8 : 16;
        if (4 + count_bits + static_cast<int>(text.size()) * 8 <= capacity * 8) {
            version = v;
            data_len = capacity;
            break;
        }
    }
    if (!version) return std::nullopt;
    const auto& info = kVersions[version - 1];

    std::vector<uint8_t> data;
    uint32_t acc = 0;
    int bits = 0;
    auto put = [&](uint32_t value, int n) {
        for (int i = n - 1; i >= 0; --i) {
            acc = (acc << 1) | ((value >> i) & 1);
            if (++bits == 8) {
                data.push_back(static_cast<uint8_t>(acc));
                acc = 0;
                bits = 0;
            }
        }
    };
    put(4, 4); // modo byte
    put(static_cast<uint32_t>(text.size()), version < 10 ? 8 : 16);
    for (char c : text) put(static_cast<uint8_t>(c), 8);
    put(0, std::min(4, data_len * 8 - static_cast<int>(data.size()) * 8 - bits));
    if (bits) put(0, 8 - bits);
    for (uint8_t pad = 0xEC; static_cast<int>(data.size()) < data_len; pad ^= 0xEC ^ 0x11) data.push_back(pad);

    // Bloques: los últimos llevan un byte de datos más; se intercalan por columnas.
    const int short_len = data_len / info.blocks;
    const int long_blocks = data_len % info.blocks;
    std::vector<std::vector<uint8_t>> blocks, eccs;
    size_t off = 0;
    for (int i = 0; i < info.blocks; ++i) {
        const int len = short_len + (i >= info.blocks - long_blocks ? 1 : 0);
        blocks.emplace_back(data.begin() + off, data.begin() + off + len);
        eccs.push_back(reed_solomon(blocks.back(), info.ecc_per_block));
        off += len;
    }
    std::vector<uint8_t> all;
    for (int i = 0; i <= short_len; ++i) {
        for (const auto& b : blocks) {
            if (i < static_cast<int>(b.size())) all.push_back(b[i]);
        }
    }
    for (int i = 0; i < info.ecc_per_block; ++i) {
        for (const auto& e : eccs) all.push_back(e[i]);
    }

    Grid g(version * 4 + 17);
    draw_function_patterns(g, version);
    const int s = g.size;
    size_t bit_index = 0;
    for (int right = s - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < s; ++vert) {
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const bool upward = ((right + 1) & 2) == 0;
                const int y = upward ? s - 1 - vert : vert;
                const size_t i = static_cast<size_t>(y) * s + x;
                if (!g.fixed[i] && bit_index < all.size() * 8) {
                    g.dark[i] = (all[bit_index >> 3] >> (7 - (bit_index & 7))) & 1;
                    ++bit_index;
                }
            }
        }
    }

    Grid best(s);
    int best_score = -1;
    for (int mask = 0; mask < 8; ++mask) {
        Grid m = g;
        for (int y = 0; y < s; ++y) {
            for (int x = 0; x < s; ++x) {
                const size_t i = static_cast<size_t>(y) * s + x;
                if (!m.fixed[i] && mask_bit(mask, x, y)) m.dark[i] ^= 1;
            }
        }
        draw_format(m, mask);
        const int score = penalty(m);
        if (best_score < 0 || score < best_score) {
            best_score = score;
            best = std::move(m);
        }
    }
    return Code{s, std::move(best.dark)};
}

} // namespace twinscreen::qr
