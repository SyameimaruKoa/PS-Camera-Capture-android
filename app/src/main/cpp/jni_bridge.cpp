#include <jni.h>

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <libusb.h>

#include "audio_pair.h"
#include "media_encoder.h"
#include "ps4_camera.h"
#include "ps4_constants.h"
#include "ps4_firmware.h"
#include "ps4_frame_parser.h"
#include "v4l2_backend.h"
#include "yuv_convert.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

#define PSCAM_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)

constexpr uint8_t kIsoEndpoint = 0x81;
constexpr int kPacketsPerTransfer = 16;
constexpr int kTransferCount = 8;
constexpr uint32_t kPacketSize = 49152;

struct DumpState {
    std::mutex mutex;
    std::FILE* file = nullptr;
    std::atomic<uint64_t> bytesWritten{0};
    std::atomic<int> pending{0};
    std::atomic<bool> stopRequested{false};
    uint64_t byteLimit = 0;
};

DumpState gDump;
libusb_context* gContext = nullptr;
libusb_device_handle* gHandle = nullptr;
std::thread gStreamThread;
std::atomic<bool> gStreaming{false};

std::mutex gPreviewMutex;
ANativeWindow* gPreviewWindow = nullptr;
std::mutex gCaptureMutex;
pscam::V4L2Backend gCaptureBackend;

void renderPreview(const std::vector<uint8_t>& yuyv, int width, int height) {
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    if (gPreviewWindow == nullptr || yuyv.empty()) {
        return;
    }
    const int previewWidth = width > 1 ? width / 2 : width;
    const int previewHeight = height > 1 ? height / 2 : height;
    ANativeWindow_setBuffersGeometry(gPreviewWindow, previewWidth, previewHeight,
                                     WINDOW_FORMAT_RGBA_8888);
    ANativeWindow_Buffer buffer{};
    if (ANativeWindow_lock(gPreviewWindow, &buffer, nullptr) != 0) {
        return;
    }
    uint8_t* pixels = static_cast<uint8_t*>(buffer.bits);
    pscam::yuyvToRgbaScaled(yuyv.data(), width, height, pixels,
                            buffer.width, buffer.height, buffer.stride * 4);
    ANativeWindow_unlockAndPost(gPreviewWindow);
}

void writePacket(const uint8_t* data, int length) {
    if (length <= 0 || data == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(gDump.mutex);
    if (gDump.file == nullptr || gDump.bytesWritten.load() >= gDump.byteLimit) {
        return;
    }
    const uint32_t recordLength = static_cast<uint32_t>(length);
    const uint8_t header[4] = {
        static_cast<uint8_t>(recordLength & 0xFFu),
        static_cast<uint8_t>((recordLength >> 8u) & 0xFFu),
        static_cast<uint8_t>((recordLength >> 16u) & 0xFFu),
        static_cast<uint8_t>((recordLength >> 24u) & 0xFFu),
    };
    std::fwrite(header, 1, sizeof(header), gDump.file);
    std::fwrite(data, 1, static_cast<size_t>(length), gDump.file);
    gDump.bytesWritten.fetch_add(sizeof(header) + static_cast<uint64_t>(length));
}

void LIBUSB_CALL isoCallback(libusb_transfer* transfer) {
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        const uint8_t* cursor = transfer->buffer;
        for (int index = 0; index < transfer->num_iso_packets; ++index) {
            const libusb_iso_packet_descriptor& packet = transfer->iso_packet_desc[index];
            writePacket(cursor, static_cast<int>(packet.actual_length));
            cursor += packet.length;
        }
    }
    gDump.pending.fetch_sub(1);
}

void streamThread(int mode, uint64_t byteLimit) {
    const pscam::IspGeometry& geometry = pscam::geometryForMode(mode);
    std::string error;
    if (!pscam::configureVideo(gHandle, geometry, &error)) {
        gDump.stopRequested.store(true);
        return;
    }

    std::vector<libusb_transfer*> transfers;
    for (int index = 0; index < kTransferCount; ++index) {
        libusb_transfer* transfer = libusb_alloc_transfer(kPacketsPerTransfer);
        if (transfer == nullptr) {
            break;
        }
        const size_t bufferSize = static_cast<size_t>(kPacketsPerTransfer) * kPacketSize;
        uint8_t* buffer = static_cast<uint8_t*>(std::malloc(bufferSize));
        if (buffer == nullptr) {
            libusb_free_transfer(transfer);
            break;
        }
        std::memset(buffer, 0, bufferSize);
        libusb_fill_iso_transfer(transfer, gHandle, kIsoEndpoint, buffer,
                                 static_cast<int>(bufferSize), kPacketsPerTransfer,
                                 isoCallback, nullptr, 1000);
        libusb_set_iso_packet_lengths(transfer, kPacketSize);
        transfers.push_back(transfer);
    }

    gDump.pending.store(static_cast<int>(transfers.size()));
    for (libusb_transfer* transfer : transfers) {
        const int result = libusb_submit_transfer(transfer);
        if (result != LIBUSB_SUCCESS) {
            gDump.pending.fetch_sub(1);
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (gDump.pending.load() > 0 &&
           !gDump.stopRequested.load() &&
           gDump.bytesWritten.load() < byteLimit &&
           std::chrono::steady_clock::now() < deadline) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(gContext, &timeout, nullptr);
    }

    for (libusb_transfer* transfer : transfers) {
        libusb_cancel_transfer(transfer);
    }
    while (gDump.pending.load() > 0) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(gContext, &timeout, nullptr);
    }
    for (libusb_transfer* transfer : transfers) {
        std::free(transfer->buffer);
        libusb_free_transfer(transfer);
    }
    gStreaming.store(false);
}

void closeUsb() {
    if (gHandle != nullptr) {
        libusb_close(gHandle);
        gHandle = nullptr;
    }
    if (gContext != nullptr) {
        libusb_exit(gContext);
        gContext = nullptr;
    }
}

int openFromFd(int fd) {
    closeUsb();
    const int initResult = libusb_init(&gContext);
    if (initResult != LIBUSB_SUCCESS) {
        return -1;
    }
    const int result = libusb_wrap_sys_device(gContext, static_cast<intptr_t>(fd), &gHandle);
    if (result != LIBUSB_SUCCESS) {
        closeUsb();
        return -2;
    }
    return 0;
}

libusb_device_handle* findUsbDevice(uint16_t vendorId, uint16_t productId) {
    libusb_device** list = nullptr;
    libusb_device_handle* handle = nullptr;
    const ssize_t count = libusb_get_device_list(nullptr, &list);
    if (count < 0) {
        return nullptr;
    }
    for (ssize_t index = 0; index < count; ++index) {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(list[index], &descriptor) != LIBUSB_SUCCESS) {
            continue;
        }
        if (descriptor.idVendor == vendorId && descriptor.idProduct == productId) {
            libusb_open(list[index], &handle);
            break;
        }
    }
    libusb_free_device_list(list, 1);
    return handle;
}

bool waitForRunningCamera() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        libusb_device** list = nullptr;
        const ssize_t count = libusb_get_device_list(nullptr, &list);
        bool found = false;
        if (count >= 0) {
            for (ssize_t index = 0; index < count; ++index) {
                libusb_device_descriptor descriptor{};
                if (libusb_get_device_descriptor(list[index], &descriptor) != LIBUSB_SUCCESS) {
                    continue;
                }
                if (descriptor.idVendor == pscam::kVendorOmniVision &&
                    (descriptor.idProduct == pscam::kPidPs4CameraFinal ||
                     descriptor.idProduct == pscam::kPidPs4CameraLegacy)) {
                    found = true;
                    break;
                }
            }
            libusb_free_device_list(list, 1);
        }
        if (found) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return false;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_nativeVersion(JNIEnv* env, jobject) {
    return env->NewStringUTF("0.2.0");
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_openBoot(JNIEnv*, jobject, jint fd) {
    return openFromFd(fd);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_verifyFirmware(JNIEnv* env, jobject,
                                                                   jstring jPath) {
    const char* chars = env->GetStringUTFChars(jPath, nullptr);
    const std::string path(chars);
    env->ReleaseStringUTFChars(jPath, chars);

    std::vector<uint8_t> firmware;
    std::string error;
    if (!pscam::readFirmware(path, &firmware, &error)) {
        PSCAM_LOG("readFirmware failed: %s", error.c_str());
        return -1;
    }
    if (!pscam::verifyFirmware(firmware, &error)) {
        PSCAM_LOG("verifyFirmware failed: %s", error.c_str());
        return -2;
    }
    PSCAM_LOG("firmware verified: %zu bytes", firmware.size());
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_uploadFirmware(JNIEnv* env, jobject,
                                                                   jstring jPath) {
    const char* chars = env->GetStringUTFChars(jPath, nullptr);
    const std::string path(chars);
    env->ReleaseStringUTFChars(jPath, chars);

    std::vector<uint8_t> firmware;
    std::string error;
    if (!pscam::readFirmware(path, &firmware, &error)) {
        return -10;
    }
    if (!pscam::verifyFirmware(firmware, &error)) {
        return -11;
    }
    if (!pscam::uploadFirmware(gHandle, firmware, &error)) {
        PSCAM_LOG("uploadFirmware failed: %s", error.c_str());
        return -12;
    }
    PSCAM_LOG("firmware uploaded, reboot sent");
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_closeUsb(JNIEnv*, jobject) {
    closeUsb();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_openRunning(JNIEnv*, jobject, jint fd) {
    return openFromFd(fd);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_startDump(JNIEnv* env, jobject,
                                                              jstring jPath, jint mode,
                                                              jlong byteLimit) {
    if (gHandle == nullptr || gStreaming.load()) {
        return -1;
    }
    const char* chars = env->GetStringUTFChars(jPath, nullptr);
    const std::string path(chars);
    env->ReleaseStringUTFChars(jPath, chars);

    {
        std::lock_guard<std::mutex> lock(gDump.mutex);
        if (gDump.file != nullptr) {
            std::fclose(gDump.file);
        }
        gDump.file = std::fopen(path.c_str(), "wb");
        if (gDump.file == nullptr) {
            return -2;
        }
        gDump.bytesWritten.store(0);
        gDump.stopRequested.store(false);
        gDump.byteLimit = static_cast<uint64_t>(byteLimit);
    }

    gStreaming.store(true);
    gStreamThread = std::thread(streamThread, mode, static_cast<uint64_t>(byteLimit));
    gStreamThread.detach();
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_stopDump(JNIEnv*, jobject) {
    gDump.stopRequested.store(true);
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_dumpedBytes(JNIEnv*, jobject) {
    return static_cast<jlong>(gDump.bytesWritten.load());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_isStreaming(JNIEnv*, jobject) {
    return static_cast<jboolean>(gStreaming.load() ? JNI_TRUE : JNI_FALSE);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeVersionCode(JNIEnv*, jobject) {
    return 2;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeUploadFirmware(
        JNIEnv* env, jobject, jstring jPath) {
    const char* chars = env->GetStringUTFChars(jPath, nullptr);
    const std::string path(chars);
    env->ReleaseStringUTFChars(jPath, chars);

    std::vector<uint8_t> firmware;
    std::string error;
    if (!pscam::readFirmware(path, &firmware, &error)) {
        PSCAM_LOG("root firmware read failed: %s", error.c_str());
        return -1;
    }
    if (!pscam::verifyFirmware(firmware, &error)) {
        PSCAM_LOG("root firmware verify failed: %s", error.c_str());
        return -2;
    }

    libusb_context* context = nullptr;
    if (libusb_init(&context) != LIBUSB_SUCCESS) {
        return -3;
    }
    libusb_device_handle* handle = findUsbDevice(pscam::kVendorOmniVision, pscam::kPidUsbBoot);
    if (handle == nullptr) {
        libusb_exit(context);
        return -4;
    }
    const bool uploaded = pscam::uploadFirmware(handle, firmware, &error);
    libusb_close(handle);
    libusb_exit(context);
    if (!uploaded) {
        PSCAM_LOG("root firmware upload failed: %s", error.c_str());
        return -5;
    }
    if (!waitForRunningCamera()) {
        PSCAM_LOG("root firmware re-enumeration timeout");
        return -6;
    }
    return 0;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeDumpFrames(
        JNIEnv* env, jobject, jstring jPath, jint mode, jint frameCount) {
    const char* chars = env->GetStringUTFChars(jPath, nullptr);
    const std::string path(chars);
    env->ReleaseStringUTFChars(jPath, chars);

    const pscam::IspGeometry& geometry = pscam::geometryForMode(mode);
    std::string error;
    bool configured = false;
    {
        std::lock_guard<std::mutex> lock(gCaptureMutex);
        gCaptureBackend.close();
        for (int index = 0; index < 64; ++index) {
            const std::string candidate = "/dev/video" + std::to_string(index);
            if (!gCaptureBackend.open(candidate, &error)) {
                continue;
            }
            if (!gCaptureBackend.configure(geometry.rowPx, geometry.rows,
                                           geometry.fps, &error)) {
                gCaptureBackend.close();
                continue;
            }
            PSCAM_LOG("using V4L2 device %s", candidate.c_str());
            configured = true;
            break;
        }
        if (!configured) {
            PSCAM_LOG("no usable V4L2 capture device: %s", error.c_str());
            return -1;
        }
        if (!gCaptureBackend.start(&error)) {
            PSCAM_LOG("V4L2 start failed: %s", error.c_str());
            return -3;
        }
    }

    const int outputFd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (outputFd < 0) {
        {
            std::lock_guard<std::mutex> lock(gCaptureMutex);
            gCaptureBackend.stop();
        }
        return -4;
    }

    pscam::MediaEncoder encoder;
    const int outputWidth = static_cast<int>(geometry.eyeW) * 2;
    const int outputHeight = static_cast<int>(geometry.eyeH);
    if (!encoder.open(env, outputFd, outputWidth, outputHeight,
                      static_cast<int>(geometry.fps), &error)) {
        PSCAM_LOG("MediaEncoder open failed: %s", error.c_str());
        ::close(outputFd);
        {
            std::lock_guard<std::mutex> lock(gCaptureMutex);
            gCaptureBackend.stop();
        }
        return -5;
    }

    std::vector<int16_t> mainPcm;
    std::vector<int16_t> subPcm;
    int64_t firstVideoPts = -1;
    int64_t consumedAudioSamples = 0;
    constexpr size_t kAacFrameSamples = 1024;
    const double inputRate = static_cast<double>(geometry.eyeH) *
                             static_cast<double>(geometry.fps) * 8.0;

    for (int index = 0; index < frameCount; ++index) {
        pscam::V4L2Frame frame;
        if (!gCaptureBackend.nextFrame(&frame, &error)) {
            PSCAM_LOG("V4L2 nextFrame failed: %s", error.c_str());
            break;
        }
        pscam::ParsedFrame parsed;
        if (!pscam::parseFrame(frame.data.data(), frame.data.size(), geometry, true, &parsed)) {
            PSCAM_LOG("parseFrame failed on frame %d", index);
            continue;
        }
        if (firstVideoPts < 0) {
            firstVideoPts = static_cast<int64_t>(frame.timestampUs);
        }
        const int64_t videoPtsUs = static_cast<int64_t>(frame.timestampUs) - firstVideoPts;
        renderPreview(parsed.sideBySide, outputWidth, outputHeight);
        encoder.encodeVideo(parsed.sideBySide.data(), parsed.sideBySide.size(), videoPtsUs);

        pscam::StereoPair pair;
        if (pscam::buildStereoPairs(parsed.audio.data(), geometry.eyeH,
                                    inputRate, &pair)) {
            mainPcm.insert(mainPcm.end(), pair.main.begin(), pair.main.end());
            subPcm.insert(subPcm.end(), pair.sub.begin(), pair.sub.end());
            while (mainPcm.size() >= kAacFrameSamples * 2u) {
                const int64_t ptsUs = consumedAudioSamples * 1000000LL / 48000LL;
                encoder.encodeAudio(true, mainPcm.data(), kAacFrameSamples, ptsUs);
                encoder.encodeAudio(false, subPcm.data(), kAacFrameSamples, ptsUs);
                mainPcm.erase(mainPcm.begin(), mainPcm.begin() + kAacFrameSamples * 2u);
                subPcm.erase(subPcm.begin(), subPcm.begin() + kAacFrameSamples * 2u);
                consumedAudioSamples += static_cast<int64_t>(kAacFrameSamples);
            }
        }
    }

    PSCAM_LOG("capture loop done, finishing muxer");
    encoder.finish(env);
    ::close(outputFd);
    {
        std::lock_guard<std::mutex> lock(gCaptureMutex);
        gCaptureBackend.stop();
    }
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeSetPreviewSurface(
        JNIEnv* env, jobject, jobject surface) {
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    if (gPreviewWindow != nullptr) {
        ANativeWindow_release(gPreviewWindow);
        gPreviewWindow = nullptr;
    }
    if (surface != nullptr) {
        gPreviewWindow = ANativeWindow_fromSurface(env, surface);
    }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeGetControls(JNIEnv* env,
                                                                            jobject) {
    std::vector<pscam::V4L2ControlInfo> controls;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(gCaptureMutex);
        if (!gCaptureBackend.queryControls(&controls, &error)) {
            PSCAM_LOG("queryControls failed: %s", error.c_str());
        }
    }
    std::string result;
    for (const auto& control : controls) {
        result += std::to_string(control.id) + "|" + control.name + "|" +
                  std::to_string(control.minimum) + "|" + std::to_string(control.maximum) +
                  "|" + std::to_string(control.step) + "|" +
                  std::to_string(control.defaultValue) + "|" + std::to_string(control.value) +
                  ";";
    }
    return env->NewStringUTF(result.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeSetControl(JNIEnv*, jobject,
                                                                           jint id, jint value) {
    std::string error;
    std::lock_guard<std::mutex> lock(gCaptureMutex);
    if (!gCaptureBackend.setControlValue(static_cast<uint32_t>(id), value, &error)) {
        PSCAM_LOG("setControl %d=%d failed: %s", id, value, error.c_str());
        return -1;
    }
    return 0;
}
