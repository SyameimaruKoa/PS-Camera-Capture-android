#include "ps4_camera.h"

#include "ps4_ak5703.h"
#include "ps4_constants.h"

#include <cstdio>
#include <cstring>
#include <vector>
#include <unistd.h>

#include <android/log.h>

namespace pscam {

namespace {

const IspGeometry kGeometries[] = {
    {1, 166666, 3448, 808, 1280, 800, 60},
    {2, 83333, 1748, 408, 640, 400, 120},
    {3, 41666, 898, 200, 320, 192, 240},
};

constexpr uint8_t kUvcSetCur = 0x01;
constexpr uint16_t kVsProbe = 0x0100;
constexpr uint16_t kVsCommit = 0x0200;
constexpr uint8_t kCtAeModeCs = 0x02;
constexpr uint8_t kAeModeManual = 0x01;
constexpr uint8_t kAeModeAuto = 0x02;

void put16(uint8_t* buffer, uint16_t value) {
    buffer[0] = static_cast<uint8_t>(value & 0xFFu);
    buffer[1] = static_cast<uint8_t>(value >> 8u);
}

void put32(uint8_t* buffer, uint32_t value) {
    buffer[0] = static_cast<uint8_t>(value & 0xFFu);
    buffer[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
    buffer[2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
    buffer[3] = static_cast<uint8_t>((value >> 24u) & 0xFFu);
}

std::vector<uint8_t> findCameraTerminals(libusb_device* device) {
    libusb_config_descriptor* config = nullptr;
    if (libusb_get_config_descriptor(device, 0, &config) != 0) {
        return {};
    }
    std::vector<uint8_t> entities;
    for (int interfaceIndex = 0; interfaceIndex < config->bNumInterfaces; ++interfaceIndex) {
        const libusb_interface& interface = config->interface[interfaceIndex];
        for (int altIndex = 0; altIndex < interface.num_altsetting; ++altIndex) {
            const libusb_interface_descriptor& descriptor = interface.altsetting[altIndex];
            if (descriptor.bInterfaceClass != 0x0E || descriptor.bInterfaceSubClass != 0x01) {
                continue;
            }
            const uint8_t* extra = descriptor.extra;
            int remaining = descriptor.extra_length;
            while (remaining >= 3) {
                const int length = extra[0];
                if (length < 3 || length > remaining) {
                    break;
                }
                if (length >= 6 && extra[1] == 0x24 && extra[2] == 0x02) {
                    const uint16_t terminalType = static_cast<uint16_t>(extra[4] | (extra[5] << 8));
                    if (terminalType == 0x0201) {
                        entities.push_back(extra[3]);
                    }
                }
                extra += length;
                remaining -= length;
            }
        }
    }
    libusb_free_config_descriptor(config);
    return entities;
}

}  // namespace

const IspGeometry& geometryForMode(int mode) {
    switch (mode) {
        case 1:
            return kGeometries[1];
        case 2:
            return kGeometries[2];
        case 0:
        default:
            return kGeometries[0];
    }
}

uint32_t frameBytes(const IspGeometry& geometry) {
    return geometry.rowPx * 2u * geometry.rows;
}

bool openRunningDevice(libusb_context* context, libusb_device_handle** handle, std::string* error) {
    libusb_device** list = nullptr;
    const ssize_t count = libusb_get_device_list(context, &list);
    if (count < 0) {
        if (error != nullptr) {
            *error = "libusb_get_device_list failed";
        }
        return false;
    }

    bool opened = false;
    for (ssize_t index = 0; index < count && !opened; ++index) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(list[index], &descriptor) != LIBUSB_SUCCESS) {
            continue;
        }
        if (descriptor.idVendor != kVendorOmniVision) {
            continue;
        }
        if (descriptor.idProduct != kPidPs4CameraFinal &&
            descriptor.idProduct != kPidPs4CameraLegacy) {
            continue;
        }
        const int result = libusb_open(list[index], handle);
        if (result == LIBUSB_SUCCESS) {
            opened = true;
        } else if (error != nullptr) {
            *error = std::string("libusb_open failed: ") + libusb_error_name(result);
        }
    }
    libusb_free_device_list(list, 1);
    return opened;
}

bool configureVideo(libusb_device_handle* handle, const IspGeometry& geometry, std::string* error) {
    int activeConfig = -1;
    libusb_get_configuration(handle, &activeConfig);
    std::printf("active configuration=%d speed=%d\n", activeConfig,
                libusb_get_device_speed(libusb_get_device(handle)));
    libusb_set_configuration(handle, 1);
    libusb_set_auto_detach_kernel_driver(handle, 1);
    int claimResults[2] = {0, 0};
    for (int interface = 0; interface < 2; ++interface) {
        const int active = libusb_kernel_driver_active(handle, interface);
        const int detach = active == 1 ? libusb_detach_kernel_driver(handle, interface) : 0;
        std::printf("iface %d: kernel_active=%d detach=%d\n", interface, active, detach);
        claimResults[interface] = libusb_claim_interface(handle, interface);
        if (claimResults[interface] != LIBUSB_SUCCESS && error != nullptr) {
            *error = std::string("claim interface ") + std::to_string(interface) +
                     " failed: " + libusb_error_name(claimResults[interface]);
            return false;
        }
    }

    libusb_device* device = libusb_get_device(handle);
    const std::vector<uint8_t> cameraTerminals = findCameraTerminals(device);
    std::printf("claim0=%d claim1=%d cameraTerminals=", claimResults[0], claimResults[1]);
    for (uint8_t terminal : cameraTerminals) {
        std::printf("%u,", terminal);
    }
    std::printf("\n");

    ak5703BringUp(handle);

    const int altOneResult = libusb_set_interface_alt_setting(handle, 1, 1);
    std::printf("SET_INTERFACE alt1(before commit)=%d\n", altOneResult);

    libusb_clear_halt(handle, 0x00);
    uint8_t pipeCheck[26] = {};
    const int pipeResult = libusb_control_transfer(handle, 0xA1, 0x81, kVsProbe, 1,
                                                   pipeCheck, sizeof(pipeCheck), 500);
    std::printf("UVC pipe recover probe: %d\n", pipeResult);

    uint8_t maxProbe[26] = {};
    const int maxResult = libusb_control_transfer(handle, 0xA1, 0x83, kVsProbe, 1,
                                                  maxProbe, sizeof(maxProbe), 1000);
    std::printf("VS_PROBE GET_MAX=%d payload=%u\n", maxResult,
                (maxResult >= 26)
                    ? static_cast<uint32_t>(maxProbe[22]) |
                      (static_cast<uint32_t>(maxProbe[23]) << 8u) |
                      (static_cast<uint32_t>(maxProbe[24]) << 16u) |
                      (static_cast<uint32_t>(maxProbe[25]) << 24u)
                    : 0u);

    uint8_t probe[26] = {};
    std::memcpy(probe, maxProbe, sizeof(probe));
    put16(probe + 0, 0x0001);
    probe[2] = 1;
    probe[3] = geometry.frameIndex;
    put32(probe + 4, geometry.interval);
    put32(probe + 18, frameBytes(geometry));
    const uint32_t maxPayload = (maxResult >= 26)
        ? (static_cast<uint32_t>(maxProbe[22]) |
           (static_cast<uint32_t>(maxProbe[23]) << 8u) |
           (static_cast<uint32_t>(maxProbe[24]) << 16u) |
           (static_cast<uint32_t>(maxProbe[25]) << 24u))
        : 49152u;
    put32(probe + 22, maxPayload);

    const int probeResult = libusb_control_transfer(handle, 0x21, kUvcSetCur, kVsProbe, 1,
                                                    probe, sizeof(probe), 1000);
    std::printf("UVC probe SET: %d\n", probeResult);
    if (probeResult < 0) {
        if (error != nullptr) {
            *error = std::string("UVC probe failed: ") + libusb_error_name(probeResult);
        }
        return false;
    }

    uint8_t got[26] = {};
    if (libusb_control_transfer(handle, 0xA1, 0x81, kVsProbe, 1, got, sizeof(got), 1000) < 0) {
        std::memcpy(got, probe, sizeof(got));
    }

    const int commitResult = libusb_control_transfer(handle, 0x21, kUvcSetCur, kVsCommit, 1,
                                                     got, sizeof(got), 1000);
    std::printf("UVC commit SET: %d\n", commitResult);
    if (commitResult < 0) {
        if (error != nullptr) {
            *error = std::string("UVC commit failed: ") + libusb_error_name(commitResult);
        }
        return false;
    }

    libusb_clear_halt(handle, 0x00);
    uint8_t recoverAgain[26] = {};
    libusb_control_transfer(handle, 0xA1, 0x81, kVsProbe, 1,
                            recoverAgain, sizeof(recoverAgain), 500);

    uint8_t committed[26] = {};
    if (libusb_control_transfer(handle, 0xA1, 0x81, kVsCommit, 1, committed,
                                sizeof(committed), 1000) >= 0) {
        const auto read32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) |
                   (static_cast<uint32_t>(p[3]) << 24u);
        };
        std::printf("commit: fmt=%u frame=%u interval=%u frameSize=%u payload=%u\n",
                    committed[2], committed[3], read32(committed + 4),
                    read32(committed + 18), read32(committed + 22));
    }

    for (uint8_t terminal : cameraTerminals) {
        const uint8_t mode = kAeModeManual;
        libusb_control_transfer(handle, 0x21, kUvcSetCur,
                                static_cast<uint16_t>(kCtAeModeCs) << 8,
                                static_cast<uint16_t>(terminal) << 8,
                                const_cast<uint8_t*>(&mode), 1, 1000);
    }
    return true;
}

bool setAutoExposureMode(libusb_device_handle* handle, uint8_t mode) {
    if (handle == nullptr) {
        return false;
    }
    const std::vector<uint8_t> terminals = findCameraTerminals(libusb_get_device(handle));
    if (terminals.empty()) {
        __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder",
                            "set AE mode XU: no camera terminals");
        return false;
    }
    bool allSucceeded = true;
    for (uint8_t terminal : terminals) {
        uint8_t value = mode;
        int result = LIBUSB_ERROR_IO;
        for (int attempt = 0; attempt < 4; ++attempt) {
            result = libusb_control_transfer(
                handle, 0x21, kUvcSetCur,
                static_cast<uint16_t>(kCtAeModeCs) << 8,
                static_cast<uint16_t>(terminal) << 8,
                &value, 1, 1000);
            if (result >= 0) {
                break;
            }
            usleep(2000);
        }
        if (result < 0) {
            __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder",
                                "set AE mode XU terminal=%u failed=%s",
                                terminal, libusb_error_name(result));
            allSucceeded = false;
        }
    }
    return allSucceeded;
}

bool syncAutoExposure(libusb_device_handle* handle, bool autoMode) {
    __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", "sync: AE mode=%d",
                        autoMode ? kAeModeAuto : kAeModeManual);
    const bool result = setAutoExposureMode(handle, autoMode ? kAeModeAuto : kAeModeManual);
    __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", "sync: result=%d", result ? 1 : 0);
    return result;
}

}  // namespace pscam
