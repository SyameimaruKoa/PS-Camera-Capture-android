# PS Camera Capture (Android)

Capture from the PlayStation Camera (CUH-ZEY1/ZEY2) over USB 3.0 on Android,
with both eye sensors and the four-microphone array.

## Status

- M0: project skeleton, NDK/libusb build, `poc_usb` enumerates the camera in
  USB Boot mode (`05A9:0580`) at SuperSpeed.

## Build

Requirements: JDK 17, Android SDK Platform 37, Build Tools 36.0.0,
NDK 30.0.16248370, CMake 3.31.6.

```sh
./gradlew :app:assembleDebug
```

APK: `app/build/outputs/apk/debug/app-debug.apk`

## PoC: USB enumeration

```sh
./gradlew :app:assembleDebug
adb push app/build/intermediates/cxx/Release/*/obj/arm64-v8a/poc_usb /data/local/tmp/poc_usb
adb shell "su -c 'chmod 755 /data/local/tmp/poc_usb && /data/local/tmp/poc_usb'"
```

`poc_usb --help` lists the options. On Android the binary needs root so libusb
can open `/dev/bus/usb`.

## Firmware

The camera has no firmware of its own. The final OV580 build is downloaded at
runtime and verified against:

- SHA-1: `8b8a6621d358f6782c2e3b31aac2cdfb25102c00`
- Size: 68032 bytes
- Mirrors:
  - `https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin`
  - `https://raw.githubusercontent.com/Hackinside/PS4-CAMERA-DRIVERS/master/firmware.bin`

## License

GPL-2.0-or-later. See `LICENSE` and `THIRD_PARTY_NOTICES.md`.
