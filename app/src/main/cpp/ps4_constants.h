#pragma once

#include <cstdint>

namespace pscam {

constexpr uint16_t kVendorOmniVision = 0x05A9;
constexpr uint16_t kPidUsbBoot = 0x0580;
constexpr uint16_t kPidPs4CameraLegacy = 0x058A;
constexpr uint16_t kPidPs4CameraFinal = 0x058B;
constexpr uint8_t kStreamEndpoint = 0x81;

}  // namespace pscam
