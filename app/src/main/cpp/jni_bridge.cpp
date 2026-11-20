#include <jni.h>

#include <android/log.h>
#include <libusb.h>

#include "ps4_camera.h"
#include "ps4_constants.h"
#include "ps4_firmware.h"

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
