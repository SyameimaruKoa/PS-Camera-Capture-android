#pragma once

#include <libusb.h>

namespace pscam {

bool ak5703BringUp(libusb_device_handle* handle);

}  // namespace pscam
