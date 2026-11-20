#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>

namespace pscam {

class MediaEncoder {
public:
    MediaEncoder();
    ~MediaEncoder();

    bool open(int outputFd, int width, int height, int fps, std::string* error);
    bool encodeVideo(const uint8_t* nv12, size_t size, int64_t ptsUs);
    bool encodeAudio(bool main, const int16_t* pcm, size_t frames, int64_t ptsUs);
    bool finish();

private:
    bool addTrack(AMediaCodec* codec, bool& added, int& track);
    void drain(AMediaCodec* codec, bool& added, int& track);
    void ensureMuxerStarted();

    AMediaCodec* videoCodec_ = nullptr;
    AMediaCodec* mainCodec_ = nullptr;
    AMediaCodec* subCodec_ = nullptr;
    AMediaMuxer* muxer_ = nullptr;

    int videoTrack_ = -1;
    int mainTrack_ = -1;
    int subTrack_ = -1;
    bool videoAdded_ = false;
    bool mainAdded_ = false;
    bool subAdded_ = false;
    bool muxerStarted_ = false;
    bool videoEos_ = false;
    bool mainEos_ = false;
    bool subEos_ = false;
};

}  // namespace pscam
