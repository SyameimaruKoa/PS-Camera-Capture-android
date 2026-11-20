#include "usb_backend.h"

namespace pscam {

const char* speedName(int speed) {
    switch (speed) {
        case 0: return "UNKNOWN";
        case 1: return "LOW";
        case 2: return "FULL";
        case 3: return "HIGH";
        case 4: return "SUPER";
        case 5: return "SUPER_PLUS";
        default: return "?";
    }
}

}  // namespace pscam
