#pragma once

#include <libusb.h>

namespace pscam {

bool ak5703BringUp(libusb_device_handle* handle);
bool ak5703SetMicGain(libusb_device_handle* handle, bool automatic, uint8_t gainIndex);

}  // namespace pscam
