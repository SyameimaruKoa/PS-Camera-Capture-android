#include "linux_usb_backend.h"
#include "ps4_constants.h"
#include "ps4_firmware.h"
#include "usb_backend.h"

#include <libusb.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/time.h>
#include <thread>
#include <vector>

namespace {

struct DeviceMatch {
    bool found = false;
    uint16_t bus = 0;
    uint16_t address = 0;
};

void printHelp() {
    std::printf(
        "poc_capture - upload firmware and wait for PS Camera re-enumeration\n"
        "\n"
        "Usage:\n"
        "  poc_capture --firmware <path> [options]\n"
        "\n"
        "Options:\n"
        "  --firmware <path>  Path to firmware.bin (SHA-1 pinned)\n"
        "  --timeout <ms>     Re-enumeration timeout in milliseconds (default: 10000)\n"
        "  --wait-only        Skip upload and only wait for the final device\n"
        "  --help             Show this help and exit\n"
        "\n"
        "On Android this binary must run with root so libusb can open /dev/bus/usb.\n"
    );
}

DeviceMatch findDevice(uint16_t vendorId, uint16_t productId) {
    DeviceMatch match;
    libusb_device** list = nullptr;
    const ssize_t count = libusb_get_device_list(nullptr, &list);
    if (count < 0) {
        return match;
    }
    for (ssize_t index = 0; index < count; ++index) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(list[index], &descriptor) != LIBUSB_SUCCESS) {
            continue;
        }
        if (descriptor.idVendor == vendorId && descriptor.idProduct == productId) {
            match.found = true;
            match.bus = libusb_get_bus_number(list[index]);
            match.address = libusb_get_device_address(list[index]);
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return match;
}

libusb_device_handle* openDevice(uint16_t vendorId, uint16_t productId, std::string* error) {
    libusb_device** list = nullptr;
    libusb_device_handle* handle = nullptr;
    const ssize_t count = libusb_get_device_list(nullptr, &list);
    if (count < 0) {
        if (error != nullptr) {
            *error = "libusb_get_device_list failed";
        }
        return nullptr;
    }
    for (ssize_t index = 0; index < count; ++index) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(list[index], &descriptor) != LIBUSB_SUCCESS) {
            continue;
        }
        if (descriptor.idVendor == vendorId && descriptor.idProduct == productId) {
            const int result = libusb_open(list[index], &handle);
            if (result != LIBUSB_SUCCESS && error != nullptr) {
                *error = std::string("libusb_open failed: ") + libusb_error_name(result);
            }
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return handle;
}

bool detachKernelDriverIfNeeded(libusb_device_handle* handle) {
    if (handle == nullptr) {
        return true;
    }
    if (libusb_kernel_driver_active(handle, 0) == 1) {
        return libusb_detach_kernel_driver(handle, 0) == LIBUSB_SUCCESS;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::string firmwarePath;
    int timeoutMs = 10000;
    bool waitOnly = false;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help" || argument == "-h") {
            printHelp();
            return 0;
        }
        if (argument == "--firmware") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "--firmware needs a path\n");
                return 2;
            }
            firmwarePath = argv[++index];
            continue;
        }
        if (argument == "--timeout") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "--timeout needs a value\n");
                return 2;
            }
            timeoutMs = std::atoi(argv[++index]);
            continue;
        }
        if (argument == "--wait-only") {
            waitOnly = true;
            continue;
        }
        std::fprintf(stderr, "Unknown option: %s\n\n", argument.c_str());
        printHelp();
        return 2;
    }

    if (!waitOnly && firmwarePath.empty()) {
        std::fprintf(stderr, "--firmware is required unless --wait-only is used\n\n");
        printHelp();
        return 2;
    }

    std::string error;
    std::vector<uint8_t> firmware;
    if (!waitOnly) {
        if (!pscam::readFirmware(firmwarePath, &firmware, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        if (!pscam::verifyFirmware(firmware, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("firmware verified: %zu bytes, SHA-1 %s\n", firmware.size(), pscam::kFirmwareSha1);
    }

    if (libusb_init(nullptr) != LIBUSB_SUCCESS) {
        std::fprintf(stderr, "libusb_init failed\n");
        return 1;
    }

    if (!waitOnly) {
        DeviceMatch boot = findDevice(pscam::kVendorOmniVision, pscam::kPidUsbBoot);
        if (!boot.found) {
            std::fprintf(stderr, "boot device 05A9:0580 not found\n");
            libusb_exit(nullptr);
            return 1;
        }
        std::printf("boot device found at bus %u addr %u\n", boot.bus, boot.address);

        libusb_device_handle* handle = openDevice(pscam::kVendorOmniVision, pscam::kPidUsbBoot, &error);
        if (handle == nullptr) {
            std::fprintf(stderr, "%s\n", error.c_str());
            libusb_exit(nullptr);
            return 1;
        }
        if (!detachKernelDriverIfNeeded(handle)) {
            std::fprintf(stderr, "warning: could not detach kernel driver\n");
        }

        std::printf("uploading firmware...\n");
        if (!pscam::uploadFirmware(handle, firmware, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            libusb_close(handle);
            libusb_exit(nullptr);
            return 1;
        }
        std::printf("firmware upload submitted; waiting for re-enumeration\n");
        libusb_close(handle);
    }

    bool reenumerated = false;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        timeval timeout{};
        timeout.tv_usec = 200000;
        libusb_handle_events_timeout_completed(nullptr, &timeout, nullptr);

        const DeviceMatch final = findDevice(pscam::kVendorOmniVision, pscam::kPidPs4CameraFinal);
        const DeviceMatch legacy = findDevice(pscam::kVendorOmniVision, pscam::kPidPs4CameraLegacy);
        if (final.found || legacy.found) {
            const DeviceMatch& match = final.found ? final : legacy;
            std::printf("re-enumerated: 05A9:%04X at bus %u addr %u\n",
                        final.found ? pscam::kPidPs4CameraFinal : pscam::kPidPs4CameraLegacy,
                        match.bus, match.address);
            reenumerated = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    libusb_exit(nullptr);
    if (!reenumerated) {
        std::fprintf(stderr, "re-enumeration timed out after %d ms\n", timeoutMs);
        return 1;
    }
    return 0;
}
