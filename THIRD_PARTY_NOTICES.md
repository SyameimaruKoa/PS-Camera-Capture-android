# Third-party notices

## libusb 1.0.27

- Source: https://github.com/libusb/libusb (tag `v1.0.27`)
- License: GNU Lesser General Public License version 2.1 or later
- Vendored as a git submodule at `app/src/main/cpp/third_party/libusb`

The library is compiled from source and linked statically. Its license text is
available at https://www.gnu.org/licenses/old-licenses/lgpl-2.1.txt

## PlayStation Camera firmware (not distributed)

- `firmware.bin` is downloaded at runtime from the community mirrors listed in
  `README.md` and verified against SHA-1 `8b8a6621d358f6782c2e3b31aac2cdfb25102c00`
  before every upload.
- The blob originates from Sony PlayStation 4 system software. No license is
  granted by Sony for redistribution; this project does not bundle it.

## Reference implementations

The USB upload sequence and camera register knowledge are derived from:

- OrbisEyeCam / PS4EYECam by Antonio Jose Ramos Marquez (bigboss), GPL-2.0-or-later
- PSCam4Windows by BumbleTree, GPL-2.0
- PSMoveAPI by Thomas Perl, BSD-2-Clause (the PS4 firmware helper carries a
  GPL-2.0-or-later header)

This project is therefore licensed under GPL-2.0-or-later.
