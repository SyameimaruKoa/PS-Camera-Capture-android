#include "ps4_firmware.h"

#include "sha1.h"

#ifdef __ANDROID__
#include <android/log.h>
#define PS4FW_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)
#else
#define PS4FW_LOG(...) ((void)0)
#endif

#include <cstdio>

namespace pscam {

bool readFirmware(const std::string& path, std::vector<uint8_t>* data, std::string* error) {
    if (data == nullptr) {
        if (error != nullptr) {
            *error = "null firmware output";
        }
        return false;
    }

    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        if (error != nullptr) {
            *error = "cannot open firmware: " + path;
        }
        return false;
    }

    bool ok = true;
    data->clear();
    uint8_t buffer[4096];
    while (true) {
        const size_t read = std::fread(buffer, 1, sizeof(buffer), file);
        data->insert(data->end(), buffer, buffer + read);
        if (read < sizeof(buffer)) {
            if (std::ferror(file) != 0) {
                ok = false;
            }
            break;
        }
    }
    std::fclose(file);

    if (!ok && error != nullptr) {
        *error = "failed while reading firmware: " + path;
    }
    return ok;
}

bool verifyFirmware(const std::vector<uint8_t>& data, std::string* error) {
    if (data.size() != kFirmwareSize) {
        if (error != nullptr) {
            *error = "firmware size mismatch: expected 68032, got " +
                     std::to_string(data.size());
        }
        return false;
    }
    const std::string actual = sha1Hex(data);
    if (actual != kFirmwareSha1) {
        if (error != nullptr) {
            *error = "firmware SHA-1 mismatch: expected " + std::string(kFirmwareSha1) +
                     ", got " + actual;
        }
        return false;
    }
    return true;
}

bool uploadFirmware(libusb_device_handle* handle, const std::vector<uint8_t>& firmware,
                    std::string* error) {
    if (handle == nullptr) {
        if (error != nullptr) {
            *error = "no open boot device";
        }
        return false;
    }

    const int configResult = libusb_set_configuration(handle, 1);
    const int claimResult = libusb_claim_interface(handle, 0);
    PS4FW_LOG("config=%s claim=%s", libusb_error_name(configResult),
              libusb_error_name(claimResult));

    constexpr uint32_t chunkSize = 512;
    uint16_t index = 0x14;
    uint16_t value = 0;

    for (size_t position = 0; position < firmware.size(); position += chunkSize) {
        const size_t remaining = firmware.size() - position;
        const uint16_t size = static_cast<uint16_t>(remaining < chunkSize ? remaining : chunkSize);
        const int result = libusb_control_transfer(
            handle, 0x40, 0x00, value, index,
            const_cast<uint8_t*>(firmware.data() + position), size, 5000
        );
        if (result != size) {
            if (error != nullptr) {
                *error = std::string("firmware upload failed at offset ") +
                         std::to_string(position) + ": " + libusb_error_name(result);
            }
            return false;
        }
        if (static_cast<uint32_t>(value) + size > 0xFFFFu) {
            ++index;
        }
        value += size;
    }

    const uint8_t reboot = 0x5B;
    libusb_control_transfer(handle, 0x40, 0x00, 0x2200, 0x8018,
                            const_cast<uint8_t*>(&reboot), 1, 5000);
    return true;
}

}  // namespace pscam
