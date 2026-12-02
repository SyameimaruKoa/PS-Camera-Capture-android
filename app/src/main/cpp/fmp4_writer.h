#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace pscam {

enum class VideoCodec { Hevc, Avc };

struct MediaSample {
    std::vector<uint8_t> data;
    int64_t decodeTimeUs = 0;
    int64_t durationUs = 0;
    bool sync = true;
};

struct SampleInfo {
    int64_t offset = 0;
    uint32_t size = 0;
    uint32_t duration = 0;
    bool sync = true;
};

class Fmp4Writer {
public:
    ~Fmp4Writer();

    bool open(const std::string& path);
    bool start(const std::vector<uint8_t>& videoConfig,
               const std::vector<uint8_t>& audioConfig,
               VideoCodec codec, int width, int height, int fps);
    bool writeSample(const std::vector<MediaSample>& video,
                     const std::vector<MediaSample>& mainAudio,
                     const std::vector<MediaSample>& subAudio);
    void finish();

private:
    std::FILE* file_ = nullptr;
    std::vector<uint8_t> videoConfig_;
    std::vector<uint8_t> audioConfig_;
    VideoCodec codec_ = VideoCodec::Hevc;
    int width_ = 0;
    int height_ = 0;
    int64_t writeOffset_ = 0;
    int64_t mdatHeaderOffset_ = 0;
    bool started_ = false;

    std::vector<SampleInfo> videoSamples_;
    std::vector<SampleInfo> mainAudioSamples_;
    std::vector<SampleInfo> subAudioSamples_;

    std::vector<uint8_t> buildMoov() const;
    std::vector<uint8_t> buildTrak(int id, const char* handler,
                                   const std::vector<uint8_t>& sampleEntry,
                                   const std::vector<SampleInfo>& samples) const;
    std::vector<uint8_t> buildStbl(const std::vector<uint8_t>& sampleEntry,
                                   const std::vector<SampleInfo>& samples,
                                   bool video) const;
    std::vector<uint8_t> buildVideoSampleEntry() const;
    std::vector<uint8_t> buildAudioSampleEntry() const;
    bool writeAll(const std::vector<uint8_t>& data);
};

}  // namespace pscam
