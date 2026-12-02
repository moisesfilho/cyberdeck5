#pragma once

/* Host-only SHA-256 test primitive.
 *
 * Production never uses this file: the portal upload module receives an
 * injected digest seam and the ESP adapter supplies the project's mbedtls
 * implementation. This header exists so host tests can verify real SHA-256
 * vectors with fixed memory (the control-upload host test carries an identical
 * copy; no production crypto is implemented here). */
#include <cstddef>
#include <cstdint>

namespace cyberdeck_host {

/* rotate_right is defined below, before sha256_compress. */
struct sha256 {
    std::uint32_t state[8];
    std::uint64_t bits;
    std::uint8_t block[64];
    std::size_t used;
};

constexpr std::uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

std::uint32_t rotate_right(std::uint32_t value, unsigned bits) {
    return (value >> bits) | (value << (32 - bits));
}

void sha256_compress(sha256 &context, const std::uint8_t *block) {
    std::uint32_t words[64];
    for (int i = 0; i < 16; ++i) {
        words[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) | static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 =
            rotate_right(words[i - 15], 7) ^ rotate_right(words[i - 15], 18) ^ (words[i - 15] >> 3);
        const std::uint32_t s1 = rotate_right(words[i - 2], 17) ^ rotate_right(words[i - 2], 19) ^ (words[i - 2] >> 10);
        words[i] = words[i - 16] + s0 + words[i - 7] + s1;
    }
    std::uint32_t a = context.state[0];
    std::uint32_t b = context.state[1];
    std::uint32_t c = context.state[2];
    std::uint32_t d = context.state[3];
    std::uint32_t e = context.state[4];
    std::uint32_t f = context.state[5];
    std::uint32_t g = context.state[6];
    std::uint32_t h = context.state[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
        const std::uint32_t choice = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + choice + kRound[i] + words[i];
        const std::uint32_t s0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
        const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    context.state[0] += a;
    context.state[1] += b;
    context.state[2] += c;
    context.state[3] += d;
    context.state[4] += e;
    context.state[5] += f;
    context.state[6] += g;
    context.state[7] += h;
}

void sha256_init(sha256 &context) {
    context.state[0] = 0x6a09e667;
    context.state[1] = 0xbb67ae85;
    context.state[2] = 0x3c6ef372;
    context.state[3] = 0xa54ff53a;
    context.state[4] = 0x510e527f;
    context.state[5] = 0x9b05688c;
    context.state[6] = 0x1f83d9ab;
    context.state[7] = 0x5be0cd19;
    context.bits = 0;
    context.used = 0;
}

void sha256_update(sha256 &context, const std::uint8_t *data, std::size_t length) {
    static const std::uint8_t kEmpty = 0;
    if (data == nullptr)
        data = &kEmpty;
    for (std::size_t i = 0; i < length; ++i) {
        context.block[context.used++] = data[i];
        if (context.used == sizeof(context.block)) {
            sha256_compress(context, context.block);
            context.bits += 512;
            context.used = 0;
        }
    }
}

void sha256_final(sha256 &context, std::uint8_t *out) {
    const std::uint64_t bits = context.bits + context.used * 8;
    std::uint8_t padding = 0x80;
    sha256_update(context, &padding, 1);
    std::uint8_t zero = 0;
    while (context.used != 56)
        sha256_update(context, &zero, 1);
    std::uint8_t size[8];
    for (int i = 0; i < 8; ++i)
        size[i] = static_cast<std::uint8_t>(bits >> (56 - i * 8));
    for (std::uint8_t byte : size) {
        context.block[context.used++] = byte;
        if (context.used == 64) {
            sha256_compress(context, context.block);
            context.used = 0;
        }
    }
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = static_cast<std::uint8_t>(context.state[i] >> 24);
        out[i * 4 + 1] = static_cast<std::uint8_t>(context.state[i] >> 16);
        out[i * 4 + 2] = static_cast<std::uint8_t>(context.state[i] >> 8);
        out[i * 4 + 3] = static_cast<std::uint8_t>(context.state[i]);
    }
}

} // namespace cyberdeck_host
