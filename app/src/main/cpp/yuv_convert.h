#pragma once

#include <cstdint>

namespace pscam {

void yuyvToNv12(const uint8_t* source, int width, int height, uint8_t* destination);

}  // namespace pscam
