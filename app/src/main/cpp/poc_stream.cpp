#include "ps4_camera.h"
#include "ps4_constants.h"

#include <libusb.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint8_t kIsoEndpoint = 0x81;
constexpr int kPacketsPerTransfer = 32;
constexpr int kTransferCount = 5;
constexpr uint32_t kPacketSize = 49152;

std::atomic<int> gStatusLogCount{0};

struct DumpContext {
    std::mutex mutex;
    std::FILE* file = nullptr;
    std::atomic<uint64_t> bytesWritten{0};
    std::atomic<int> pending{0};
    uint64_t byteLimit = 0;
};

void writePacket(DumpContext* context, const uint8_t* data, int length) {
    if (length <= 0 || data == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(context->mutex);
    if (context->bytesWritten.load() >= context->byteLimit) {
        return;
    }
    const uint32_t recordLength = static_cast<uint32_t>(length);
    const uint8_t header[4] = {
        static_cast<uint8_t>(recordLength & 0xFFu),
        static_cast<uint8_t>((recordLength >> 8u) & 0xFFu),
        static_cast<uint8_t>((recordLength >> 16u) & 0xFFu),
        static_cast<uint8_t>((recordLength >> 24u) & 0xFFu),
    };
    std::fwrite(header, 1, sizeof(header), context->file);
    std::fwrite(data, 1, static_cast<size_t>(length), context->file);
    context->bytesWritten.fetch_add(sizeof(header) + static_cast<uint64_t>(length));
}

void LIBUSB_CALL isoCallback(libusb_transfer* transfer) {
    if (gStatusLogCount.fetch_add(1) < 10) {
        std::printf("iso status=%d actual=%d packets=%d actual0=%u\n",
                    transfer->status, transfer->actual_length, transfer->num_iso_packets,
                    transfer->num_iso_packets > 0
                        ? transfer->iso_packet_desc[0].actual_length : 0u);
    }
    DumpContext* context = static_cast<DumpContext*>(transfer->user_data);
    if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        const uint8_t* cursor = transfer->buffer;
        for (int index = 0; index < transfer->num_iso_packets; ++index) {
            const libusb_iso_packet_descriptor& packet = transfer->iso_packet_desc[index];
            writePacket(context, cursor, static_cast<int>(packet.actual_length));
            cursor += packet.length;
        }
    }
    context->pending.fetch_sub(1);
}

void printHelp() {
    std::printf(
        "poc_stream - dump raw isochronous packets from the PS Camera\n"
        "\n"
        "Usage:\n"
        "  poc_stream --output <path> [options]\n"
        "\n"
        "Options:\n"
        "  --output <path>   Dump destination (required)\n"
        "  --mode <0|1|2>    0=1280x800@60, 1=640x400@120, 2=320x192@240\n"
        "  --bytes <n>       Stop after n dumped bytes (default: 67108864)\n"
        "  --help            Show this help and exit\n"
        "\n"
        "Dump format: repeated [uint32 little-endian length][packet bytes].\n"
        "Each packet starts with its 12-byte UVC header (or a 4-byte continuation).\n"
    );
}

}  // namespace

int main(int argc, char** argv) {
    std::string outputPath;
    int mode = 0;
    uint64_t byteLimit = 64ull * 1024ull * 1024ull;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help" || argument == "-h") {
            printHelp();
            return 0;
        }
        if (argument == "--output") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "--output needs a path\n");
                return 2;
            }
            outputPath = argv[++index];
            continue;
        }
        if (argument == "--mode") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "--mode needs a value\n");
                return 2;
            }
            mode = std::atoi(argv[++index]);
            continue;
        }
        if (argument == "--bytes") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "--bytes needs a value\n");
                return 2;
            }
            byteLimit = std::strtoull(argv[++index], nullptr, 10);
            continue;
        }
        std::fprintf(stderr, "Unknown option: %s\n\n", argument.c_str());
        printHelp();
        return 2;
    }

    if (outputPath.empty()) {
        std::fprintf(stderr, "--output is required\n\n");
        printHelp();
        return 2;
    }

    std::string error;
    if (libusb_init(nullptr) != LIBUSB_SUCCESS) {
        std::fprintf(stderr, "libusb_init failed\n");
        return 1;
    }

    libusb_device_handle* handle = nullptr;
    if (!pscam::openRunningDevice(nullptr, &handle, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        libusb_exit(nullptr);
        return 1;
    }

    const pscam::IspGeometry& geometry = pscam::geometryForMode(mode);
    std::printf("mode %d: frameIndex=%u interval=%u rowPx=%u rows=%u eye=%ux%u @%u fps\n",
                mode, geometry.frameIndex, geometry.interval, geometry.rowPx, geometry.rows,
                geometry.eyeW, geometry.eyeH, geometry.fps);
    if (!pscam::configureVideo(handle, geometry, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        libusb_close(handle);
        libusb_exit(nullptr);
        return 1;
    }
    const int maxIsoPacket = libusb_get_max_iso_packet_size(libusb_get_device(handle), kIsoEndpoint);
    std::printf("video configured; max iso packet=%d, starting iso ring on EP 0x%02X\n",
                maxIsoPacket, kIsoEndpoint);

    DumpContext context;
    context.byteLimit = byteLimit;
    context.file = std::fopen(outputPath.c_str(), "wb");
    if (context.file == nullptr) {
        std::fprintf(stderr, "cannot open output: %s\n", outputPath.c_str());
        libusb_close(handle);
        libusb_exit(nullptr);
        return 1;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    std::vector<libusb_transfer*> transfers;
    for (int index = 0; index < kTransferCount; ++index) {
        libusb_transfer* transfer = libusb_alloc_transfer(kPacketsPerTransfer);
        if (transfer == nullptr) {
            std::fprintf(stderr, "libusb_alloc_transfer failed\n");
            break;
        }
        const size_t bufferSize = static_cast<size_t>(kPacketsPerTransfer) * kPacketSize;
        uint8_t* buffer = static_cast<uint8_t*>(std::malloc(bufferSize));
        if (buffer == nullptr) {
            libusb_free_transfer(transfer);
            break;
        }
        std::memset(buffer, 0, bufferSize);
        libusb_fill_iso_transfer(transfer, handle, kIsoEndpoint, buffer,
                                 static_cast<int>(bufferSize), kPacketsPerTransfer,
                                 isoCallback, &context, 1000);
        libusb_set_iso_packet_lengths(transfer, kPacketSize);
        transfers.push_back(transfer);
    }

    context.pending.store(static_cast<int>(transfers.size()));
    for (libusb_transfer* transfer : transfers) {
        const int result = libusb_submit_transfer(transfer);
        if (result != LIBUSB_SUCCESS) {
            std::fprintf(stderr, "submit failed: %s\n", libusb_error_name(result));
            context.pending.fetch_sub(1);
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (context.pending.load() > 0 &&
           context.bytesWritten.load() < context.byteLimit &&
           std::chrono::steady_clock::now() < deadline) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(nullptr, &timeout, nullptr);
    }

    for (libusb_transfer* transfer : transfers) {
        libusb_cancel_transfer(transfer);
    }
    while (context.pending.load() > 0) {
        timeval timeout{};
        timeout.tv_usec = 100000;
        libusb_handle_events_timeout_completed(nullptr, &timeout, nullptr);
    }
    for (libusb_transfer* transfer : transfers) {
        std::free(transfer->buffer);
        libusb_free_transfer(transfer);
    }

    const uint64_t written = context.bytesWritten.load();
    std::fclose(context.file);
    libusb_close(handle);
    libusb_exit(nullptr);
    std::printf("dumped %llu bytes to %s\n", static_cast<unsigned long long>(written), outputPath.c_str());
    return written > 0 ? 0 : 1;
}
