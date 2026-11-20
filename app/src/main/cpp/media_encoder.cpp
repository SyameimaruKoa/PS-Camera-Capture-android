#include "media_encoder.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <media/NdkMediaFormat.h>

namespace pscam {

namespace {

constexpr int32_t kColorFormatYuv420SemiPlanar = 39;
constexpr uint32_t kAacProfileLc = 2;
constexpr int32_t kAacBitRate = 128000;
constexpr int32_t kVideoBitRateBase = 4000000;

AMediaCodec* createEncoder(const char* mime, AMediaFormat* format, std::string* error) {
    AMediaCodec* codec = AMediaCodec_createEncoderByType(mime);
    if (codec == nullptr) {
        return nullptr;
    }
    const media_status_t status =
        AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    if (status != AMEDIA_OK) {
        if (error != nullptr) {
            *error = std::string("AMediaCodec_configure failed for ") + mime;
        }
        AMediaCodec_delete(codec);
        return nullptr;
    }
    if (AMediaCodec_start(codec) != AMEDIA_OK) {
        if (error != nullptr) {
            *error = std::string("AMediaCodec_start failed for ") + mime;
        }
        AMediaCodec_delete(codec);
        return nullptr;
    }
    return codec;
}

void setVideoFormat(AMediaFormat* format, int width, int height, int fps, bool hevc) {
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, hevc ? "video/hevc" : "video/avc");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT,
                          kColorFormatYuv420SemiPlanar);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE,
                          kVideoBitRateBase * (width * height) / (2560 * 800));
}

void setAudioFormat(AMediaFormat* format) {
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, 48000);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, 2);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_AAC_PROFILE,
                          static_cast<int32_t>(kAacProfileLc));
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, kAacBitRate);
}

}  // namespace

MediaEncoder::MediaEncoder() = default;

MediaEncoder::~MediaEncoder() {
    if (videoCodec_ != nullptr) {
        AMediaCodec_delete(videoCodec_);
    }
    if (mainCodec_ != nullptr) {
        AMediaCodec_delete(mainCodec_);
    }
    if (subCodec_ != nullptr) {
        AMediaCodec_delete(subCodec_);
    }
    if (muxer_ != nullptr) {
        AMediaMuxer_delete(muxer_);
    }
}

bool MediaEncoder::open(int outputFd, int width, int height, int fps, std::string* error) {
    muxer_ = AMediaMuxer_new(outputFd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    if (muxer_ == nullptr) {
        if (error != nullptr) {
            *error = "AMediaMuxer_new failed";
        }
        return false;
    }

    AMediaFormat* videoFormat = AMediaFormat_new();
    setVideoFormat(videoFormat, width, height, fps, true);
    videoCodec_ = createEncoder("video/hevc", videoFormat, nullptr);
    if (videoCodec_ == nullptr) {
        AMediaFormat_delete(videoFormat);
        videoFormat = AMediaFormat_new();
        setVideoFormat(videoFormat, width, height, fps, false);
        videoCodec_ = createEncoder("video/avc", videoFormat, error);
    }
    AMediaFormat_delete(videoFormat);
    if (videoCodec_ == nullptr) {
        return false;
    }

    AMediaFormat* audioFormat = AMediaFormat_new();
    setAudioFormat(audioFormat);
    mainCodec_ = createEncoder("audio/mp4a-latm", audioFormat, error);
    subCodec_ = createEncoder("audio/mp4a-latm", audioFormat, error);
    AMediaFormat_delete(audioFormat);
    return mainCodec_ != nullptr && subCodec_ != nullptr;
}

bool MediaEncoder::addTrack(AMediaCodec* codec, bool& added, int& track) {
    if (added || muxer_ == nullptr || codec == nullptr) {
        return added;
    }
    AMediaFormat* format = AMediaCodec_getOutputFormat(codec);
    if (format == nullptr) {
        return false;
    }
    track = static_cast<int>(AMediaMuxer_addTrack(muxer_, format));
    AMediaFormat_delete(format);
    added = track >= 0;
    return added;
}

void MediaEncoder::ensureMuxerStarted() {
    if (!muxerStarted_ && videoAdded_ && mainAdded_ && subAdded_ && muxer_ != nullptr) {
        if (AMediaMuxer_start(muxer_) == AMEDIA_OK) {
            muxerStarted_ = true;
        }
    }
}

void MediaEncoder::drain(AMediaCodec* codec, bool& added, int& track) {
    if (codec == nullptr) {
        return;
    }
    for (int attempt = 0; attempt < 16; ++attempt) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            addTrack(codec, added, track);
            ensureMuxerStarted();
            continue;
        }
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            return;
        }
        if (index < 0) {
            return;
        }
        size_t bufferSize = 0;
        uint8_t* buffer = AMediaCodec_getOutputBuffer(codec, static_cast<size_t>(index),
                                                      &bufferSize);
        if (buffer != nullptr && muxerStarted_ && track >= 0) {
            AMediaMuxer_writeSampleData(muxer_, static_cast<size_t>(track), buffer, &info);
        }
        AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
    }
}

bool MediaEncoder::encodeVideo(const uint8_t* nv12, size_t size, int64_t ptsUs) {
    if (videoCodec_ == nullptr) {
        return false;
    }
    const ssize_t index = AMediaCodec_dequeueInputBuffer(videoCodec_, 10000);
    if (index < 0) {
        return false;
    }
    size_t bufferSize = 0;
    uint8_t* buffer = AMediaCodec_getInputBuffer(videoCodec_, static_cast<size_t>(index),
                                                 &bufferSize);
    if (buffer == nullptr) {
        return false;
    }
    const size_t copySize = std::min(size, bufferSize);
    std::memcpy(buffer, nv12, copySize);
    AMediaCodec_queueInputBuffer(videoCodec_, static_cast<size_t>(index), 0, copySize,
                                 ptsUs, 0);
    drain(videoCodec_, videoAdded_, videoTrack_);
    return true;
}

bool MediaEncoder::encodeAudio(bool main, const int16_t* pcm, size_t frames, int64_t ptsUs) {
    AMediaCodec* codec = main ? mainCodec_ : subCodec_;
    if (codec == nullptr) {
        return false;
    }
    const ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 10000);
    if (index < 0) {
        return false;
    }
    size_t bufferSize = 0;
    uint8_t* buffer = AMediaCodec_getInputBuffer(codec, static_cast<size_t>(index), &bufferSize);
    if (buffer == nullptr) {
        return false;
    }
    const size_t bytes = std::min(frames * 4u, bufferSize);
    std::memcpy(buffer, pcm, bytes);
    AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(index), 0, bytes, ptsUs, 0);
    if (main) {
        drain(mainCodec_, mainAdded_, mainTrack_);
    } else {
        drain(subCodec_, subAdded_, subTrack_);
    }
    return true;
}

bool MediaEncoder::finish() {
    if (videoCodec_ != nullptr && !videoEos_) {
        AMediaCodec_queueInputBuffer(videoCodec_, 0, 0, 0, 0,
                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        videoEos_ = true;
    }
    if (mainCodec_ != nullptr && !mainEos_) {
        AMediaCodec_queueInputBuffer(mainCodec_, 0, 0, 0, 0,
                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        mainEos_ = true;
    }
    if (subCodec_ != nullptr && !subEos_) {
        AMediaCodec_queueInputBuffer(subCodec_, 0, 0, 0, 0,
                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        subEos_ = true;
    }

    for (int attempt = 0; attempt < 64; ++attempt) {
        drain(videoCodec_, videoAdded_, videoTrack_);
        drain(mainCodec_, mainAdded_, mainTrack_);
        drain(subCodec_, subAdded_, subTrack_);
    }
    if (muxerStarted_ && muxer_ != nullptr) {
        AMediaMuxer_stop(muxer_);
    }
    return true;
}

}  // namespace pscam
