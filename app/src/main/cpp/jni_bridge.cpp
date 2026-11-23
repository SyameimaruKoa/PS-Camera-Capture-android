#include <jni.h>

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <libusb.h>

#include "audio_pair.h"
#include "media_encoder.h"
#include "ps4_ak5703.h"
#include "ps4_camera.h"
#include "ps4_constants.h"
#include "ps4_firmware.h"
#include "ps4_frame_parser.h"
#include "v4l2_backend.h"
#include "yuv_convert.h"

#include <fcntl.h>
#include <linux/videodev2.h>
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
std::atomic<int> gPreviewMode{0};
std::atomic<bool> gPreviewHighRate{false};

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
    std::atomic<int64_t> droppedCapture{0};
    std::atomic<int64_t> droppedEncode{0};
    std::atomic<int64_t> lastPreviewUs{0};
    std::atomic<int32_t> exposureUs{1000};
    std::atomic<bool> agcEnabled{true};
    std::atomic<int32_t> eyeDifference{0};
    std::atomic<int32_t> leftLuma{0};
    std::atomic<int32_t> rightLuma{0};
    std::atomic<bool> syncLeft{false};
    std::atomic<int32_t> audioLevels[4]{};
    std::atomic<int64_t> lastArrivalUs{0};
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
            ::mkdir(current.c_str(), 0777);
        }
    }
    if (current.size() > 1) {
        ::mkdir(current.c_str(), 0777);
    }
}

bool syncCameraExposure(bool autoMode) {
    libusb_context* context = nullptr;
    if (libusb_init(&context) != LIBUSB_SUCCESS) {
        PSCAM_LOG("sync: libusb_init failed");
        return false;
    }
    libusb_device_handle* handle =
        findUsbDevice(context, pscam::kVendorOmniVision, pscam::kPidPs4CameraFinal);
    if (handle == nullptr) {
        PSCAM_LOG("sync: running camera not found");
        libusb_exit(context);
        return false;
    }
    const bool result = pscam::syncAutoExposure(handle, autoMode);
    PSCAM_LOG("syncCameraExposure auto=%d result=%d", autoMode ? 1 : 0, result ? 1 : 0);
    libusb_close(handle);
    libusb_exit(context);
    return result;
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
    int consecutiveCorrections = 0;
    int previousDirection = 0;
    int settleFrames = 0;
    int64_t previousProcessUs = 0;
    constexpr size_t kAacFrameSamples = 1024;
    const pscam::IspGeometry& geometry = gSession.geometry;
    const double inputRate = static_cast<double>(geometry.eyeH) *
                             static_cast<double>(geometry.fps) * 8.0;
    const int width = static_cast<int>(geometry.eyeW) * 2;
    const int height = static_cast<int>(geometry.eyeH);

    while (gSession.running.load() && !gSession.disconnectRequested.load()) {
        const auto frameStart = std::chrono::steady_clock::now();
        pscam::V4L2Frame frame;
        std::string error;
        if (!gSession.backend.nextFrame(&frame, &error)) {
            {
                std::lock_guard<std::mutex> lock(gSession.mutex);
                gSession.lastError = "カメラとの通信が切断されました: " + error;
            }
            PSCAM_LOG("V4L2 nextFrame failed: %s", error.c_str());
            break;
        }
        const auto processStart = std::chrono::steady_clock::now();
        const int64_t arrivalUs = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                frameStart.time_since_epoch()).count());
        const int64_t previousArrival = gSession.lastArrivalUs.load();
        if (previousArrival > 0) {
            const int64_t gapUs = arrivalUs - previousArrival;
            const int64_t expectedUs = 1000000LL / static_cast<int64_t>(geometry.fps);
            const int64_t thresholdUs =
                std::max(expectedUs * 3, static_cast<int64_t>(8000));
            if (gapUs > thresholdUs) {
                const int64_t missed = gapUs / expectedUs - 1;
                accumulatedGapUs += gapUs - expectedUs;
                if (previousProcessUs > expectedUs / 2) {
                    gSession.droppedEncode.fetch_add(missed);
                } else {
                    gSession.droppedCapture.fetch_add(missed);
                }
            }
        }
        gSession.lastArrivalUs.store(arrivalUs);
        gSession.lastFrameUs.store(static_cast<int64_t>(frame.timestampUs));
        if (gSession.firstFrameUs.load() == 0) {
            gSession.firstFrameUs.store(static_cast<int64_t>(frame.timestampUs));
        }
        gSession.previewFrames.fetch_add(1);

        pscam::ParsedFrame parsed;
        if (!pscam::parseFrame(frame.data.data(), frame.data.size(), geometry, true, &parsed)) {
            continue;
        }
        {
            int64_t leftSum = 0;
            int64_t rightSum = 0;
            int64_t leftSquareSum = 0;
            int64_t rightSquareSum = 0;
            size_t samples = 0;
            for (size_t index = 0; index < parsed.left.size(); index += 256) {
                const int leftValue = parsed.left[index];
                const int rightValue = parsed.right[index];
                leftSum += leftValue;
                rightSum += rightValue;
                leftSquareSum += static_cast<int64_t>(leftValue) * leftValue;
                rightSquareSum += static_cast<int64_t>(rightValue) * rightValue;
                ++samples;
            }
            int64_t audioSquares[4] = {};
            const size_t audioRows = geometry.eyeH;
            for (size_t row = 0; row < audioRows; ++row) {
                for (size_t channel = 0; channel < 4u; ++channel) {
                    for (size_t sample = 0; sample < 8u; ++sample) {
                        const size_t offset = row * 64u + channel * 16u + sample * 2u;
                        if (offset + 1u >= parsed.audio.size()) continue;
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

            const int leftAvg = samples > 0 ? static_cast<int>(leftSum / samples) : 0;
            const int rightAvg = samples > 0 ? static_cast<int>(rightSum / samples) : 0;
            const int leftVariance = samples > 0
                ? static_cast<int>(leftSquareSum / samples) - leftAvg * leftAvg : 0;
            const int rightVariance = samples > 0
                ? static_cast<int>(rightSquareSum / samples) - rightAvg * rightAvg : 0;
            const int difference = std::abs(leftAvg - rightAvg);
            const bool rightOccluded = rightAvg < 10 ||
                                       rightVariance > leftVariance * 3 + 300;
            gSession.syncLeft.store(rightOccluded);
            gSession.leftLuma.store(leftAvg);
            gSession.rightLuma.store(rightAvg);
            gSession.eyeDifference.store(difference);
            int average = (leftAvg + rightAvg) / 2;
            if (rightOccluded) {
                average = leftAvg;
            } else {
                const int dark = std::min(leftAvg, rightAvg);
                average = (average * 2 + dark) / 3;
            }

            const int bright = std::max(leftAvg, rightAvg);
            const int dark = std::min(leftAvg, rightAvg);
            const int exposure = gSession.exposureUs.load();
            int direction = 0;
            bool immediate = false;

            if (!rightOccluded && bright > 245) {
                direction = 1;
                immediate = true;
            } else if (!rightOccluded && dark < 16) {
                direction = -1;
                immediate = true;
            } else if (average < 65) {
                direction = -1;
            } else if (average > 85) {
                direction = 1;
            }

            bool apply = false;
            if (direction != 0 && settleFrames == 0) {
                if (immediate) {
                    apply = true;
                } else if (direction == previousDirection) {
                    ++consecutiveCorrections;
                    apply = consecutiveCorrections >= 2;
                } else {
                    consecutiveCorrections = 1;
                    previousDirection = direction;
                }
            } else if (direction == 0) {
                consecutiveCorrections = 0;
                previousDirection = 0;
            }
            if (apply && gSession.agcEnabled.load()) {
                int nextExposure = exposure;
                if (immediate) {
                    nextExposure = direction > 0 ? exposure * 3 / 4
                                                 : exposure * 3 / 2;
                } else {
                    const double factor = std::sqrt(75.0 / std::max(average, 1));
                    const double clamped = std::min(1.5, std::max(0.5, factor));
                    nextExposure = static_cast<int>(
                        std::lround(static_cast<double>(exposure) * clamped));
                }
                nextExposure = std::min(5000, std::max(1, nextExposure));
                if (std::abs(nextExposure - exposure) * 100 >= exposure * 2) {
                    std::string syncError;
                    std::lock_guard<std::mutex> lock(gSession.mutex);
                    gSession.backend.setControlValue(V4L2_CID_EXPOSURE_AUTO,
                                                     V4L2_EXPOSURE_MANUAL, &syncError);
                    gSession.backend.setControlValue(V4L2_CID_EXPOSURE_ABSOLUTE,
                                                      nextExposure, &syncError);
                    gSession.exposureUs.store(nextExposure);
                }
                settleFrames = 4;
            }
            if (settleFrames > 0) {
                --settleFrames;
            }
        }
        const bool wantRecording = gSession.recording.load() &&
                                   !gSession.stopRecordingRequested.load();
        if (wantRecording) {
            if (!encoderOpen) {
                if (!encoder.open(env, gSession.outputPath, width, height,
                                  static_cast<int>(geometry.fps), &error)) {
                    const std::string message =
                        error.empty() ? "cannot open output file" : error;
                    {
                        std::lock_guard<std::mutex> lock(gSession.mutex);
                        gSession.lastError = message;
                    }
                    PSCAM_LOG("encoder open failed: %s", message.c_str());
                    gSession.recording.store(false);
                    continue;
                }
                encoderOpen = true;
                consumedAudioSamples = 0;
                accumulatedGapUs = 0;
                mainPcm.clear();
                subPcm.clear();
                gSession.recordedFrames.store(0);
                PSCAM_LOG("recording started: %s", gSession.outputPath.c_str());
            }
            const int64_t videoIndex = gSession.recordedFrames.fetch_add(1);
            const int64_t videoPtsUs =
                videoIndex * 1000000LL / static_cast<int64_t>(geometry.fps) +
                accumulatedGapUs;
            encoder.encodeVideo(parsed.sideBySide.data(), parsed.sideBySide.size(), videoPtsUs);

            pscam::StereoPair pair;
            if (pscam::buildStereoPairs(parsed.audio.data(), geometry.eyeH,
                                        inputRate, &pair)) {
                mainPcm.insert(mainPcm.end(), pair.main.begin(), pair.main.end());
                subPcm.insert(subPcm.end(), pair.sub.begin(), pair.sub.end());
                while (mainPcm.size() >= kAacFrameSamples * 2u) {
                    const int64_t ptsUs =
                        consumedAudioSamples * 1000000LL / 48000LL + accumulatedGapUs;
                    encoder.encodeAudio(true, mainPcm.data(), kAacFrameSamples, ptsUs);
                    encoder.encodeAudio(false, subPcm.data(), kAacFrameSamples, ptsUs);
                    mainPcm.erase(mainPcm.begin(), mainPcm.begin() + kAacFrameSamples * 2u);
                    subPcm.erase(subPcm.begin(), subPcm.begin() + kAacFrameSamples * 2u);
                    consumedAudioSamples += static_cast<int64_t>(kAacFrameSamples);
                }
            }
        } else if (encoderOpen) {
            encoder.finish(env);
            encoderOpen = false;
            gSession.recording.store(false);
            gSession.stopRecordingRequested.store(false);
            PSCAM_LOG("recording finished: %lld frames",
                      static_cast<long long>(gSession.recordedFrames.load()));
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
        previousProcessUs = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - processStart).count());
    }

    if (encoderOpen) {
        encoder.finish(env);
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
    gSession.backend.close();
    libusb_context* audioContext = gContext;
    bool ownsAudioContext = false;
    if (audioContext == nullptr &&
        libusb_init(&audioContext) == LIBUSB_SUCCESS) {
        ownsAudioContext = true;
    }
    libusb_device_handle* audioHandle = nullptr;
    std::string audioError;
    if (audioContext != nullptr &&
        pscam::openRunningDevice(audioContext, &audioHandle, &audioError)) {
        const bool audioReady = pscam::ak5703BringUp(audioHandle);
        libusb_close(audioHandle);
        PSCAM_LOG("AK5703 bring-up=%d", audioReady ? 1 : 0);
    } else {
        PSCAM_LOG("AK5703 open failed: %s", audioError.c_str());
    }
    if (ownsAudioContext) {
        libusb_exit(audioContext);
    }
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
    const bool exposureSynced = syncCameraExposure(false);
    PSCAM_LOG("synced auto exposure across camera terminals=%d", exposureSynced ? 1 : 0);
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
    gSession.droppedCapture.store(0);
    gSession.droppedEncode.store(0);
    gSession.lastPreviewUs.store(0);
    gSession.lastArrivalUs.store(0);
    gSession.agcEnabled.store(true);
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
    const std::string result =
        std::string(state) + "|" + gSession.devicePath + "|" + format + "|" +
        std::to_string(gSession.previewFrames.load()) + "|" +
        std::to_string(gSession.recordedFrames.load()) + "|" +
        (recording ? "1" : "0") + "|" + std::to_string(elapsedUs / 1000) + "|" +
        gSession.outputPath + "|" + std::to_string(gSession.droppedCapture.load()) + "|" +
        std::to_string(gSession.droppedEncode.load()) + "|" +
        std::to_string(gSession.exposureUs.load()) + "|" +
        std::to_string(gSession.eyeDifference.load()) + "|" +
        (gSession.syncLeft.load() ? "1" : "0") + "|" +
        std::to_string(gSession.leftLuma.load()) + "|" +
        std::to_string(gSession.rightLuma.load()) + "|" +
        std::to_string(gSession.audioLevels[0].load()) + "|" +
        std::to_string(gSession.audioLevels[1].load()) + "|" +
        std::to_string(gSession.audioLevels[2].load()) + "|" +
        std::to_string(gSession.audioLevels[3].load()) + "|" + gSession.lastError + "|" +
        (gSession.agcEnabled.load() ? "1" : "0");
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
    PSCAM_LOG("preview mode=%d highRate=%d", mode, highRate == JNI_TRUE ? 1 : 0);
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
    const bool exposureMode = static_cast<uint32_t>(id) == V4L2_CID_EXPOSURE_AUTO;
    const bool v4l2Applied =
        gSession.backend.setControlValue(static_cast<uint32_t>(id), value, &error);
    if (exposureMode) {
        gSession.agcEnabled.store(value == V4L2_EXPOSURE_MANUAL);
    }
    if (!v4l2Applied && exposureMode) {
        libusb_device_handle* handle = gHandle;
        bool ownsHandle = false;
        libusb_context* context = nullptr;
        if (handle == nullptr && libusb_init(&context) == LIBUSB_SUCCESS) {
            std::string openError;
            ownsHandle = pscam::openRunningDevice(context, &handle, &openError);
            if (!ownsHandle) {
                handle = nullptr;
            }
        }
        if (handle != nullptr) {
            const bool xuApplied =
                pscam::setAutoExposureMode(handle, static_cast<uint8_t>(value));
            PSCAM_LOG("set AE mode via XU value=%d result=%d handle=%s",
                      value, xuApplied ? 1 : 0, ownsHandle ? "new" : "shared");
            if (ownsHandle) {
                libusb_close(handle);
            }
            if (xuApplied) {
                return 0;
            }
        }
        if (context != nullptr) {
            libusb_exit(context);
        }
    }
    if (!v4l2Applied) {
        PSCAM_LOG("setControl %d=%d failed: %s", id, value, error.c_str());
        return -1;
    }
    if (static_cast<uint32_t>(id) == V4L2_CID_EXPOSURE_ABSOLUTE) {
        gSession.exposureUs.store(value);
    }
    return 0;
}
