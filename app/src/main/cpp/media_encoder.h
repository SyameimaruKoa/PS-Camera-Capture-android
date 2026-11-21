#pragma once

#include <cstddef>
#include <cstdint>
#include <jni.h>
#include <string>
#include <vector>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>

namespace pscam {

class MediaEncoder {
public:
    MediaEncoder();
    ~MediaEncoder();

    bool open(JNIEnv* env, int outputFd, int width, int height, int fps, std::string* error);
    bool encodeVideo(const uint8_t* yuyv, size_t size, int64_t ptsUs);
    bool encodeAudio(bool main, const int16_t* pcm, size_t frames, int64_t ptsUs);
    bool finish(JNIEnv* env);

private:
    bool createEgl(JNIEnv* env, std::string* error);
    bool renderToEncoder(const uint8_t* yuyv, int64_t ptsUs);
    void releaseEgl();
    bool addTrack(AMediaCodec* codec, bool& added, int& track);
    void drain(AMediaCodec* codec, bool& added, int& track);
    void ensureMuxerStarted();

    AMediaCodec* videoCodec_ = nullptr;
    AMediaCodec* mainCodec_ = nullptr;
    AMediaCodec* subCodec_ = nullptr;
    AMediaMuxer* muxer_ = nullptr;

    jobject encoderSurface_ = nullptr;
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
    std::vector<uint8_t> rgba_;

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
