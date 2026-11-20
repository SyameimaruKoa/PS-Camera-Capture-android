#include "linux_usb_backend.h"

#include <libusb.h>

#include <cstdio>
#include <iomanip>
#include <sstream>

namespace pscam {

namespace {

std::string descriptorString(libusb_device_handle* handle, uint8_t index) {
    if (index == 0) {
        return {};
    }
    unsigned char buffer[256] = {};
    const int length = libusb_get_string_descriptor_ascii(handle, index, buffer, sizeof(buffer));
    if (length <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(buffer), static_cast<size_t>(length));
}

}  // namespace

bool LinuxUsbBackend::initialize(std::string* error) {
    const int result = libusb_init(nullptr);
    if (result != LIBUSB_SUCCESS) {
        if (error != nullptr) {
            *error = std::string("libusb_init failed: ") + libusb_error_name(result);
        }
        return false;
    }
    return true;
}

std::vector<UsbDeviceInfo> LinuxUsbBackend::listDevices(std::string* error) {
    std::vector<UsbDeviceInfo> devices;
    libusb_device** list = nullptr;
    const ssize_t count = libusb_get_device_list(nullptr, &list);
    if (count < 0) {
        if (error != nullptr) {
            *error = std::string("libusb_get_device_list failed: ") + libusb_error_name(static_cast<int>(count));
        }
        return devices;
    }

    for (ssize_t index = 0; index < count; ++index) {
        libusb_device* device = list[index];
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(device, &descriptor) != LIBUSB_SUCCESS) {
            continue;
        }

        UsbDeviceInfo info;
        info.vendorId = descriptor.idVendor;
        info.productId = descriptor.idProduct;
        info.bus = libusb_get_bus_number(device);
        info.address = libusb_get_device_address(device);
        info.speed = libusb_get_device_speed(device);

        std::ostringstream path;
        path << "/dev/bus/usb/" << std::setw(3) << std::setfill('0') << info.bus
             << "/" << std::setw(3) << std::setfill('0') << info.address;
        info.path = path.str();

        libusb_device_handle* handle = nullptr;
        if (libusb_open(device, &handle) == LIBUSB_SUCCESS) {
            info.manufacturer = descriptorString(handle, descriptor.iManufacturer);
            info.product = descriptorString(handle, descriptor.iProduct);
            libusb_close(handle);
        }
        devices.push_back(std::move(info));
    }

    libusb_free_device_list(list, 1);
    return devices;
}

void LinuxUsbBackend::shutdown() {
    libusb_exit(nullptr);
}

}  // namespace pscam
