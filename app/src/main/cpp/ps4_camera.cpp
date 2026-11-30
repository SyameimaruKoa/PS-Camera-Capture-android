#include "ps4_camera.h"

#include "ps4_ak5703.h"
#include "ps4_constants.h"

#include <cstring>
#include <vector>

#include <android/log.h>

namespace pscam {

namespace {

#define PSCAM_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)

const IspGeometry kGeometries[] = {
    {1, 166666, 3448, 808, 1280, 800, 60},
    {2, 83333, 1748, 408, 640, 400, 120},
    {3, 41666, 898, 200, 320, 192, 240},
};

constexpr uint8_t kUvcSetCur = 0x01;
constexpr uint16_t kVsProbe = 0x0100;
constexpr uint16_t kVsCommit = 0x0200;

void put16(uint8_t* buffer, uint16_t value) {
    buffer[0] = static_cast<uint8_t>(value & 0xFFu);
    buffer[1] = static_cast<uint8_t>(value >> 8u);
}

void put32(uint8_t* buffer, uint32_t value) {
    buffer[0] = static_cast<uint8_t>(value & 0xFFu);
    buffer[1] = static_cast<uint8_t>((value >> 8u) & 0xFFu);
    buffer[2] = static_cast<uint8_t>((value >> 16u) & 0xFFu);
    buffer[3] = static_cast<uint8_t>(value >> 24u);
}

uint32_t read32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

bool controlTransfer(libusb_device_handle* handle, uint8_t requestType, uint8_t request,
                     uint16_t value, uint16_t index, uint8_t* data, uint16_t length,
                     std::string* error, const char* label) {
    const int result = libusb_control_transfer(handle, requestType, request, value, index,
                                               data, length, 1000);
    if (result < 0) {
        if (error != nullptr) {
            *error = std::string(label) + ": " + libusb_error_name(result);
        }
        return false;
    }
    return true;
}

void resyncControlPipe(libusb_device_handle* handle) {
    libusb_clear_halt(handle, 0x00);
    uint8_t probe[26] = {};
    libusb_control_transfer(handle, 0xA1, 0x81, kVsProbe, 1, probe, sizeof(probe), 500);
}

bool controlWithRecovery(libusb_device_handle* handle, uint8_t requestType, uint8_t request,
                         uint16_t value, uint16_t index, uint8_t* data, uint16_t length) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (libusb_control_transfer(handle, requestType, request, value, index,
                                    data, length, 1000) >= 0) {
            return true;
        }
        resyncControlPipe(handle);
    }
    return false;
}

}  // namespace

CameraEntities findVideoEntities(libusb_device* device) {
    CameraEntities entities;
    libusb_config_descriptor* config = nullptr;
    if (libusb_get_config_descriptor(device, 0, &config) != LIBUSB_SUCCESS) {
        return entities;
    }
    for (int interfaceIndex = 0; interfaceIndex < config->bNumInterfaces; ++interfaceIndex) {
        const libusb_interface& interface = config->interface[interfaceIndex];
        for (int altIndex = 0; altIndex < interface.num_altsetting; ++altIndex) {
            const libusb_interface_descriptor& descriptor = interface.altsetting[altIndex];
            if (descriptor.bInterfaceClass != 0x0E || descriptor.bInterfaceSubClass != 0x01) {
                continue;
            }
            const uint8_t* extra = descriptor.extra;
            int remaining = descriptor.extra_length;
            while (remaining >= 4) {
                const int length = extra[0];
                if (length < 4 || length > remaining) {
                    break;
                }
                if (extra[1] == 0x24 && extra[2] == 0x02 && length >= 6) {
                    const uint16_t terminalType =
                        static_cast<uint16_t>(extra[4] | (extra[5] << 8u));
                    if (terminalType == 0x0201) {
                        entities.cameraTerminal = extra[3];
                    }
                } else if (extra[1] == 0x24 && extra[2] == 0x05) {
                    entities.processingUnit = extra[3];
                }
                extra += length;
                remaining -= length;
            }
        }
    }
    libusb_free_config_descriptor(config);
    return entities;
}

bool setAeModeAuto(libusb_device_handle* handle, uint8_t terminal) {
    if (handle == nullptr || terminal == 0) {
        return false;
    }
    uint8_t mode = 0x02;
    const bool applied = controlWithRecovery(
        handle, 0x21, kUvcSetCur, 0x02u << 8u,
        static_cast<uint16_t>(terminal) << 8u, &mode, 1);
    PSCAM_LOG("AE auto terminal=%u applied=%d", terminal, applied ? 1 : 0);
    return applied;
}

bool getPuControl(libusb_device_handle* handle, uint8_t unit, uint8_t selector,
                  uint8_t* data, uint16_t length) {
    if (handle == nullptr || unit == 0 || data == nullptr) {
        return false;
    }
    return controlWithRecovery(handle, 0xA1, 0x81,
                               static_cast<uint16_t>(selector) << 8u,
                               static_cast<uint16_t>(unit) << 8u, data, length);
}

bool setPuControl(libusb_device_handle* handle, uint8_t unit, uint8_t selector,
                  const uint8_t* data, uint16_t length) {
    if (handle == nullptr || unit == 0 || data == nullptr) {
        return false;
    }
    return controlWithRecovery(handle, 0x21, kUvcSetCur,
                               static_cast<uint16_t>(selector) << 8u,
                               static_cast<uint16_t>(unit) << 8u,
                               const_cast<uint8_t*>(data), length);
}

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

bool configureVideo(libusb_device_handle* handle, const IspGeometry& geometry,
                    uint32_t* packetSize, bool micAuto, uint8_t micGain,
                    std::string* error) {
    if (handle == nullptr || packetSize == nullptr) {
        if (error != nullptr) {
            *error = "no open camera handle";
        }
        return false;
    }

    int configuration = -1;
    libusb_get_configuration(handle, &configuration);
    if (configuration != 1) {
        const int result = libusb_set_configuration(handle, 1);
        if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_BUSY) {
            if (error != nullptr) {
                *error = std::string("set configuration failed: ") + libusb_error_name(result);
            }
            return false;
        }
    }

    for (int interface = 0; interface < 2; ++interface) {
        const int active = libusb_kernel_driver_active(handle, interface);
        if (active == 1) {
            const int detached = libusb_detach_kernel_driver(handle, interface);
            if (detached != LIBUSB_SUCCESS) {
                if (error != nullptr) {
                    *error = std::string("detach interface ") + std::to_string(interface) +
                             " failed: " + libusb_error_name(detached);
                }
                return false;
            }
        } else if (active < 0 && active != LIBUSB_ERROR_NOT_SUPPORTED) {
            if (error != nullptr) {
                *error = std::string("kernel driver query for interface ") +
                         std::to_string(interface) + " failed: " + libusb_error_name(active);
            }
            return false;
        }
        const int claimed = libusb_claim_interface(handle, interface);
        if (claimed != LIBUSB_SUCCESS) {
            if (error != nullptr) {
                *error = std::string("claim interface ") + std::to_string(interface) +
                         " failed: " + libusb_error_name(claimed);
            }
            return false;
        }
    }

    libusb_device* device = libusb_get_device(handle);
    const CameraEntities entities = findVideoEntities(device);
    PSCAM_LOG("UVC entities: terminal=%u processing_unit=%u",
              entities.cameraTerminal, entities.processingUnit);
    if (!setAeModeAuto(handle, entities.cameraTerminal)) {
        if (error != nullptr) {
            *error = "AE auto setup failed";
        }
        return false;
    }
    if (!ak5703BringUp(handle)) {
        PSCAM_LOG("AK5703 bring-up incomplete");
    }
    ak5703SetMicGain(handle, micAuto, micGain);

    const int maxPacket = libusb_get_max_alt_packet_size(
        device, 1, 1, pscam::kStreamEndpoint);
    if (maxPacket <= 0) {
        if (error != nullptr) {
            *error = std::string("invalid iso packet size: ") + std::to_string(maxPacket);
        }
        return false;
    }
    *packetSize = static_cast<uint32_t>(maxPacket);
    PSCAM_LOG("camera ready: speed=%d packet_size=%u", libusb_get_device_speed(device), *packetSize);

    const int altResult = libusb_set_interface_alt_setting(handle, 1, 1);
    if (altResult != LIBUSB_SUCCESS) {
        if (error != nullptr) {
            *error = std::string("set alt setting failed: ") + libusb_error_name(altResult);
        }
        return false;
    }

    uint8_t maxProbe[26] = {};
    if (!controlTransfer(handle, 0xA1, 0x83, kVsProbe, 1, maxProbe, sizeof(maxProbe),
                         error, "VS_PROBE GET_MAX")) {
        return false;
    }

    uint8_t probe[26] = {};
    std::memcpy(probe, maxProbe, sizeof(probe));
    put16(probe + 0, 0x0001);
    probe[2] = 1;
    probe[3] = geometry.frameIndex;
    put32(probe + 4, geometry.interval);
    put32(probe + 18, frameBytes(geometry));
    put32(probe + 22, *packetSize);

    if (!controlTransfer(handle, 0x21, kUvcSetCur, kVsProbe, 1, probe, sizeof(probe),
                         error, "VS_PROBE SET")) {
        return false;
    }

    uint8_t got[26] = {};
    if (!controlTransfer(handle, 0xA1, 0x81, kVsProbe, 1, got, sizeof(got),
                         error, "VS_PROBE GET_CUR")) {
        return false;
    }
    if (read32(got + 22) == 0) {
        put32(got + 22, *packetSize);
    }

    if (!controlTransfer(handle, 0x21, kUvcSetCur, kVsCommit, 1, got, sizeof(got),
                         error, "VS_COMMIT SET")) {
        return false;
    }

    uint8_t committed[26] = {};
    if (libusb_control_transfer(handle, 0xA1, 0x81, kVsCommit, 1, committed,
                                sizeof(committed), 1000) >= 0) {
        PSCAM_LOG("commit: format=%u frame=%u interval=%u frame_size=%u payload=%u",
                  committed[2], committed[3], read32(committed + 4),
                  read32(committed + 18), read32(committed + 22));
    }
    return true;
}

}  // namespace pscam
