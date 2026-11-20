#include "ps4_camera.h"
#include "v4l2_backend.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void printHelp() {
    std::printf(
        "poc_v4l2 - capture raw frames from the PS Camera through V4L2\n"
        "\n"
        "Usage:\n"
        "  poc_v4l2 [options]\n"
        "\n"
        "Options:\n"
        "  --device <path>   Video node (default: /dev/video0)\n"
        "  --mode <0|1|2>    0=1280x800@60, 1=640x400@120, 2=320x192@240\n"
        "  --frames <n>      Number of frames to dump (default: 10)\n"
        "  --output <path>   Dump destination (default: /tmp/v4l2-dump.bin)\n"
        "  --help            Show this help and exit\n"
        "\n"
        "Also writes first_left.yuv and first_audio.bin next to the dump.\n"
    );
}

void put32(FILE* file, uint32_t value) {
    const uint8_t bytes[4] = {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8u) & 0xFFu),
        static_cast<uint8_t>((value >> 16u) & 0xFFu),
        static_cast<uint8_t>((value >> 24u) & 0xFFu),
    };
    std::fwrite(bytes, 1, sizeof(bytes), file);
}

std::string siblingPath(const std::string& output, const char* name) {
    const size_t slash = output.find_last_of('/');
    if (slash == std::string::npos) {
        return std::string(name);
    }
    return output.substr(0, slash + 1) + name;
}

}  // namespace

int main(int argc, char** argv) {
    std::string device = "/dev/video0";
    std::string output = "/tmp/v4l2-dump.bin";
    int mode = 0;
    int frameCount = 10;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help" || argument == "-h") {
            printHelp();
            return 0;
        }
        if (argument == "--device" || argument == "--output" ||
            argument == "--mode" || argument == "--frames") {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", argument.c_str());
                return 2;
            }
            const std::string value = argv[++index];
            if (argument == "--device") {
                device = value;
            } else if (argument == "--output") {
                output = value;
            } else if (argument == "--mode") {
                mode = std::atoi(value.c_str());
            } else {
                frameCount = std::atoi(value.c_str());
            }
            continue;
        }
        std::fprintf(stderr, "Unknown option: %s\n\n", argument.c_str());
        printHelp();
        return 2;
    }

    const pscam::IspGeometry& geometry = pscam::geometryForMode(mode);
    std::printf("mode %d: %ux%u rows, eye %ux%u @ %u fps\n",
                mode, geometry.rowPx, geometry.rows,
                geometry.eyeW, geometry.eyeH, geometry.fps);

    pscam::V4L2Backend backend;
    std::string error;
    if (!backend.open(device, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!backend.configure(geometry.rowPx, geometry.rows, geometry.fps, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    if (!backend.start(&error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    FILE* dump = std::fopen(output.c_str(), "wb");
    if (dump == nullptr) {
        std::fprintf(stderr, "cannot open output: %s\n", output.c_str());
        return 1;
    }
    FILE* left = std::fopen(siblingPath(output, "first_left.yuv").c_str(), "wb");
    FILE* audio = std::fopen(siblingPath(output, "first_audio.bin").c_str(), "wb");

    const size_t rowBytes = static_cast<size_t>(geometry.rowPx) * 2u;
    const size_t eyeBytes = static_cast<size_t>(geometry.eyeW) * 2u;
    const size_t expectedBytes = rowBytes * geometry.rows;
    bool extracted = false;

    for (int index = 0; index < frameCount; ++index) {
        pscam::V4L2Frame frame;
        if (!backend.nextFrame(&frame, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            break;
        }
        std::printf("frame %d: %zu bytes, ts=%llu us\n", index, frame.data.size(),
                    static_cast<unsigned long long>(frame.timestampUs));
        put32(dump, static_cast<uint32_t>(frame.data.size()));
        std::fwrite(frame.data.data(), 1, frame.data.size(), dump);

        if (!extracted && frame.data.size() >= expectedBytes) {
            extracted = true;
            for (uint32_t row = 0; row < geometry.eyeH; ++row) {
                const size_t base = static_cast<size_t>(row) * rowBytes;
                if (base + 96u + eyeBytes <= frame.data.size()) {
                    std::fwrite(frame.data.data() + base + 96u, 1, eyeBytes, left);
                }
                if (base + 32u + 64u <= frame.data.size()) {
                    std::fwrite(frame.data.data() + base + 32u, 1, 64u, audio);
                }
            }
        }
    }

    if (left != nullptr) {
        std::fclose(left);
    }
    if (audio != nullptr) {
        std::fclose(audio);
    }
    std::fclose(dump);
    backend.stop();
    backend.close();
    return 0;
}
