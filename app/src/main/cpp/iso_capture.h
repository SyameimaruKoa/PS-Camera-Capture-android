#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <libusb.h>

#include "ps4_camera.h"

namespace pscam {

struct IsoFrame {
    std::vector<uint8_t> data;
    uint64_t timestampUs = 0;
};

class IsoCapture {
public:
    ~IsoCapture();

    bool start(libusb_context* context, libusb_device_handle* handle,
               const IspGeometry& geometry, uint32_t packetSize, std::string* error);
    bool nextFrame(IsoFrame* frame, std::string* error);
    void stop();
    void onTransfer(libusb_transfer* transfer);
    uint64_t droppedQueueFrames() const { return droppedQueue_.load(); }

private:
    void eventLoop();
    void scanPacket(const uint8_t* data, int length, uint64_t arrivalUs);
    void emitFrame(uint64_t arrivalUs);

    libusb_context* context_ = nullptr;
    libusb_device_handle* handle_ = nullptr;
    uint32_t packetSize_ = 0;
    size_t frameSize_ = 0;
    int packetsPerTransfer_ = 4;
    int transferCount_ = 4;

    std::atomic<bool> running_{false};
    std::thread thread_;
    std::vector<libusb_transfer*> transfers_;
    std::atomic<int> activeTransfers_{0};
    std::atomic<uint64_t> packetErrors_{0};
    std::atomic<uint64_t> droppedQueue_{0};

    enum class FrameState { Discard, First, Inter };
    FrameState state_ = FrameState::Discard;
    uint32_t lastPts_ = 0;
    uint16_t lastFid_ = 0;
    std::vector<uint8_t> frameBuffer_;

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<IsoFrame> frames_;
    std::string lastError_;
};

}  // namespace pscam
