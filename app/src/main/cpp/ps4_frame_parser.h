#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ps4_camera.h"

namespace pscam {

struct ParsedFrame {
    std::vector<uint8_t> left;
    std::vector<uint8_t> right;
    std::vector<uint8_t> sideBySide;
    std::vector<uint8_t> preview;
    std::vector<uint8_t> previewLeft;
    std::vector<uint8_t> previewRight;
    std::vector<uint8_t> audio;
};

bool parseFrame(const uint8_t* data, size_t size, const IspGeometry& geometry,
                bool swapEyes, ParsedFrame* output, bool correctChroma = true);

}  // namespace pscam
