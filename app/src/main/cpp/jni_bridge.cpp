#include <jni.h>

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <libusb.h>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio_pair.h"
#include "iso_capture.h"
#include "media_encoder.h"
#include "ps4_camera.h"
#include "ps4_constants.h"
#include "ps4_firmware.h"
#include "ps4_frame_parser.h"
#include "yuv_convert.h"

namespace {

#define PSCAM_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)

JavaVM* gVm = nullptr;

std::mutex gPreviewMutex;
ANativeWindow* gPreviewWindow = nullptr;
std::atomic<int> gPreviewMode{0};
std::atomic<bool> gPreviewHighRate{false};

struct CaptureSession {
    std::mutex mutex;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> recording{false};
    std::atomic<bool> disconnectRequested{false};
    std::atomic<bool> stopRecordingRequested{false};
    std::atomic<bool> hevcTooSlow{false};
    std::atomic<bool> avcFallbackActive{false};
    pscam::IsoCapture capture;
    libusb_context* context = nullptr;
    libusb_device_handle* handle = nullptr;
    pscam::IspGeometry geometry{};
    std::string lastError;
    std::string outputPath;
    std::atomic<int64_t> previewFrames{0};
    std::atomic<int64_t> droppedCapture{0};
    std::atomic<int64_t> droppedEncode{0};
    std::atomic<int64_t> lastPreviewUs{0};
    std::atomic<int32_t> leftLuma{0};
    std::atomic<int32_t> rightLuma{0};
    std::atomic<int32_t> eyeDifference{0};
    std::atomic<int32_t> audioLevels[4]{};
    std::atomic<int> wbAuto{1};
    std::atomic<int> wbTemp{4600};
    std::atomic<int> powerLine{1};
    std::atomic<int> videoGain{0};
    std::atomic<int> micAuto{1};
    std::atomic<int> micGain{4};
    std::atomic<bool> imagingConfigured{false};
    std::atomic<int64_t> lastArrivalUs{0};
    std::atomic<int64_t> recordedFrames{0};
    std::atomic<int64_t> firstFrameUs{0};
};

CaptureSession gSession;

void renderPreview(const pscam::ParsedFrame& parsed, int sbsWidth, int sbsHeight) {
    std::lock_guard<std::mutex> lock(gPreviewMutex);
    if (gPreviewWindow == nullptr) {
        return;
    }
    const int mode = gPreviewMode.load();
    ANativeWindow_setBuffersGeometry(gPreviewWindow, 640, 200, WINDOW_FORMAT_RGBA_8888);
    ANativeWindow_Buffer buffer{};
    if (ANativeWindow_lock(gPreviewWindow, &buffer, nullptr) != 0) {
        return;
    }
    uint8_t* pixels = static_cast<uint8_t*>(buffer.bits);
    const int outWidth = buffer.width;
    const int outHeight = buffer.height;
    const int outStride = buffer.stride * 4;

    if (mode >= 3 && !parsed.left.empty() && !parsed.right.empty()) {
        static std::vector<uint8_t> leftRgba;
        static std::vector<uint8_t> rightRgba;
        const int sourceWidth = sbsWidth / 2;
        const int sourceHeight = sbsHeight;
        if (leftRgba.size() != static_cast<size_t>(sourceWidth * sourceHeight * 4)) {
            leftRgba.resize(static_cast<size_t>(sourceWidth * sourceHeight * 4));
            rightRgba.resize(static_cast<size_t>(sourceWidth * sourceHeight * 4));
        }
        pscam::yuyvToRgbaScaled(parsed.left.data(), sourceWidth, sourceHeight,
                                 leftRgba.data(), sourceWidth, sourceHeight, sourceWidth * 4);
        pscam::yuyvToRgbaScaled(parsed.right.data(), sourceWidth, sourceHeight,
                                 rightRgba.data(), sourceWidth, sourceHeight, sourceWidth * 4);
        for (int row = 0; row < outHeight; ++row) {
            const int sourceRow = row * sourceHeight / outHeight;
            uint8_t* target = pixels + static_cast<size_t>(row) * outStride;
            for (int column = 0; column < outWidth; ++column) {
                const int sourceColumn = column * sourceWidth / outWidth;
                const size_t offset = static_cast<size_t>(
                    sourceRow * sourceWidth + sourceColumn) * 4u;
                if (mode == 3) {
                    for (int channel = 0; channel < 3; ++channel) {
                        target[column * 4u + channel] = static_cast<uint8_t>(
                            (static_cast<uint16_t>(leftRgba[offset + channel]) +
                             rightRgba[offset + channel]) / 2u);
                    }
                } else {
                    target[column * 4u] = leftRgba[offset];
                    target[column * 4u + 1u] = rightRgba[offset + 1u];
                    target[column * 4u + 2u] = rightRgba[offset + 2u];
                }
                target[column * 4u + 3u] = 255u;
            }
        }
    } else {
        const uint8_t* data = nullptr;
        int width = sbsWidth;
        switch (mode) {
            case 1:
                data = parsed.left.data();
                width = sbsWidth / 2;
                break;
            case 2:
                data = parsed.right.data();
                width = sbsWidth / 2;
                break;
            default:
                data = parsed.sideBySide.data();
                break;
        }
        if (data != nullptr) {
            pscam::yuyvToRgbaScaled(data, width, sbsHeight, pixels,
                                     outWidth, outHeight, outStride);
        }
    }
    ANativeWindow_unlockAndPost(gPreviewWindow);
}

void ensureParentDirectory(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return;
    }
    const std::string directory = path.substr(0, slash);
    std::string current;
    for (char character : directory) {
        current += character;
        if (character == '/' && current.size() > 1) {
            ::mkdir(current.c_str(), 0700);
        }
    }
    if (current.size() > 1) {
        ::mkdir(current.c_str(), 0700);
    }
}

std::string readJString(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    const std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

uint16_t littleEndian16(int value) {
    return static_cast<uint16_t>(value & 0xFFFF);
}

void readImagingFromDevice(libusb_device_handle* handle) {
    if (handle == nullptr) {
        return;
    }
    const pscam::CameraEntities entities =
        pscam::findVideoEntities(libusb_get_device(handle));
    if (entities.processingUnit == 0) {
        return;
    }
    uint8_t wbAuto = 1;
    uint8_t wbTemp[2] = {0xF8, 0x11};
    uint8_t powerLine = 1;
    uint8_t videoGain[2] = {};
    if (pscam::getPuControl(handle, entities.processingUnit, pscam::kPuWbAutoCs,
                            &wbAuto, 1)) {
        gSession.wbAuto.store(wbAuto != 0 ? 1 : 0);
    }
    if (pscam::getPuControl(handle, entities.processingUnit, pscam::kPuWbTempCs,
                            wbTemp, 2)) {
        gSession.wbTemp.store(wbTemp[0] | (wbTemp[1] << 8));
    }
    if (pscam::getPuControl(handle, entities.processingUnit, pscam::kPuPowerLineCs,
                            &powerLine, 1)) {
        gSession.powerLine.store(powerLine <= 2 ? powerLine : 1);
    }
    if (pscam::getPuControl(handle, entities.processingUnit, pscam::kPuGainCs,
                            videoGain, 2)) {
        gSession.videoGain.store(videoGain[0] | (videoGain[1] << 8));
    }
}

void applyUvcImaging(libusb_device_handle* handle) {
    if (handle == nullptr) {
        return;
    }
    const pscam::CameraEntities entities =
        pscam::findVideoEntities(libusb_get_device(handle));
    if (entities.processingUnit == 0) {
        return;
    }
    const uint8_t unit = entities.processingUnit;
    uint8_t wbAuto = static_cast<uint8_t>(gSession.wbAuto.load() != 0 ? 1 : 0);
    pscam::setPuControl(handle, unit, pscam::kPuWbAutoCs, &wbAuto, 1);
    if (wbAuto == 0) {
        const uint16_t temperature = littleEndian16(gSession.wbTemp.load());
        uint8_t data[2] = {static_cast<uint8_t>(temperature),
                           static_cast<uint8_t>(temperature >> 8)};
        pscam::setPuControl(handle, unit, pscam::kPuWbTempCs, data, 2);
    }
    uint8_t powerLine = static_cast<uint8_t>(gSession.powerLine.load());
    pscam::setPuControl(handle, unit, pscam::kPuPowerLineCs, &powerLine, 1);
    const uint16_t gain = littleEndian16(gSession.videoGain.load());
    uint8_t gainData[2] = {static_cast<uint8_t>(gain), static_cast<uint8_t>(gain >> 8)};
    pscam::setPuControl(handle, unit, pscam::kPuGainCs, gainData, 2);
}

libusb_device_handle* findUsbDevice(libusb_context* context, uint16_t vendorId,
                                    uint16_t productId) {
    libusb_device** list = nullptr;
    libusb_device_handle* handle = nullptr;
    const ssize_t count = libusb_get_device_list(context, &list);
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
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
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

void captureThreadMain() {
    ::setpriority(PRIO_PROCESS, 0, -10);
    JNIEnv* env = nullptr;
    if (gVm == nullptr || gVm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        PSCAM_LOG("capture thread failed to attach to JVM");
        gSession.running.store(false);
        return;
    }

    pscam::MediaEncoder encoder;
    bool encoderOpen = false;
    std::vector<int16_t> mainPcm;
    std::vector<int16_t> subPcm;
    int64_t consumedAudioSamples = 0;
    int64_t accumulatedGapUs = 0;
    const pscam::IspGeometry& geometry = gSession.geometry;
    const double inputRate = static_cast<double>(geometry.eyeH) *
                             static_cast<double>(geometry.fps) * 8.0;
    const int width = static_cast<int>(geometry.eyeW) * 2;
    const int height = static_cast<int>(geometry.eyeH);
    constexpr size_t kAacFrameSamples = 1024;

    while (gSession.running.load() && !gSession.disconnectRequested.load()) {
        if (encoderOpen &&
            (!gSession.recording.load() || gSession.stopRecordingRequested.load())) {
            encoder.finish();
            if (encoder.hevcTooSlow()) {
                gSession.hevcTooSlow.store(true);
            }
            encoderOpen = false;
            gSession.recording.store(false);
            gSession.avcFallbackActive.store(false);
            PSCAM_LOG("recording finished: %lld frames",
                      static_cast<long long>(gSession.recordedFrames.load()));
        }

        pscam::IsoFrame frame;
        std::string error;
        if (!gSession.capture.nextFrame(&frame, &error)) {
            if (!error.empty()) {
                std::lock_guard<std::mutex> lock(gSession.mutex);
                gSession.lastError = error;
                break;
            }
            continue;
        }

        const int64_t arrivalUs = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        int64_t missedFrames = 0;
        const int64_t previousArrival = gSession.lastArrivalUs.load();
        if (previousArrival > 0) {
            const int64_t gapUs = arrivalUs - previousArrival;
            const int64_t expectedUs = 1000000LL / static_cast<int64_t>(geometry.fps);
            accumulatedGapUs += gapUs - expectedUs;
            const int64_t thresholdUs = std::max(expectedUs * 3, static_cast<int64_t>(8000));
            if (gapUs > thresholdUs) {
                missedFrames = gapUs / expectedUs - 1;
                gSession.droppedCapture.fetch_add(missedFrames);
            }
        }
        gSession.lastArrivalUs.store(arrivalUs);
        if (gSession.firstFrameUs.load() == 0) {
            gSession.firstFrameUs.store(arrivalUs);
        }
        gSession.previewFrames.fetch_add(1);

        pscam::ParsedFrame parsed;
        if (!pscam::parseFrame(frame.data.data(), frame.data.size(), geometry, true, &parsed,
                               gSession.wbAuto.load() != 0)) {
            continue;
        }

        {
            int64_t leftSum = 0;
            int64_t rightSum = 0;
            size_t samples = 0;
            for (size_t index = 0; index < parsed.left.size(); index += 256) {
                leftSum += parsed.left[index];
                rightSum += parsed.right[index];
                ++samples;
            }
            const int leftAvg = samples > 0 ? static_cast<int>(leftSum / samples) : 0;
            const int rightAvg = samples > 0 ? static_cast<int>(rightSum / samples) : 0;
            gSession.leftLuma.store(leftAvg);
            gSession.rightLuma.store(rightAvg);
            gSession.eyeDifference.store(std::abs(leftAvg - rightAvg));
        }
        {
            int64_t audioSquares[4] = {};
            const size_t audioRows = geometry.eyeH;
            for (size_t row = 0; row < audioRows; ++row) {
                for (size_t channel = 0; channel < 4u; ++channel) {
                    for (size_t sample = 0; sample < 8u; ++sample) {
                        const size_t offset = row * 64u + channel * 16u + sample * 2u;
                        if (offset + 1u >= parsed.audio.size()) {
                            continue;
                        }
                        const int16_t value = static_cast<int16_t>(
                            parsed.audio[offset] | (parsed.audio[offset + 1u] << 8u));
                        audioSquares[channel] += static_cast<int64_t>(value) * value;
                    }
                }
            }
            for (int channel = 0; channel < 4; ++channel) {
                const double rms = std::sqrt(
                    static_cast<double>(audioSquares[channel]) /
                    static_cast<double>(audioRows * 8u));
                gSession.audioLevels[channel].store(
                    static_cast<int32_t>(std::min(32767.0, rms)));
            }
        }

        const bool wantRecording = gSession.recording.load() &&
                                   !gSession.stopRecordingRequested.load();
        if (wantRecording) {
            if (!encoderOpen) {
                std::string path;
                {
                    std::lock_guard<std::mutex> lock(gSession.mutex);
                    path = gSession.outputPath;
                }
                const bool forceAvc = gSession.hevcTooSlow.load();
                if (!encoder.open(env, path, width, height,
                                  static_cast<int>(geometry.fps), forceAvc, &error)) {
                    const std::string message = error.empty() ? "encoder open failed" : error;
                    {
                        std::lock_guard<std::mutex> lock(gSession.mutex);
                        gSession.lastError = message;
                    }
                    PSCAM_LOG("encoder open failed: %s", message.c_str());
                    gSession.recording.store(false);
                    continue;
                }
                encoderOpen = true;
                gSession.avcFallbackActive.store(encoder.codec() == pscam::VideoCodec::Avc);
                consumedAudioSamples = 0;
                accumulatedGapUs = 0;
                mainPcm.clear();
                subPcm.clear();
                gSession.recordedFrames.store(0);
                PSCAM_LOG("recording started: %s", path.c_str());
            }
            const int64_t videoIndex = gSession.recordedFrames.fetch_add(1);
            const int64_t videoPtsUs =
                videoIndex * 1000000LL / static_cast<int64_t>(geometry.fps) + accumulatedGapUs;
            encoder.encodeVideo(parsed.sideBySide.data(), videoPtsUs);

            pscam::StereoPair pair;
            if (pscam::buildStereoPairs(parsed.audio.data(), geometry.eyeH,
                                        inputRate, &pair)) {
                mainPcm.insert(mainPcm.end(), pair.main.begin(), pair.main.end());
                subPcm.insert(subPcm.end(), pair.sub.begin(), pair.sub.end());
                const int64_t expectedUs = 1000000LL / static_cast<int64_t>(geometry.fps);
                const int64_t videoTimeUs = videoIndex * expectedUs + accumulatedGapUs;
                const int64_t audioTimeUs = consumedAudioSamples * 1000000LL / 48000LL;
                const int64_t lagUs = videoTimeUs - audioTimeUs;
                if (lagUs > 0) {
                    const size_t missingSamples = static_cast<size_t>(
                        lagUs * 48000LL / 1000000LL);
                    mainPcm.insert(mainPcm.end(), missingSamples * 2u, 0);
                    subPcm.insert(subPcm.end(), missingSamples * 2u, 0);
                }
                while (mainPcm.size() >= kAacFrameSamples * 2u &&
                       subPcm.size() >= kAacFrameSamples * 2u) {
                    const int64_t audioPtsUs =
                        consumedAudioSamples * 1000000LL / 48000LL;
                    encoder.encodeAudio(true, mainPcm.data(), kAacFrameSamples, audioPtsUs);
                    encoder.encodeAudio(false, subPcm.data(), kAacFrameSamples, audioPtsUs);
                    mainPcm.erase(mainPcm.begin(), mainPcm.begin() + kAacFrameSamples * 2u);
                    subPcm.erase(subPcm.begin(), subPcm.begin() + kAacFrameSamples * 2u);
                    consumedAudioSamples += static_cast<int64_t>(kAacFrameSamples);
                }
            }
        }

        const int64_t minInterval = gPreviewHighRate.load() &&
                                            !gSession.recording.load()
                                        ? 0
                                        : 1000000LL / 30;
        const int64_t lastPreview = gSession.lastPreviewUs.load();
        if (arrivalUs - lastPreview >= minInterval) {
            renderPreview(parsed, width, height);
            gSession.lastPreviewUs.store(arrivalUs);
        }
    }

    if (encoderOpen) {
        encoder.finish();
        if (encoder.hevcTooSlow()) {
            gSession.hevcTooSlow.store(true);
        }
    }
    gSession.capture.stop();
    if (gSession.handle != nullptr) {
        libusb_close(gSession.handle);
        gSession.handle = nullptr;
    }
    if (gSession.context != nullptr) {
        libusb_exit(gSession.context);
        gSession.context = nullptr;
    }
    gSession.running.store(false);
    gVm->DetachCurrentThread();
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeUploadFirmware(
        JNIEnv* env, jobject, jstring jPath) {
    const std::string path = readJString(env, jPath);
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
    libusb_device_handle* handle =
        findUsbDevice(context, pscam::kVendorOmniVision, pscam::kPidUsbBoot);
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
    libusb_context* context = nullptr;
    if (libusb_init(&context) != LIBUSB_SUCCESS) {
        gSession.lastError = "libusb_init failed";
        return -2;
    }
    libusb_device_handle* handle = nullptr;
    if (!pscam::openRunningDevice(context, &handle, &error)) {
        gSession.lastError = error;
        libusb_exit(context);
        return -3;
    }
    uint32_t packetSize = 0;
    const bool micAuto = gSession.micAuto.load() != 0;
    const uint8_t micGain = static_cast<uint8_t>(gSession.micGain.load());
    if (!pscam::configureVideo(handle, geometry, &packetSize, micAuto, micGain, &error)) {
        gSession.lastError = error;
        libusb_close(handle);
        libusb_exit(context);
        return -4;
    }
    gSession.context = context;
    gSession.handle = handle;
    if (!gSession.imagingConfigured.load()) {
        readImagingFromDevice(handle);
    }
    applyUvcImaging(handle);
    gSession.geometry = geometry;
    if (!gSession.capture.start(context, handle, geometry, packetSize, &error)) {
        gSession.lastError = error;
        libusb_close(handle);
        libusb_exit(context);
        gSession.handle = nullptr;
        gSession.context = nullptr;
        return -5;
    }
    gSession.lastError.clear();
    gSession.previewFrames.store(0);
    gSession.droppedCapture.store(0);
    gSession.droppedEncode.store(0);
    gSession.lastPreviewUs.store(0);
    gSession.lastArrivalUs.store(0);
    gSession.recordedFrames.store(0);
    gSession.firstFrameUs.store(0);
    gSession.disconnectRequested.store(false);
    gSession.stopRecordingRequested.store(false);
    gSession.recording.store(false);
    gSession.avcFallbackActive.store(false);
    gSession.running.store(true);
    gSession.thread = std::thread(captureThreadMain);
    gSession.thread.detach();
    PSCAM_LOG("camera connected: mode=%d packet=%u", mode, packetSize);
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeDisconnectCamera(JNIEnv*, jobject) {
    gSession.disconnectRequested.store(true);
    for (int attempt = 0; attempt < 400 && gSession.running.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    {
        std::lock_guard<std::mutex> lock(gSession.mutex);
        gSession.lastError.clear();
    }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeStartRecording(JNIEnv* env,
                                                                              jobject,
                                                                              jstring jPath) {
    std::lock_guard<std::mutex> lock(gSession.mutex);
    if (!gSession.running.load()) {
        return -1;
    }
    gSession.outputPath = readJString(env, jPath);
    ensureParentDirectory(gSession.outputPath);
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
    std::lock_guard<std::mutex> lock(gSession.mutex);
    const bool running = gSession.running.load();
    const bool recording = gSession.recording.load();
    const char* state = running ? "connected" : "disconnected";
    const int64_t elapsedUs =
        recording ? gSession.recordedFrames.load() * 1000000LL /
                        static_cast<int64_t>(gSession.geometry.fps)
                  : 0;
    const std::string format =
        running ? std::to_string(gSession.geometry.eyeW * 2) + "x" +
                      std::to_string(gSession.geometry.eyeH) + "@" +
                      std::to_string(gSession.geometry.fps)
                 : std::string();
    std::string result =
        std::string(state) + "|" + (running ? "libusb" : "") + "|" + format + "|" +
        std::to_string(gSession.previewFrames.load()) + "|" +
        std::to_string(gSession.recordedFrames.load()) + "|" +
        (recording ? "1" : "0") + "|" + std::to_string(elapsedUs / 1000) + "|" +
        gSession.outputPath + "|" + std::to_string(gSession.droppedCapture.load()) + "|" +
        std::to_string(gSession.droppedEncode.load()) + "|" +
        std::to_string(gSession.leftLuma.load()) + "|" +
        std::to_string(gSession.rightLuma.load()) + "|" +
        std::to_string(gSession.eyeDifference.load());
    for (int channel = 0; channel < 4; ++channel) {
        result += "|" + std::to_string(gSession.audioLevels[channel].load());
    }
    result += "|" + gSession.lastError;
    return env->NewStringUTF(result.c_str());
}

namespace {

struct CpuSnapshot {
    int64_t processTicks = 0;
    int64_t totalTicks = 0;
    int64_t idleTicks = 0;
};

CpuSnapshot gLastCpuSnapshot;
bool gHasCpuSnapshot = false;
std::mutex gLoadMutex;

bool readCpuSnapshot(CpuSnapshot* snapshot) {
    FILE* file = std::fopen("/proc/self/stat", "r");
    if (file == nullptr) {
        return false;
    }
    char line[2048];
    const bool read = std::fgets(line, sizeof(line), file) != nullptr;
    std::fclose(file);
    if (!read) {
        return false;
    }
    char* separator = std::strrchr(line, ')');
    if (separator == nullptr) {
        return false;
    }
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    if (std::sscanf(separator + 2,
                    "%*c %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %llu %llu",
                    &utime, &stime) != 2) {
        return false;
    }
    snapshot->processTicks = static_cast<int64_t>(utime + stime);

    file = std::fopen("/proc/stat", "r");
    if (file == nullptr) {
        return false;
    }
    unsigned long long user = 0;
    unsigned long long nice = 0;
    unsigned long long system = 0;
    unsigned long long idle = 0;
    unsigned long long iowait = 0;
    unsigned long long irq = 0;
    unsigned long long softirq = 0;
    unsigned long long steal = 0;
    const int fields = std::fscanf(file, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                                   &user, &nice, &system, &idle, &iowait, &irq,
                                   &softirq, &steal);
    std::fclose(file);
    if (fields != 8) {
        return false;
    }
    snapshot->idleTicks = static_cast<int64_t>(idle + iowait);
    snapshot->totalTicks = static_cast<int64_t>(
        user + nice + system + idle + iowait + irq + softirq + steal);
    return true;
}

int64_t readRssKb() {
    FILE* file = std::fopen("/proc/self/status", "r");
    if (file == nullptr) {
        return -1;
    }
    int64_t result = -1;
    char line[256];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            long long value = 0;
            if (std::sscanf(line + 6, "%lld", &value) == 1) {
                result = static_cast<int64_t>(value);
            }
            break;
        }
    }
    std::fclose(file);
    return result;
}

double readMemoryUsedPct() {
    FILE* file = std::fopen("/proc/meminfo", "r");
    if (file == nullptr) {
        return -1.0;
    }
    long long total = 0;
    long long available = 0;
    char line[256];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (std::sscanf(line, "MemTotal: %lld kB", &total) != 1) {
            std::sscanf(line, "MemAvailable: %lld kB", &available);
        }
    }
    std::fclose(file);
    if (total <= 0 || available < 0) {
        return -1.0;
    }
    return 100.0 * static_cast<double>(total - available) / static_cast<double>(total);
}

double readTemperatureC() {
    for (int zone = 0; zone < 20; ++zone) {
        char path[80];
        std::snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", zone);
        FILE* file = std::fopen(path, "r");
        if (file == nullptr) {
            continue;
        }
        int millidegrees = 0;
        const int fields = std::fscanf(file, "%d", &millidegrees);
        std::fclose(file);
        if (fields == 1 && millidegrees > 0) {
            return static_cast<double>(millidegrees) / 1000.0;
        }
    }
    return -1.0;
}

double readGpuBusyPct() {
    FILE* file = std::fopen("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", "r");
    if (file == nullptr) {
        return -1.0;
    }
    double percent = -1.0;
    const int fields = std::fscanf(file, "%lf", &percent);
    std::fclose(file);
    return fields == 1 ? percent : -1.0;
}

int64_t readGpuClockMhz() {
    FILE* file = std::fopen("/sys/class/kgsl/kgsl-3d0/clock_mhz", "r");
    if (file == nullptr) {
        return -1;
    }
    long long value = -1;
    const int fields = std::fscanf(file, "%lld", &value);
    std::fclose(file);
    return fields == 1 ? static_cast<int64_t>(value) : -1;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeGetLoad(JNIEnv* env, jobject) {
    std::lock_guard<std::mutex> lock(gLoadMutex);
    CpuSnapshot current;
    const bool available = readCpuSnapshot(&current);
    double cpuPct = 0.0;
    double processPct = 0.0;
    if (available && gHasCpuSnapshot) {
        const int64_t total = current.totalTicks - gLastCpuSnapshot.totalTicks;
        const int64_t idle = current.idleTicks - gLastCpuSnapshot.idleTicks;
        const int64_t process = current.processTicks - gLastCpuSnapshot.processTicks;
        if (total > 0) {
            cpuPct = 100.0 * static_cast<double>(total - idle) / static_cast<double>(total);
            processPct = 100.0 * static_cast<double>(process) / static_cast<double>(total);
        }
    }
    if (available) {
        gLastCpuSnapshot = current;
    }
    gHasCpuSnapshot = available;

    char result[192];
    std::snprintf(result, sizeof(result), "%.1f|%.1f|%lld|%.1f|%.1f|%.1f|%lld",
                  cpuPct, processPct, static_cast<long long>(readRssKb()),
                  readMemoryUsedPct(), readTemperatureC(), readGpuBusyPct(),
                  static_cast<long long>(readGpuClockMhz()));
    return env->NewStringUTF(result);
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

extern "C" JNIEXPORT void JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeSetPreviewMode(
        JNIEnv*, jobject, jint mode, jboolean highRate) {
    gPreviewMode.store(static_cast<int>(mode));
    gPreviewHighRate.store(highRate == JNI_TRUE);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeGetImaging(JNIEnv* env, jobject) {
    const std::string value =
        std::to_string(gSession.wbAuto.load()) + "|" +
        std::to_string(gSession.wbTemp.load()) + "|" +
        std::to_string(gSession.powerLine.load()) + "|" +
        std::to_string(gSession.videoGain.load()) + "|" +
        std::to_string(gSession.micAuto.load()) + "|" +
        std::to_string(gSession.micGain.load());
    return env->NewStringUTF(value.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_syameimarukoa_pscam_1recorder_RootCaptureService_nativeSetImaging(
        JNIEnv*, jobject, jint wbAuto, jint wbTemp, jint powerLine,
        jint videoGain, jint micAuto, jint micGain) {
    gSession.wbAuto.store(wbAuto == 0 ? 0 : 1);
    gSession.wbTemp.store(std::clamp<int>(wbTemp, 2800, 6500));
    gSession.powerLine.store(std::clamp<int>(powerLine, 0, 2));
    gSession.videoGain.store(std::clamp<int>(videoGain, 0, 8));
    gSession.micAuto.store(micAuto == 0 ? 0 : 1);
    gSession.micGain.store(std::clamp<int>(micGain, 0, 7));
    gSession.imagingConfigured.store(true);
    if (gSession.handle != nullptr && !gSession.recording.load()) {
        applyUvcImaging(gSession.handle);
    }
    return 0;
}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    gVm = vm;
    return JNI_VERSION_1_6;
}
