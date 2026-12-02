#include "iso_capture.h"

#include "ps4_constants.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include <android/log.h>

namespace pscam {

namespace {

#define PSCAM_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)

constexpr uint8_t kUvcHeaderLength = 12;
constexpr uint8_t kUvcStreamError = 1u << 6;
constexpr uint8_t kUvcStreamPts = 1u << 2;
constexpr uint8_t kUvcStreamEof = 1u << 1;
constexpr uint8_t kUvcStreamFid = 1u << 0;

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

uint64_t nowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void LIBUSB_CALL transferCallback(libusb_transfer* transfer) {
    static_cast<IsoCapture*>(transfer->user_data)->onTransfer(transfer);
}

}  // namespace

IsoCapture::~IsoCapture() {
    stop();
}

bool IsoCapture::start(libusb_context* context, libusb_device_handle* handle,
                       const IspGeometry& geometry, uint32_t packetSize, std::string* error) {
    stop();
    if (context == nullptr || handle == nullptr || packetSize == 0) {
        if (error != nullptr) {
            *error = "invalid iso capture arguments";
        }
        return false;
    }
    context_ = context;
    handle_ = handle;
    packetSize_ = packetSize;
    frameSize_ = frameBytes(geometry);
    state_ = FrameState::Discard;
    lastPts_ = 0;
    lastFid_ = 0;
    droppedQueue_.store(0);
    frameBuffer_.clear();
    frameBuffer_.reserve(frameSize_);

    const size_t bufferSize = static_cast<size_t>(packetsPerTransfer_) * packetSize_;
    for (int index = 0; index < transferCount_; ++index) {
        libusb_transfer* transfer = libusb_alloc_transfer(packetsPerTransfer_);
        if (transfer == nullptr) {
            if (error != nullptr) {
                *error = "libusb_alloc_transfer failed";
            }
            stop();
            return false;
        }
        uint8_t* buffer = static_cast<uint8_t*>(std::malloc(bufferSize));
        if (buffer == nullptr) {
            libusb_free_transfer(transfer);
            if (error != nullptr) {
                *error = "iso buffer allocation failed";
            }
            stop();
            return false;
        }
        std::memset(buffer, 0, bufferSize);
        libusb_fill_iso_transfer(transfer, handle_, pscam::kStreamEndpoint, buffer,
                                 static_cast<int>(bufferSize), packetsPerTransfer_,
                                 transferCallback, this, 1000);
        libusb_set_iso_packet_lengths(transfer, static_cast<int>(packetSize_));
        transfers_.push_back(transfer);
    }

    running_.store(true);
    libusb_clear_halt(handle_, pscam::kStreamEndpoint);
    for (libusb_transfer* transfer : transfers_) {
        const int result = libusb_submit_transfer(transfer);
        if (result != LIBUSB_SUCCESS) {
            if (error != nullptr) {
                *error = std::string("libusb_submit_transfer failed: ") +
                         libusb_error_name(result);
            }
            running_.store(false);
            stop();
            return false;
        }
        activeTransfers_.fetch_add(1);
    }
    thread_ = std::thread([this] { eventLoop(); });
    PSCAM_LOG("iso capture started: %d transfers x %d packets x %u bytes",
              transferCount_, packetsPerTransfer_, packetSize_);
    return true;
}

void IsoCapture::stop() {
    running_.store(false);
    if (thread_.joinable()) {
        thread_.join();
    }

    for (libusb_transfer* transfer : transfers_) {
        libusb_cancel_transfer(transfer);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (context_ != nullptr && activeTransfers_.load() > 0 &&
           std::chrono::steady_clock::now() < deadline) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(context_, &timeout, nullptr);
    }

    for (libusb_transfer* transfer : transfers_) {
        std::free(transfer->buffer);
        transfer->buffer = nullptr;
        libusb_free_transfer(transfer);
    }
    transfers_.clear();
    activeTransfers_.store(0);
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        frames_.clear();
    }
    handle_ = nullptr;
    context_ = nullptr;
}

void IsoCapture::eventLoop() {
    while (running_.load()) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(context_, &timeout, nullptr);
    }
}

void IsoCapture::onTransfer(libusb_transfer* transfer) {
    activeTransfers_.fetch_sub(1);
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        const uint8_t* cursor = static_cast<const uint8_t*>(transfer->buffer);
        for (int index = 0; index < transfer->num_iso_packets; ++index) {
            const libusb_iso_packet_descriptor& packet = transfer->iso_packet_desc[index];
            if (packet.status != LIBUSB_TRANSFER_COMPLETED) {
                packetErrors_.fetch_add(1);
            } else if (packet.actual_length > 0) {
                scanPacket(cursor, static_cast<int>(packet.actual_length), nowUs());
            }
            cursor += packet.length;
        }
    } else if (transfer->status != LIBUSB_TRANSFER_CANCELLED) {
        packetErrors_.fetch_add(1);
    }

    if (running_.load()) {
        const int result = libusb_submit_transfer(transfer);
        if (result == LIBUSB_SUCCESS) {
            activeTransfers_.fetch_add(1);
        } else {
            PSCAM_LOG("iso resubmit failed: %s", libusb_error_name(result));
            packetErrors_.fetch_add(1);
        }
    }
}

void IsoCapture::emitFrame(uint64_t arrivalUs) {
    IsoFrame frame;
    frame.data.swap(frameBuffer_);
    frame.timestampUs = arrivalUs;
    frameBuffer_.clear();
    frameBuffer_.reserve(frameSize_);
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        frames_.push_back(std::move(frame));
        constexpr size_t kMaxQueuedFrames = 12;
        while (frames_.size() > kMaxQueuedFrames) {
            frames_.pop_front();
            droppedQueue_.fetch_add(1);
        }
    }
    queueCv_.notify_one();
}

void IsoCapture::scanPacket(const uint8_t* data, int length, uint64_t arrivalUs) {
    int remaining = length;
    const uint8_t* cursor = data;
    while (remaining > 0) {
        const int size = std::min(remaining, static_cast<int>(packetSize_));
        if (size >= kUvcHeaderLength && cursor[0] == kUvcHeaderLength &&
            (cursor[1] & kUvcStreamError) == 0 && (cursor[1] & kUvcStreamPts) != 0) {
            const uint32_t pts = readLe32(cursor + 2);
            const uint16_t fid = (cursor[1] & kUvcStreamFid) != 0 ? 1u : 0u;
            const uint8_t* payload = cursor + kUvcHeaderLength;
            const int payloadLength = size - kUvcHeaderLength;
            if (pts != lastPts_ || fid != lastFid_) {
                if (state_ == FrameState::Inter) {
                    emitFrame(arrivalUs);
                }
                lastPts_ = pts;
                lastFid_ = fid;
                state_ = FrameState::First;
                frameBuffer_.clear();
                frameBuffer_.insert(frameBuffer_.end(), payload, payload + payloadLength);
            } else if ((cursor[1] & kUvcStreamEof) != 0) {
                if (frameBuffer_.size() + static_cast<size_t>(payloadLength) == frameSize_) {
                    frameBuffer_.insert(frameBuffer_.end(), payload, payload + payloadLength);
                    state_ = FrameState::Discard;
                    lastPts_ = 0;
                    emitFrame(arrivalUs);
                } else {
                    state_ = FrameState::Discard;
                    frameBuffer_.clear();
                }
            } else if (state_ == FrameState::First || state_ == FrameState::Inter) {
                if (frameBuffer_.size() + static_cast<size_t>(payloadLength) <= frameSize_) {
                    frameBuffer_.insert(frameBuffer_.end(), payload, payload + payloadLength);
                    state_ = FrameState::Inter;
                } else {
                    state_ = FrameState::Discard;
                    frameBuffer_.clear();
                }
            }
        } else {
            state_ = FrameState::Discard;
            frameBuffer_.clear();
        }
        remaining -= size;
        cursor += size;
    }
}

bool IsoCapture::nextFrame(IsoFrame* frame, std::string* error) {
    if (frame == nullptr) {
        return false;
    }
    std::unique_lock<std::mutex> lock(queueMutex_);
    queueCv_.wait_for(lock, std::chrono::milliseconds(500),
                      [this] { return !frames_.empty() || !running_.load(); });
    if (frames_.empty()) {
        if (error != nullptr && !lastError_.empty()) {
            *error = lastError_;
            lastError_.clear();
        }
        return false;
    }
    *frame = std::move(frames_.front());
    frames_.pop_front();
    return true;
}

}  // namespace pscam
