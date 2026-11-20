#include "audio_pair.h"

#include <cmath>
#include <cstddef>

namespace pscam {

namespace {

constexpr size_t kBytesPerRow = 64;
constexpr size_t kChannels = 4;
constexpr size_t kSamplesPerRow = 8;
constexpr double kOutputSampleRate = 48000.0;

int16_t readSample(const uint8_t* audio, size_t rows, size_t channel, size_t sample) {
    const size_t row = sample / kSamplesPerRow;
    if (row >= rows) {
        return 0;
    }
    const size_t withinRow = sample % kSamplesPerRow;
    const size_t offset = row * kBytesPerRow + channel * (kSamplesPerRow * 2u) +
                          withinRow * 2u;
    return static_cast<int16_t>(audio[offset] | (audio[offset + 1u] << 8u));
}

int16_t interpolate(const uint8_t* audio, size_t rows, size_t channel, double position) {
    const size_t first = static_cast<size_t>(std::floor(position));
    const size_t second = first + 1u;
    const double fraction = position - static_cast<double>(first);
    const double a = static_cast<double>(readSample(audio, rows, channel, first));
    const double b = static_cast<double>(readSample(audio, rows, channel, second));
    return static_cast<int16_t>(a + (b - a) * fraction);
}

}  // namespace

bool buildStereoPairs(const uint8_t* audio, size_t rows, double inputSampleRate,
                      StereoPair* output) {
    if (audio == nullptr || output == nullptr || inputSampleRate <= 0.0) {
        return false;
    }

    const size_t inputSamples = rows * kSamplesPerRow;
    const size_t outputSamples = static_cast<size_t>(
        static_cast<double>(inputSamples) * kOutputSampleRate / inputSampleRate);
    output->main.resize(outputSamples * kChannels / 2u);
    output->sub.resize(outputSamples * kChannels / 2u);

    for (size_t index = 0; index < outputSamples; ++index) {
        const double position = static_cast<double>(index) * inputSampleRate / kOutputSampleRate;
        output->main[index * 2u] = interpolate(audio, rows, 0, position);
        output->main[index * 2u + 1u] = interpolate(audio, rows, 3, position);
        output->sub[index * 2u] = interpolate(audio, rows, 1, position);
        output->sub[index * 2u + 1u] = interpolate(audio, rows, 2, position);
    }
    return true;
}

}  // namespace pscam
