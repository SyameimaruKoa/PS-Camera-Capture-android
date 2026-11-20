#include "linux_usb_backend.h"
#include "ps4_constants.h"
#include "usb_backend.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

void printHelp() {
    std::printf(
        "poc_usb - enumerate USB devices on the host\n"
        "\n"
        "Usage:\n"
        "  poc_usb [options]\n"
        "\n"
        "Options:\n"
        "  --all       List every USB device (default: PS Camera candidates only)\n"
        "  --help      Show this help and exit\n"
        "\n"
        "PS Camera candidates are VID 05A9 with PID 0580, 058A or 058B.\n"
        "On Android this binary must run with root so libusb can open /dev/bus/usb.\n"
    );
}

bool isPsCamera(const pscam::UsbDeviceInfo& info) {
    if (info.vendorId != pscam::kVendorOmniVision) {
        return false;
    }
    return info.productId == pscam::kPidUsbBoot ||
           info.productId == pscam::kPidPs4CameraLegacy ||
           info.productId == pscam::kPidPs4CameraFinal;
}

void printDevice(const pscam::UsbDeviceInfo& info) {
    std::printf(
        "%s\n"
        "  VID/PID   : %04X:%04X\n"
        "  bus/addr  : %u/%u\n"
        "  speed     : %s\n"
        "  device    : %s %s\n"
        "  node      : %s\n",
        info.path.c_str(),
        info.vendorId, info.productId,
        info.bus, info.address,
        pscam::speedName(info.speed),
        info.manufacturer.c_str(), info.product.c_str(),
        info.path.c_str()
    );
}

}  // namespace

int main(int argc, char** argv) {
    bool listAll = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help" || argument == "-h") {
            printHelp();
            return 0;
        }
        if (argument == "--all") {
            listAll = true;
            continue;
        }
        std::fprintf(stderr, "Unknown option: %s\n\n", argument.c_str());
        printHelp();
        return 2;
    }

    pscam::LinuxUsbBackend backend;
    std::string error;
    if (!backend.initialize(&error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    const std::vector<pscam::UsbDeviceInfo> devices = backend.listDevices(&error);
    if (!error.empty()) {
        std::fprintf(stderr, "%s\n", error.c_str());
        backend.shutdown();
        return 1;
    }

    int matched = 0;
    for (const auto& info : devices) {
        if (listAll || isPsCamera(info)) {
            printDevice(info);
            ++matched;
        }
    }
    std::printf("\n%d device(s) shown, %zu total.\n", matched, devices.size());

    backend.shutdown();
    return 0;
}
