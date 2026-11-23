#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace pscam {

// Append-only fragmented MP4 writer. A complete ftyp+moov is written at start,
// then one moof+mdat fragment per video sample. A crash leaves a playable file
// because no tail moov is required.
class Fmp4Writer {
public:
    ~Fmp4Writer();

    bool open(const std::string& path);
    bool start(const std::vector<uint8_t>& videoConfig,
               const std::vector<uint8_t>& mainAudioConfig,
               const std::vector<uint8_t>& subAudioConfig,
               int width, int height, int fps);
    bool writeSample(const std::vector<uint8_t>& video,
                     const std::vector<uint8_t>& mainAudio,
                     const std::vector<uint8_t>& subAudio,
                     int64_t durationUs, int64_t audioDurationUs);
    void finish();

private:
    std::FILE* file_ = nullptr;
    std::vector<uint8_t> videoConfig_;
    std::vector<uint8_t> mainAudioConfig_;
    std::vector<uint8_t> subAudioConfig_;
    int width_ = 0;
    int height_ = 0;
    int64_t frameDurationUs_ = 16666;
    int64_t audioDecodeUs_ = 0;
    int fragmentNumber_ = 0;
    int64_t writeOffset_ = 0;
    bool started_ = false;

    std::vector<int64_t> fragmentOffsets_;
    std::vector<int64_t> fragmentTimes_;

    std::vector<uint8_t> buildHeadMoov() const;
    std::vector<uint8_t> buildTrak(int id, const char* handler,
                                   const std::vector<uint8_t>& sampleEntry) const;
    std::vector<uint8_t> buildVideoSampleEntry() const;
    std::vector<uint8_t> buildAudioSampleEntry() const;
    std::vector<uint8_t> buildTraf(int id, int64_t decodeTime, int sampleSize,
                                   int64_t deltaUs, int dataOffset, bool key) const;
    std::vector<uint8_t> buildMfra() const;
};

}  // namespace pscam
