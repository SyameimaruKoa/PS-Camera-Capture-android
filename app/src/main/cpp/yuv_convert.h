#pragma once

#include <cstdint>

namespace pscam {

void yuyvToNv12(const uint8_t* source, int width, int height, uint8_t* destination);

void yuyvToRgbaScaled(const uint8_t* source, int sourceWidth, int sourceHeight,
                      uint8_t* destination, int destinationWidth, int destinationHeight,
                      int destinationStride);

}  // namespace pscam
