#include "ps4_frame_parser.h"

#include <algorithm>
#include <cmath>

namespace pscam {

namespace {

constexpr size_t kRowHeader = 32;
constexpr size_t kRowAudio = 64;
constexpr int kMaxChromaShift = 16;

uint8_t clampByte(int value) {
    if (value < 0) return 0;
    if (value > 255) return 255;
    return static_cast<uint8_t>(value);
}

void accumulateChroma(const std::vector<uint8_t>& data, int64_t* sumU, int64_t* sumV,
                      int64_t* samples) {
    for (size_t index = 0; index + 3u < data.size(); index += 4u) {
        const int y0 = data[index];
        const int y1 = data[index + 2u];
        if (y0 < 24 || y1 < 24 || y0 > 235 || y1 > 235) {
            continue;
        }
        const int u = data[index + 1u];
        const int v = data[index + 3u];
        if (std::abs(u - 128) > 48 || std::abs(v - 128) > 48) {
            continue;
        }
        *sumU += u;
        *sumV += v;
        ++*samples;
    }
}

void applyChromaShift(uint8_t* data, size_t size, int du, int dv) {
    if (du == 0 && dv == 0) {
        return;
    }
    for (size_t index = 1u; index + 3u < size; index += 4u) {
        data[index] = clampByte(static_cast<int>(data[index]) + du);
        data[index + 3u] = clampByte(static_cast<int>(data[index + 3u]) + dv);
    }
}

void applyChromaShift(std::vector<uint8_t>& data, int du, int dv) {
    applyChromaShift(data.data(), data.size(), du, dv);
}

}  // namespace

bool parseFrame(const uint8_t* data, size_t size, const IspGeometry& geometry,
                bool swapEyes, ParsedFrame* output, bool correctChroma) {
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

    if (!correctChroma) {
        return true;
    }

    int64_t sumUL = 0;
    int64_t sumVL = 0;
    int64_t samplesL = 0;
    int64_t sumUR = 0;
    int64_t sumVR = 0;
    int64_t samplesR = 0;
    accumulateChroma(output->left, &sumUL, &sumVL, &samplesL);
    accumulateChroma(output->right, &sumUR, &sumVR, &samplesR);
    auto delta = [](int64_t sum, int64_t samples) {
        if (samples < 256) {
            return 0;
        }
        const int value = static_cast<int>(std::lround(
            128.0 - static_cast<double>(sum) / static_cast<double>(samples)));
        return std::clamp(value, -kMaxChromaShift, kMaxChromaShift);
    };
    const int duL = delta(sumUL, samplesL);
    const int dvL = delta(sumVL, samplesL);
    const int duR = delta(sumUR, samplesR);
    const int dvR = delta(sumVR, samplesR);

    applyChromaShift(output->left, duL, dvL);
    applyChromaShift(output->right, duR, dvR);
    const int firstDu = swapEyes ? duR : duL;
    const int firstDv = swapEyes ? dvR : dvL;
    const int secondDu = swapEyes ? duL : duR;
    const int secondDv = swapEyes ? dvL : dvR;
    for (uint32_t row = 0; row < geometry.eyeH; ++row) {
        uint8_t* target = output->sideBySide.data() + static_cast<size_t>(row) * eyeBytes * 2u;
        applyChromaShift(target, eyeBytes, firstDu, firstDv);
        applyChromaShift(target + eyeBytes, eyeBytes, secondDu, secondDv);
    }
    applyChromaShift(output->previewLeft, firstDu, firstDv);
    applyChromaShift(output->previewRight, secondDu, secondDv);
    const size_t previewChunks = output->preview.size() / previewHalfBytes;
    for (size_t index = 0; index < previewChunks; ++index) {
        uint8_t* chunk = output->preview.data() + index * previewHalfBytes;
        const bool firstEye = index % 2u == 0u;
        applyChromaShift(chunk, previewHalfBytes,
                         firstEye ? firstDu : secondDu,
                         firstEye ? firstDv : secondDv);
    }
    return true;
}

}  // namespace pscam
