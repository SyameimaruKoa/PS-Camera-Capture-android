#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pscam {

std::string sha1Hex(const std::vector<uint8_t>& data);

}  // namespace pscam
