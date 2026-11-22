cmake_minimum_required(VERSION 3.22)
project(PSCamRecorder LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LIBUSB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libusb)
set(LIBUSB_ANDROID_CONFIG ${LIBUSB_DIR}/android)

add_library(libusb STATIC
    ${LIBUSB_DIR}/libusb/core.c
    ${LIBUSB_DIR}/libusb/descriptor.c
    ${LIBUSB_DIR}/libusb/hotplug.c
    ${LIBUSB_DIR}/libusb/io.c
    ${LIBUSB_DIR}/libusb/sync.c
    ${LIBUSB_DIR}/libusb/strerror.c
    ${LIBUSB_DIR}/libusb/os/linux_usbfs.c
    ${LIBUSB_DIR}/libusb/os/events_posix.c
    ${LIBUSB_DIR}/libusb/os/threads_posix.c
    ${LIBUSB_DIR}/libusb/os/linux_netlink.c
)

target_include_directories(libusb PUBLIC
    ${LIBUSB_DIR}/libusb
    ${LIBUSB_DIR}/libusb/os
    ${LIBUSB_ANDROID_CONFIG}
)
target_compile_definitions(libusb PRIVATE HAVE_CONFIG_H _GNU_SOURCE)
target_compile_options(libusb PRIVATE -fvisibility=hidden -pthread)

find_library(log-lib log)
find_library(media-lib mediandk)
find_library(android-lib android)
find_library(egl-lib EGL)
find_library(gles-lib GLESv2)
target_link_libraries(libusb ${log-lib})

add_library(pscam_core STATIC
    usb_backend.cpp
    linux_usb_backend.cpp
    android_usb_backend.cpp
    sha1.cpp
    ps4_firmware.cpp
    ps4_camera.cpp
    ps4_ak5703.cpp
    v4l2_backend.cpp
    ps4_frame_parser.cpp
    audio_pair.cpp
    yuv_convert.cpp
    media_encoder.cpp
    fmp4_writer.cpp
)
target_include_directories(pscam_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pscam_core PUBLIC libusb ${media-lib} ${egl-lib} ${gles-lib})

add_executable(poc_usb poc_usb.cpp)
target_link_libraries(poc_usb pscam_core)

add_executable(poc_capture poc_capture.cpp)
target_link_libraries(poc_capture pscam_core)

add_executable(poc_stream poc_stream.cpp)
target_link_libraries(poc_stream pscam_core)

add_executable(poc_v4l2 poc_v4l2.cpp)
target_link_libraries(poc_v4l2 pscam_core)

add_library(pscam_jni SHARED jni_bridge.cpp)
target_link_libraries(pscam_jni pscam_core ${log-lib} ${android-lib})
