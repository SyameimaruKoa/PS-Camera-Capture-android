#include "ps4_frame_parser.h"

#include <algorithm>

namespace pscam {

namespace {

constexpr size_t kRowHeader = 32;
constexpr size_t kRowAudio = 64;

}  // namespace

bool parseFrame(const uint8_t* data, size_t size, const IspGeometry& geometry,
                bool swapEyes, ParsedFrame* output) {
    if (data == nullptr || output == nullptr) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(geometry.rowPx) * 2u;
    const size_t expected = rowBytes * geometry.rows;
    if (size < expected) {
        return false;
    }

    const size_t eyeBytes = static_cast<size_t>(geometry.eyeW) * 2u;
    const size_t leftOffset = kRowHeader + kRowAudio;
    const size_t rightOffset = leftOffset + eyeBytes;

    output->left.resize(static_cast<size_t>(geometry.eyeW) * geometry.eyeH * 2u);
    output->right.resize(output->left.size());
    output->sideBySide.resize(output->left.size() * 2u);
    output->audio.resize(static_cast<size_t>(geometry.eyeH) * kRowAudio);

    for (uint32_t row = 0; row < geometry.eyeH; ++row) {
        const uint8_t* source = data + static_cast<size_t>(row) * rowBytes;
        uint8_t* left = output->left.data() + static_cast<size_t>(row) * eyeBytes;
        uint8_t* right = output->right.data() + static_cast<size_t>(row) * eyeBytes;
        uint8_t* both = output->sideBySide.data() + static_cast<size_t>(row) * eyeBytes * 2u;

        std::copy_n(source + leftOffset, eyeBytes, left);
        std::copy_n(source + rightOffset, eyeBytes, right);
        if (swapEyes) {
            std::copy_n(right, eyeBytes, both);
            std::copy_n(left, eyeBytes, both + eyeBytes);
        } else {
            std::copy_n(left, eyeBytes, both);
            std::copy_n(right, eyeBytes, both + eyeBytes);
        }

        std::copy_n(source + kRowHeader, kRowAudio,
                    output->audio.data() + static_cast<size_t>(row) * kRowAudio);
    }
    return true;
}

}  // namespace pscam
