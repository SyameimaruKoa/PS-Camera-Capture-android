#pragma once

#include <cstdint>
#include <string>

#include <libusb.h>

namespace pscam {

struct IspGeometry {
    uint8_t frameIndex;
    uint32_t interval;
    uint32_t rowPx;
    uint32_t rows;
    uint32_t eyeW;
    uint32_t eyeH;
    uint32_t fps;
};

struct CameraEntities {
    uint8_t cameraTerminal = 0;
    uint8_t processingUnit = 0;
};

constexpr uint8_t kPuPowerLineCs = 0x05;
constexpr uint8_t kPuGainCs = 0x04;
constexpr uint8_t kPuWbTempCs = 0x0A;
constexpr uint8_t kPuWbAutoCs = 0x0B;

const IspGeometry& geometryForMode(int mode);
uint32_t frameBytes(const IspGeometry& geometry);

bool openRunningDevice(libusb_context* context, libusb_device_handle** handle, std::string* error);
CameraEntities findVideoEntities(libusb_device* device);
bool setAeModeAuto(libusb_device_handle* handle, uint8_t terminal);
bool getPuControl(libusb_device_handle* handle, uint8_t unit, uint8_t selector,
                  uint8_t* data, uint16_t length);
bool setPuControl(libusb_device_handle* handle, uint8_t unit, uint8_t selector,
                  const uint8_t* data, uint16_t length);
bool configureVideo(libusb_device_handle* handle, const IspGeometry& geometry,
                    uint32_t* packetSize, bool micAuto, uint8_t micGain,
                    std::string* error);

}  // namespace pscam
