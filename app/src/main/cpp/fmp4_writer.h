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
    uint32_t fragmentNumber_ = 0;
    bool started_ = false;

    std::vector<int64_t> fragmentOffsets_;
    std::vector<int64_t> fragmentTimes_;

    std::vector<uint8_t> buildHeadMoov() const;
    std::vector<uint8_t> buildTrak(int id, const char* handler,
                                   const std::vector<uint8_t>& sampleEntry) const;
    std::vector<uint8_t> buildVideoSampleEntry() const;
    std::vector<uint8_t> buildAudioSampleEntry() const;
    std::vector<uint8_t> buildMfra() const;
    void patchDurations();
    bool writeAll(const std::vector<uint8_t>& data);

    std::vector<uint8_t> headerMoov_;
    size_t headerOffset_ = 0;
    int64_t videoEndUs_ = 0;
    int64_t mainEndUs_ = 0;
    int64_t subEndUs_ = 0;
};

}  // namespace pscam
