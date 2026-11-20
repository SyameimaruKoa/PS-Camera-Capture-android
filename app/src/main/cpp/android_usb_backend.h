#pragma once

#include <libusb.h>

#include "usb_backend.h"

namespace pscam {

class AndroidUsbBackend final : public UsbBackend {
public:
    ~AndroidUsbBackend() override;

    bool openFromFd(int fd, libusb_device_handle** handle, std::string* error);
    bool initialize(std::string* error) override;
    std::vector<UsbDeviceInfo> listDevices(std::string* error) override;
    void shutdown() override;

private:
    libusb_context* context_ = nullptr;
    libusb_device_handle* ownedHandle_ = nullptr;
};

}  // namespace pscam
