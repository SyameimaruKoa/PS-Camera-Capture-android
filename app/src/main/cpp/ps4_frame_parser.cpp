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
    const size_t previewOffset = rightOffset + eyeBytes;
    const size_t previewHalfBytes = eyeBytes / 4u;
    const uint32_t previewRows = geometry.rows / 2u;

    output->left.resize(static_cast<size_t>(geometry.eyeW) * geometry.eyeH * 2u);
    output->right.resize(output->left.size());
    output->sideBySide.resize(output->left.size() * 2u);
    output->preview.resize(previewHalfBytes * 4u * previewRows);
    output->previewLeft.resize(previewHalfBytes * 2u * previewRows);
    output->previewRight.resize(previewHalfBytes * 2u * previewRows);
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

    const size_t sbsRowBytes = previewHalfBytes * 2u;
    for (uint32_t row = 0; row < previewRows; ++row) {
        const uint8_t* first = data + static_cast<size_t>(row * 2u) * rowBytes;
        const uint8_t* second = data + static_cast<size_t>(row * 2u + 1u) * rowBytes;
        uint8_t* sbsFirst =
            output->preview.data() + static_cast<size_t>(row * 2u) * sbsRowBytes;
        uint8_t* sbsSecond = sbsFirst + sbsRowBytes;
        uint8_t* leftFirst =
            output->previewLeft.data() + static_cast<size_t>(row * 2u) * previewHalfBytes;
        uint8_t* leftSecond = leftFirst + previewHalfBytes;
        uint8_t* rightFirst =
            output->previewRight.data() + static_cast<size_t>(row * 2u) * previewHalfBytes;
        uint8_t* rightSecond = rightFirst + previewHalfBytes;
        for (uint32_t eye = 0; eye < 2u; ++eye) {
            const uint32_t sourceEye = swapEyes ? 1u - eye : eye;
            const size_t eyeOffset = previewOffset + sourceEye * previewHalfBytes;
            std::copy_n(first + eyeOffset, previewHalfBytes, sbsFirst + eye * previewHalfBytes);
            std::copy_n(second + eyeOffset, previewHalfBytes, sbsSecond + eye * previewHalfBytes);
        }
        const size_t leftEyeOffset =
            previewOffset + (swapEyes ? previewHalfBytes : 0u);
        const size_t rightEyeOffset =
            previewOffset + (swapEyes ? 0u : previewHalfBytes);
        std::copy_n(first + leftEyeOffset, previewHalfBytes, leftFirst);
        std::copy_n(second + leftEyeOffset, previewHalfBytes, leftSecond);
        std::copy_n(first + rightEyeOffset, previewHalfBytes, rightFirst);
        std::copy_n(second + rightEyeOffset, previewHalfBytes, rightSecond);
    }
    return true;
}

}  // namespace pscam
