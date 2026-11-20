# Third-party notices

## libusb 1.0.27

- Source: https://github.com/libusb/libusb (tag `v1.0.27`)
- License: GNU Lesser General Public License version 2.1 or later
- Vendored as a git submodule at `app/src/main/cpp/third_party/libusb`

## libsu 6.0.0

- Source: https://github.com/topjohnwu/libsu
- License: Apache License 2.0
- Modules: `core`, `service`
- Used to launch the C++ capture core in a root process via `RootService` and AIDL

## PlayStation Camera firmware (not distributed)

- `firmware.bin` is downloaded at runtime and verified against SHA-1
  `8b8a6621d358f6782c2e3b31aac2cdfb25102c00` before upload.
- The blob originates from Sony PlayStation 4 system software. No license is
  granted by Sony for redistribution; this project does not bundle it.

## Reference implementations

USB upload sequence and camera register knowledge are derived from:

- OrbisEyeCam / PS4EYECam by Antonio Jose Ramos Marquez (bigboss),
  GPL-2.0-or-later
- PSMoveAPI by Thomas Perl, BSD-2-Clause (PS4 firmware helper carries a
  GPL-2.0-or-later header)
- PSCam4Windows by BumbleTree, GPL-2.0

The register table in `ps4_ak5703.cpp` originates from bigboss's GPL-2.0-or-later
driver data. Code derived from GPL-2.0-only sources has been rewritten; this
project is licensed under GPL-3.0-or-later.
