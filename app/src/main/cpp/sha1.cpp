#include "sha1.h"

#include <array>

namespace pscam {

namespace {

uint32_t rotateLeft(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

}  // namespace

std::string sha1Hex(const std::vector<uint8_t>& data) {
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    std::vector<uint8_t> message = data;
    const uint64_t bitLength = static_cast<uint64_t>(data.size()) * 8u;
    message.push_back(0x80u);
    while (message.size() % 64u != 56u) {
        message.push_back(0u);
    }
    for (int index = 7; index >= 0; --index) {
        message.push_back(static_cast<uint8_t>(bitLength >> (index * 8)));
    }

    for (size_t offset = 0; offset < message.size(); offset += 64u) {
        std::array<uint32_t, 80> words{};
        for (int index = 0; index < 16; ++index) {
            const size_t base = offset + static_cast<size_t>(index) * 4u;
            words[static_cast<size_t>(index)] =
                (static_cast<uint32_t>(message[base]) << 24u) |
                (static_cast<uint32_t>(message[base + 1u]) << 16u) |
                (static_cast<uint32_t>(message[base + 2u]) << 8u) |
                static_cast<uint32_t>(message[base + 3u]);
        }
        for (int index = 16; index < 80; ++index) {
            words[static_cast<size_t>(index)] = rotateLeft(
                words[static_cast<size_t>(index - 3)] ^
                words[static_cast<size_t>(index - 8)] ^
                words[static_cast<size_t>(index - 14)] ^
                words[static_cast<size_t>(index - 16)],
                1
            );
        }

        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;

        for (int index = 0; index < 80; ++index) {
            uint32_t function = 0;
            uint32_t constant = 0;
            if (index < 20) {
                function = (b & c) | ((~b) & d);
                constant = 0x5A827999u;
            } else if (index < 40) {
                function = b ^ c ^ d;
                constant = 0x6ED9EBA1u;
            } else if (index < 60) {
                function = (b & c) | (b & d) | (c & d);
                constant = 0x8F1BBCDCu;
            } else {
                function = b ^ c ^ d;
                constant = 0xCA62C1D6u;
            }

            const uint32_t temporary = rotateLeft(a, 5) + function + e + constant +
                                       words[static_cast<size_t>(index)];
            e = d;
            d = c;
            c = rotateLeft(b, 30);
            b = a;
            a = temporary;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    const std::array<uint32_t, 5> digest = {h0, h1, h2, h3, h4};
    static const char* hex = "0123456789abcdef";
    std::string result;
    result.reserve(40);
    for (uint32_t word : digest) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            const uint8_t byte = static_cast<uint8_t>(word >> shift);
            result.push_back(hex[byte >> 4]);
            result.push_back(hex[byte & 0x0Fu]);
        }
    }
    return result;
}

}  // namespace pscam
