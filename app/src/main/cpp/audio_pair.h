#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pscam {

struct StereoPair {
    std::vector<int16_t> main;
    std::vector<int16_t> sub;
};

bool buildStereoPairs(const uint8_t* audio, size_t rows, double inputSampleRate,
                      StereoPair* output);

}  // namespace pscam
