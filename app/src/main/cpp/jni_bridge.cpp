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

JavaVM* gVm = nullptr;

struct CaptureSession {
    std::mutex mutex;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> recording{false};
    std::atomic<bool> disconnectRequested{false};
    std::atomic<bool> stopRecordingRequested{false};
    pscam::V4L2Backend backend;
    pscam::IspGeometry geometry{};
    std::string devicePath;
    std::string lastError;
    std::string outputPath;
    std::atomic<int64_t> previewFrames{0};
    std::atomic<int64_t> recordedFrames{0};
    std::atomic<int64_t> firstFrameUs{0};
    std::atomic<int64_t> lastFrameUs{0};
    int mode = 0;
};

CaptureSession gSession;

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    gVm = vm;
    return JNI_VERSION_1_6;
}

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
    libusb_context* context = nullptr;
    if (libusb_init(&context) != LIBUSB_SUCCESS) {
        return false;
    }
    bool found = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline && !found) {
        libusb_device** list = nullptr;
        const ssize_t count = libusb_get_device_list(context, &list);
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
        if (!found) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
    libusb_exit(context);
    return found;
}

}  // namespace

namespace {

std::string readJString(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return std::string();
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    const std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

void captureThreadMain() {
    JNIEnv* env = nullptr;
    if (gVm == nullptr || gVm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        PSCAM_LOG("capture thread failed to attach to JVM");
        gSession.running.store(false);
        return;
    }

    pscam::MediaEncoder encoder;
    bool encoderOpen = false;
    int outputFd = -1;
    std::vector<int16_t> mainPcm;
    std::vector<int16_t> subPcm;
    int64_t consumedAudioSamples = 0;
    constexpr size_t kAacFrameSamples = 1024;
    const pscam::IspGeometry& geometry = gSession.geometry;
    const double inputRate = static_cast<double>(geometry.eyeH) *
                             static_cast<double>(geometry.fps) * 8.0;
    const int width = static_cast<int>(geometry.eyeW) * 2;
    const int height = static_cast<int>(geometry.eyeH);

    while (gSession.running.load() && !gSession.disconnectRequested.load()) {
        pscam::V4L2Frame frame;
        std::string error;
        if (!gSession.backend.nextFrame(&frame, &error)) {
            gSession.lastError = "capture stopped: " + error;
            PSCAM_LOG("V4L2 nextFrame failed: %s", error.c_str());
            break;
        }
        gSession.lastFrameUs.store(static_cast<int64_t>(frame.timestampUs));
        if (gSession.firstFrameUs.load() == 0) {
            gSession.firstFrameUs.store(static_cast<int64_t>(frame.timestampUs));
        }
        gSession.previewFrames.fetch_add(1);

        pscam::ParsedFrame parsed;
        if (!pscam::parseFrame(frame.data.data(), frame.data.size(), geometry, true, &parsed)) {
            continue;
        }
        renderPreview(parsed.sideBySide, width, height);

        const bool wantRecording = gSession.recording.load() &&
                                   !gSession.stopRecordingRequested.load();
        if (wantRecording) {
            if (!encoderOpen) {
                outputFd = ::open(gSession.outputPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (outputFd < 0 || !encoder.open(env, outputFd, width, height,
                                                  static_cast<int>(geometry.fps), &error)) {
                    gSession.lastError = error.empty() ? "cannot open output file" : error;
                    PSCAM_LOG("encoder open failed: %s", gSession.lastError.c_str());
                    if (outputFd >= 0) {
                        ::close(outputFd);
                    }
                    outputFd = -1;
                    gSession.recording.store(false);
                    continue;
                }
                encoderOpen = true;
                consumedAudioSamples = 0;
                mainPcm.clear();
                subPcm.clear();
                gSession.recordedFrames.store(0);
                PSCAM_LOG("recording started: %s", gSession.outputPath.c_str());
            }
            const int64_t videoIndex = gSession.recordedFrames.fetch_add(1);
            const int64_t videoPtsUs =
                videoIndex * 1000000LL / static_cast<int64_t>(geometry.fps);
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
        } else if (encoderOpen) {
            encoder.finish(env);
            if (outputFd >= 0) {
                ::close(outputFd);
            }
            outputFd = -1;
            encoderOpen = false;
            gSession.recording.store(false);
            gSession.stopRecordingRequested.store(false);
            PSCAM_LOG("recording finished: %lld frames",
                      static_cast<long long>(gSession.recordedFrames.load()));
        }
    }

    if (encoderOpen) {
        encoder.finish(env);
        if (outputFd >= 0) {
            ::close(outputFd);
        }
        gSession.recording.store(false);
    }
    {
        std::lock_guard<std::mutex> lock(gSession.mutex);
        gSession.backend.stop();
        gSession.backend.close();
    }
    gSession.running.store(false);
    gVm->DetachCurrentThread();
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

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeConnectCamera(JNIEnv*, jobject,
                                                                              jint mode) {
    std::lock_guard<std::mutex> lock(gSession.mutex);
    if (gSession.running.load()) {
        return -1;
    }
    const pscam::IspGeometry& geometry = pscam::geometryForMode(mode);
    std::string error;
    gSession.backend.close();
    bool configured = false;
    for (int index = 0; index < 64; ++index) {
        const std::string candidate = "/dev/video" + std::to_string(index);
        if (!gSession.backend.open(candidate, &error)) {
            continue;
        }
        if (!gSession.backend.configure(geometry.rowPx, geometry.rows,
                                        geometry.fps, &error)) {
            gSession.backend.close();
            continue;
        }
        gSession.devicePath = candidate;
        configured = true;
        break;
    }
    if (!configured) {
        gSession.lastError = error;
        PSCAM_LOG("no usable V4L2 capture device: %s", error.c_str());
        return -2;
    }
    if (!gSession.backend.start(&error)) {
        gSession.lastError = error;
        gSession.backend.close();
        return -3;
    }
    pscam::V4L2Frame probe;
    if (!gSession.backend.nextFrame(&probe, &error)) {
        gSession.lastError = error;
        gSession.backend.stop();
        gSession.backend.close();
        return -4;
    }
    gSession.geometry = geometry;
    gSession.mode = mode;
    gSession.lastError.clear();
    gSession.previewFrames.store(0);
    gSession.recordedFrames.store(0);
    gSession.firstFrameUs.store(0);
    gSession.lastFrameUs.store(0);
    gSession.disconnectRequested.store(false);
    gSession.stopRecordingRequested.store(false);
    gSession.recording.store(false);
    gSession.running.store(true);
    gSession.thread = std::thread(captureThreadMain);
    gSession.thread.detach();
    PSCAM_LOG("camera connected: %s mode=%d", gSession.devicePath.c_str(), mode);
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeDisconnectCamera(JNIEnv*, jobject) {
    gSession.disconnectRequested.store(true);
    for (int attempt = 0; attempt < 200 && gSession.running.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    gSession.lastError.clear();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeStartRecording(JNIEnv* env,
                                                                               jobject,
                                                                               jstring jPath) {
    if (!gSession.running.load()) {
        return -1;
    }
    gSession.outputPath = readJString(env, jPath);
    gSession.recordedFrames.store(0);
    gSession.stopRecordingRequested.store(false);
    gSession.recording.store(true);
    PSCAM_LOG("recording requested: %s", gSession.outputPath.c_str());
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeStopRecording(JNIEnv*, jobject) {
    gSession.stopRecordingRequested.store(true);
    PSCAM_LOG("recording stop requested");
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeGetStatus(JNIEnv* env, jobject) {
    const bool running = gSession.running.load();
    const bool recording = gSession.recording.load();
    const char* state = !gSession.lastError.empty()
                            ? "error"
                            : (running ? "connected" : "disconnected");
    const int64_t elapsedUs =
        recording ? gSession.recordedFrames.load() * 1000000LL /
                        static_cast<int64_t>(gSession.geometry.fps)
                  : 0;
    const std::string format =
        running ? std::to_string(gSession.geometry.eyeW * 2) + "x" +
                      std::to_string(gSession.geometry.eyeH) + "@" +
                      std::to_string(gSession.geometry.fps)
                : std::string();
    const std::string result =
        std::string(state) + "|" + gSession.devicePath + "|" + format + "|" +
        std::to_string(gSession.previewFrames.load()) + "|" +
        std::to_string(gSession.recordedFrames.load()) + "|" +
        (recording ? "1" : "0") + "|" + std::to_string(elapsedUs / 1000) + "|" +
        gSession.outputPath + "|" + gSession.lastError;
    return env->NewStringUTF(result.c_str());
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
        std::lock_guard<std::mutex> lock(gSession.mutex);
        if (!gSession.backend.queryControls(&controls, &error)) {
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
    std::lock_guard<std::mutex> lock(gSession.mutex);
    if (!gSession.backend.setControlValue(static_cast<uint32_t>(id), value, &error)) {
        PSCAM_LOG("setControl %d=%d failed: %s", id, value, error.c_str());
        return -1;
    }
    return 0;
}
