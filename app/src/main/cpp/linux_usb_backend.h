#pragma once

#include "usb_backend.h"

namespace pscam {

class LinuxUsbBackend final : public UsbBackend {
public:
    bool initialize(std::string* error) override;
    std::vector<UsbDeviceInfo> listDevices(std::string* error) override;
    void shutdown() override;
};

}  // namespace pscam
