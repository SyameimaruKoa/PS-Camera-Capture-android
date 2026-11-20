#include "audio_pair.h"
#include "ps4_camera.h"
#include "ps4_frame_parser.h"
#include "v4l2_backend.h"

#include <algorithm>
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
        "  --frames <n>      Number of frames to record (default: 10)\n"
        "  --output <path>   Dump destination (default: /tmp/v4l2-dump.bin)\n"
        "  --help            Show this help and exit\n"
        "\n"
        "Writes next to the dump:\n"
        "  side.yuv      side-by-side YUYV frames (right eye first)\n"
        "  main.wav      outer microphones, 48 kHz stereo\n"
        "  sub.wav       inner microphones, 48 kHz stereo\n"
        "  first_left.yuv / first_audio.bin for single-frame inspection\n"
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

void put16(FILE* file, uint16_t value) {
    const uint8_t bytes[2] = {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8u) & 0xFFu),
    };
    std::fwrite(bytes, 1, sizeof(bytes), file);
}

bool writeWav(const std::string& path, const std::vector<int16_t>& samples) {
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    constexpr uint16_t kChannels = 2;
    constexpr uint32_t kSampleRate = 48000;
    constexpr uint16_t kBitsPerSample = 16;
    const uint32_t dataBytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    const uint32_t byteRate = kSampleRate * kChannels * (kBitsPerSample / 8u);

    std::fwrite("RIFF", 1, 4, file);
    put32(file, 36u + dataBytes);
    std::fwrite("WAVE", 1, 4, file);
    std::fwrite("fmt ", 1, 4, file);
    put32(file, 16u);
    put16(file, 1u);
    put16(file, kChannels);
    put32(file, kSampleRate);
    put32(file, byteRate);
    put16(file, static_cast<uint16_t>(kChannels * (kBitsPerSample / 8u)));
    put16(file, kBitsPerSample);
    std::fwrite("data", 1, 4, file);
    put32(file, dataBytes);
    std::fwrite(samples.data(), sizeof(int16_t), samples.size(), file);
    std::fclose(file);
    return true;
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
    FILE* side = std::fopen(siblingPath(output, "side.yuv").c_str(), "wb");
    FILE* firstLeft = std::fopen(siblingPath(output, "first_left.yuv").c_str(), "wb");
    FILE* firstAudio = std::fopen(siblingPath(output, "first_audio.bin").c_str(), "wb");
    if (dump == nullptr || side == nullptr) {
        std::fprintf(stderr, "cannot create output files\n");
        return 1;
    }

    const size_t expectedBytes = static_cast<size_t>(geometry.rowPx) * 2u * geometry.rows;
    const double inputRate = static_cast<double>(geometry.eyeH) *
                             static_cast<double>(geometry.fps) * 8.0;
    std::vector<int16_t> mainPcm;
    std::vector<int16_t> subPcm;
    bool firstWritten = false;

    for (int index = 0; index < frameCount; ++index) {
        pscam::V4L2Frame frame;
        if (!backend.nextFrame(&frame, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            break;
        }
        put32(dump, static_cast<uint32_t>(frame.data.size()));
        std::fwrite(frame.data.data(), 1, frame.data.size(), dump);

        pscam::ParsedFrame parsed;
        if (!pscam::parseFrame(frame.data.data(), frame.data.size(), geometry, true, &parsed)) {
            continue;
        }
        std::fwrite(parsed.sideBySide.data(), 1, parsed.sideBySide.size(), side);

        if (!firstWritten) {
            firstWritten = true;
            if (firstLeft != nullptr) {
                std::fwrite(parsed.left.data(), 1, parsed.left.size(), firstLeft);
            }
            if (firstAudio != nullptr) {
                std::fwrite(parsed.audio.data(), 1, parsed.audio.size(), firstAudio);
            }
        }

        pscam::StereoPair pair;
        if (pscam::buildStereoPairs(parsed.audio.data(), geometry.eyeH, inputRate, &pair)) {
            mainPcm.insert(mainPcm.end(), pair.main.begin(), pair.main.end());
            subPcm.insert(subPcm.end(), pair.sub.begin(), pair.sub.end());
        }
        if ((index + 1) % 30 == 0) {
            std::printf("captured %d frames\n", index + 1);
        }
    }

    if (firstLeft != nullptr) {
        std::fclose(firstLeft);
    }
    if (firstAudio != nullptr) {
        std::fclose(firstAudio);
    }
    std::fclose(side);
    std::fclose(dump);

    writeWav(siblingPath(output, "main.wav"), mainPcm);
    writeWav(siblingPath(output, "sub.wav"), subPcm);
    backend.stop();
    backend.close();

    std::printf("wrote %zu main samples, %zu sub samples\n", mainPcm.size() / 2u,
                subPcm.size() / 2u);
    return 0;
}
