#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Can be put aside between two blocks and taken up again after a restart, which mbedTLS's cannot.
class Sha256 {
public:
    static constexpr size_t BLOCK = 64;

    void add(const void* data, size_t size) {
        const auto* in = static_cast<const uint8_t*>(data);
        length += size;
        while (size > 0) {
            if (filled == 0 && size >= BLOCK) {
                mix(in);
                in += BLOCK;
                size -= BLOCK;
                continue;
            }
            const size_t part = size < BLOCK - filled ? size : BLOCK - filled;
            std::memcpy(block.data() + filled, in, part);
            in += part;
            size -= part;
            if ((filled += part) == BLOCK) {
                mix(block.data());
                filled = 0;
            }
        }
    }

    std::string finish() {
        const uint64_t bits = length * 8;
        const uint8_t end = 0x80, zero = 0;
        add(&end, 1);
        while (filled != BLOCK - 8) {
            add(&zero, 1);
        }
        uint8_t size[8];
        for (int i = 0; i < 8; i++) {
            size[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        }
        add(size, sizeof(size));
        return put_aside();
    }

    // After whole blocks only: what it takes to go on from here.
    std::string put_aside() const {
        std::string hex(64, '0');
        for (size_t i = 0; i < state.size(); i++) {
            char word[9];
            std::snprintf(word, sizeof(word), "%08lx", static_cast<unsigned long>(state[i]));
            std::memcpy(hex.data() + 8 * i, word, 8);
        }
        return hex;
    }
    // False if that is not what put_aside gave.
    bool take_up(const std::string& hex, uint64_t so_far) {
        if (hex.size() != 64 || hex.find_first_not_of("0123456789abcdef") != std::string::npos || so_far % BLOCK != 0) {
            return false;
        }
        for (size_t i = 0; i < state.size(); i++) {
            state[i] = static_cast<uint32_t>(std::stoul(hex.substr(8 * i, 8), nullptr, 16));
        }
        length = so_far;
        filled = 0;
        return true;
    }

private:
    void mix(const uint8_t* in) {
        static constexpr uint32_t K[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = uint32_t{in[4 * i]} << 24 | uint32_t{in[4 * i + 1]} << 16 | uint32_t{in[4 * i + 2]} << 8 |
                   in[4 * i + 3];
        }
        for (int i = 16; i < 64; i++) {
            const uint32_t a = w[i - 15], b = w[i - 2];
            w[i] = w[i - 16] + w[i - 7] + (std::rotr(a, 7) ^ std::rotr(a, 18) ^ a >> 3) +
                   (std::rotr(b, 17) ^ std::rotr(b, 19) ^ b >> 10);
        }
        auto [a, b, c, d, e, f, g, h] = state;
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 =
                h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            const uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        const uint32_t mixed[] = {a, b, c, d, e, f, g, h};
        for (size_t i = 0; i < state.size(); i++) {
            state[i] += mixed[i];
        }
    }

    std::array<uint32_t, 8> state{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<uint8_t, BLOCK> block{};
    size_t filled = 0;
    uint64_t length = 0;
};
