#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <jni.h>
#include <string>
#include <vector>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>

#include "fmp4_writer.h"

namespace pscam {

struct AudioSample {
    std::vector<uint8_t> data;
    int64_t ptsUs = 0;
};

class MediaEncoder {
public:
    MediaEncoder() = default;
    ~MediaEncoder();

    bool open(JNIEnv* env, const std::string& path, int width, int height, int fps,
              bool forceAvc, std::string* error);
    bool encodeVideo(const uint8_t* yuyv, int64_t ptsUs);
    bool encodeAudio(bool main, const int16_t* pcm, size_t frames, int64_t ptsUs);
    bool finish();

    VideoCodec codec() const { return codec_; }
    bool hevcTooSlow() const { return hevcTooSlow_; }

private:
    bool createEgl(std::string* error);
    bool renderToEncoder(const uint8_t* yuyv, int64_t ptsUs);
    void releaseEgl();
    void drain(AMediaCodec* codec, int stream);
    void maybeStartWriter();
    void flushFragment();
    void cleanupAndClose();

    AMediaCodec* videoCodec_ = nullptr;
    AMediaCodec* mainCodec_ = nullptr;
    AMediaCodec* subCodec_ = nullptr;
    Fmp4Writer writer_;

    ANativeWindow* encoderWindow_ = nullptr;
    EGLDisplay eglDisplay_ = EGL_NO_DISPLAY;
    EGLSurface eglSurface_ = EGL_NO_SURFACE;
    EGLContext eglContext_ = EGL_NO_CONTEXT;
    GLuint program_ = 0;
    GLuint texture_ = 0;
    GLint positionLocation_ = -1;
    GLint textureLocation_ = -1;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 60;
    std::vector<uint8_t> rgba_;

    std::vector<MediaSample> pendingVideo_;
    std::deque<AudioSample> mainAudio_;
    std::deque<AudioSample> subAudio_;
    std::vector<uint8_t> videoConfig_;
    std::vector<uint8_t> audioConfig_;
    VideoCodec codec_ = VideoCodec::Hevc;

    int64_t frameDurationUs_ = 16666;
    bool writerStarted_ = false;
    bool videoEos_ = false;
    bool mainEos_ = false;
    bool subEos_ = false;
    bool hevcTooSlow_ = false;
    int slowFrames_ = 0;
};

}  // namespace pscam
