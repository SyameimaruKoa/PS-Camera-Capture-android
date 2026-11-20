#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <libusb.h>

namespace pscam {

constexpr const char* kFirmwareSha1 = "8b8a6621d358f6782c2e3b31aac2cdfb25102c00";
constexpr size_t kFirmwareSize = 68032;

bool readFirmware(const std::string& path, std::vector<uint8_t>* data, std::string* error);
bool verifyFirmware(const std::vector<uint8_t>& data, std::string* error);
bool uploadFirmware(libusb_device_handle* handle, const std::vector<uint8_t>& firmware,
                    std::string* error);

}  // namespace pscam
