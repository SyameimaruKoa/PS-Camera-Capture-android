#include "ps4_ak5703.h"

#include <cstdint>
#include <vector>
#include <unistd.h>

namespace pscam {

namespace {

constexpr uint8_t kSubaddr = 0x24;
constexpr uint8_t kWriteMode = 0x0B;

struct Register {
    uint16_t address;
    uint8_t value;
};

constexpr Register kInit[] = {
    {0x0000, 0x0F},
    {0x0000, 0x00},
    {0x0010, 0x00},
    {0x0001, 0x09},
    {0x0002, 0xC0},
    {0x0003, 0xC4},
    {0x0004, 0x04},
    {0x0005, 0x0B},
    {0x0006, 0x00},
    {0x0007, 0xA8},
    {0x0008, 0xA8},
    {0x0009, 0x84},
    {0x000A, 0x00},
    {0x000B, 0xE1},
    {0x000C, 0x00},
    {0x000D, 0x00},
    {0x000E, 0x00},
    {0x000F, 0x00},
    {0x0011, 0x00},
    {0x0012, 0xC0},
    {0x0013, 0x04},
    {0x0014, 0x04},
    {0x0015, 0x00},
    {0x0016, 0x00},
    {0x0017, 0xA8},
    {0x0018, 0xA8},
    {0x0019, 0x80},
    {0x001A, 0x00},
    {0x001B, 0xE1},
    {0x001C, 0x00},
    {0x001D, 0x00},
    {0x001E, 0x00},
    {0x001F, 0x00},
    {0x0020, 0xA9},
    {0x0021, 0x1F},
    {0x0022, 0xAD},
    {0x0023, 0x20},
    {0x0024, 0x00},
    {0x0025, 0x00},
    {0x0026, 0x00},
    {0x0027, 0x00},
    {0x0028, 0x00},
    {0x0028, 0x00},
    {0x002A, 0x00},
    {0x002B, 0x00},
    {0x002C, 0x00},
    {0x002D, 0x00},
    {0x002E, 0xAD},
    {0x002F, 0x00},
    {0x0030, 0x09},
    {0x0031, 0x1F},
    {0x0032, 0x0D},
    {0x0033, 0x20},
    {0x0034, 0x00},
    {0x0035, 0x00},
    {0x0036, 0x00},
    {0x0037, 0x00},
    {0x0001, 0x08},
    {0x0003, 0xC4},
    {0x0005, 0x0B},
    {0x0000, 0x04},
    {0x0001, 0x09},
    {0x0000, 0x0C},
    {0x0010, 0x08},
    {0x0002, 0xC0},
    {0x0007, 0xA8},
    {0x0008, 0xA8},
    {0x0012, 0xC0},
    {0x0017, 0xA8},
    {0x0018, 0xA8},
    {0x0000, 0x0F},
    {0x0010, 0x0B},
};

constexpr int kInitCount = static_cast<int>(sizeof(kInit) / sizeof(kInit[0]));

}  // namespace

bool ak5703WriteRegisters(libusb_device_handle* handle, const Register* regs, int count) {
    if (handle == nullptr || count < 1) {
        return false;
    }
    std::vector<uint8_t> payload(static_cast<size_t>(8 + 4 * count), 0);
    payload[0] = kWriteMode;
    for (int index = 0; index < count; ++index) {
        payload[8 + 4 * index] = static_cast<uint8_t>(regs[index].address & 0xFFu);
        payload[9 + 4 * index] = static_cast<uint8_t>(regs[index].address >> 8u);
        payload[10 + 4 * index] = regs[index].value;
        payload[11 + 4 * index] = kSubaddr;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        const int result = libusb_control_transfer(handle, 0x40, 0xA4, 0, 0,
                                                   payload.data(),
                                                   static_cast<uint16_t>(payload.size()), 1000);
        if (result >= 0) {
            return true;
        }
        libusb_clear_halt(handle, 0x00);
        usleep(2000);
    }
    return false;
}

bool ak5703SetMicGain(libusb_device_handle* handle, bool automatic, uint8_t gainIndex) {
    if (gainIndex > 7u) {
        return false;
    }
    if (automatic) {
        const Register params[3] = {
            {0x0009, 0x03},
            {0x000B, 0xE1},
            {0x001B, 0xE1},
        };
        if (!ak5703WriteRegisters(handle, params, 3)) {
            return false;
        }
        const Register enable[2] = {
            {0x000A, 0x41},
            {0x001A, 0x01},
        };
        return ak5703WriteRegisters(handle, enable, 2);
    }
    const Register disable[2] = {
        {0x000A, 0x00},
        {0x001A, 0x00},
    };
    if (!ak5703WriteRegisters(handle, disable, 2)) {
        return false;
    }
    const uint8_t value = static_cast<uint8_t>(0xC0u | (gainIndex << 4u));
    const Register manual[2] = {
        {0x0002, value},
        {0x0012, value},
    };
    return ak5703WriteRegisters(handle, manual, 2);
}

bool ak5703BringUp(libusb_device_handle* handle) {
    int accepted = 0;
    for (int index = 0; index < kInitCount; ++index) {
        std::vector<uint8_t> payload(12, 0);
        payload[0] = kWriteMode;
        payload[8] = static_cast<uint8_t>(kInit[index].address & 0xFFu);
        payload[9] = static_cast<uint8_t>(kInit[index].address >> 8u);
        payload[10] = kInit[index].value;
        payload[11] = kSubaddr;
        int result = LIBUSB_ERROR_PIPE;
        for (int attempt = 0; attempt < 4; ++attempt) {
            result = libusb_control_transfer(handle, 0x40, 0xA4, 0, 0,
                                             payload.data(),
                                             static_cast<uint16_t>(payload.size()), 1000);
            if (result >= 0) {
                break;
            }
            usleep(2000);
        }
        if (result >= 0) {
            ++accepted;
        }
    }
    const bool ready = accepted == kInitCount;
    if (ready) {
        ak5703SetMicGain(handle, true, 4);
    }
    return ready;
}

}  // namespace pscam
