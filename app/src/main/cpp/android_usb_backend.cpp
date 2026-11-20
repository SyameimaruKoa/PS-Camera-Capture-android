#include "android_usb_backend.h"

namespace pscam {

AndroidUsbBackend::~AndroidUsbBackend() {
    shutdown();
}

bool AndroidUsbBackend::openFromFd(int fd, libusb_device_handle** handle, std::string* error) {
    if (handle == nullptr) {
        if (error != nullptr) {
            *error = "null handle output";
        }
        return false;
    }
    if (!initialize(error)) {
        return false;
    }
    const int result = libusb_wrap_sys_device(context_, static_cast<intptr_t>(fd), handle);
    if (result != LIBUSB_SUCCESS) {
        if (error != nullptr) {
            *error = std::string("libusb_wrap_sys_device failed: ") + libusb_error_name(result);
        }
        return false;
    }
    ownedHandle_ = *handle;
    return true;
}

bool AndroidUsbBackend::initialize(std::string* error) {
    if (context_ != nullptr) {
        return true;
    }
    const int result = libusb_init(&context_);
    if (result != LIBUSB_SUCCESS) {
        if (error != nullptr) {
            *error = std::string("libusb_init failed: ") + libusb_error_name(result);
        }
        return false;
    }
    return true;
}

std::vector<UsbDeviceInfo> AndroidUsbBackend::listDevices(std::string* error) {
    std::vector<UsbDeviceInfo> devices;
    if (error != nullptr) {
        *error = "USB enumeration is performed by UsbManager on Android";
    }
    return devices;
}

void AndroidUsbBackend::shutdown() {
    if (ownedHandle_ != nullptr) {
        libusb_close(ownedHandle_);
        ownedHandle_ = nullptr;
    }
    if (context_ != nullptr) {
        libusb_exit(context_);
        context_ = nullptr;
    }
}

}  // namespace pscam
