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

namespace {

uint8_t clampByte(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return static_cast<uint8_t>(value);
}

}  // namespace

void yuyvToRgbaScaled(const uint8_t* source, int sourceWidth, int sourceHeight,
                      uint8_t* destination, int destinationWidth, int destinationHeight,
                      int destinationStride) {
    if (source == nullptr || destination == nullptr || sourceWidth <= 0 ||
        sourceHeight <= 0 || destinationWidth <= 0 || destinationHeight <= 0) {
        return;
    }
    for (int row = 0; row < destinationHeight; ++row) {
        const int sourceRow = row * sourceHeight / destinationHeight;
        uint8_t* target = destination + static_cast<size_t>(row) * destinationStride;
        for (int column = 0; column < destinationWidth; ++column) {
            int sourceColumn = column * sourceWidth / destinationWidth;
            sourceColumn &= ~1;
            const size_t offset = static_cast<size_t>(sourceRow) * sourceWidth * 2u +
                                  static_cast<size_t>(sourceColumn) * 2u;
            const int y = (sourceColumn == column * sourceWidth / destinationWidth)
                              ? source[offset]
                              : source[offset + 2u];
            const int u = source[offset + 1u];
            const int v = source[offset + 3u];

            const int c = y - 16;
            const int d = u - 128;
            const int e = v - 128;
            target[column * 4u] = clampByte((298 * c + 409 * e + 128) >> 8);
            target[column * 4u + 1u] = clampByte((298 * c - 100 * d - 208 * e + 128) >> 8);
            target[column * 4u + 2u] = clampByte((298 * c + 516 * d + 128) >> 8);
            target[column * 4u + 3u] = 255u;
        }
    }
}

}  // namespace pscam
