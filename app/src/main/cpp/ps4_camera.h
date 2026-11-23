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

const IspGeometry& geometryForMode(int mode);
uint32_t frameBytes(const IspGeometry& geometry);

bool openRunningDevice(libusb_context* context, libusb_device_handle** handle, std::string* error);
bool configureVideo(libusb_device_handle* handle, const IspGeometry& geometry, std::string* error);
bool syncAutoExposure(libusb_device_handle* handle, bool autoMode);
bool setAutoExposureMode(libusb_device_handle* handle, uint8_t mode);

}  // namespace pscam
