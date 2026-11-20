#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pscam {

struct UsbDeviceInfo {
    std::string path;
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    uint16_t bus = 0;
    uint16_t address = 0;
    int speed = 0;
    std::string manufacturer;
    std::string product;
};

class UsbBackend {
public:
    virtual ~UsbBackend() = default;
    virtual bool initialize(std::string* error) = 0;
    virtual std::vector<UsbDeviceInfo> listDevices(std::string* error) = 0;
    virtual void shutdown() = 0;
};

const char* speedName(int speed);

}  // namespace pscam
