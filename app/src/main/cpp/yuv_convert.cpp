#include "yuv_convert.h"

namespace pscam {

void yuyvToNv12(const uint8_t* source, int width, int height, uint8_t* destination) {
    if (source == nullptr || destination == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const int evenWidth = width & ~1;
    const int evenHeight = height & ~1;
    uint8_t* yPlane = destination;
    uint8_t* uvPlane = destination + static_cast<size_t>(width) * height;

    for (int row = 0; row < evenHeight; row += 2) {
        const uint8_t* sourceRow = source + static_cast<size_t>(row) * evenWidth * 2u;
        uint8_t* y0 = yPlane + static_cast<size_t>(row) * width;
        uint8_t* y1 = yPlane + static_cast<size_t>(row + 1) * width;
        uint8_t* uv = uvPlane + static_cast<size_t>(row / 2) * width;

        for (int column = 0; column < evenWidth; column += 2) {
            const size_t offset = static_cast<size_t>(column) * 4u;
            const uint8_t y00 = sourceRow[offset];
            const uint8_t u0 = sourceRow[offset + 1u];
            const uint8_t y01 = sourceRow[offset + 2u];
            const uint8_t v0 = sourceRow[offset + 3u];

            const uint8_t* nextRow = sourceRow + static_cast<size_t>(evenWidth) * 2u;
            const size_t nextOffset = offset;
            const uint8_t y10 = nextRow[nextOffset];
            const uint8_t u1 = nextRow[nextOffset + 1u];
            const uint8_t y11 = nextRow[nextOffset + 2u];
            const uint8_t v1 = nextRow[nextOffset + 3u];

            y0[column] = y00;
            y0[column + 1] = y01;
            y1[column] = y10;
            y1[column + 1] = y11;

            uv[column] = static_cast<uint8_t>((static_cast<uint16_t>(u0) + u1) / 2u);
            uv[column + 1] = static_cast<uint8_t>((static_cast<uint16_t>(v0) + v1) / 2u);
        }
    }
}

}  // namespace pscam
