#include "media_encoder.h"

#include <algorithm>
#include <cstring>

#include <android/log.h>
#include <EGL/eglext.h>
#include <media/NdkMediaFormat.h>

#include "yuv_convert.h"

namespace pscam {

namespace {

constexpr int32_t kColorFormatSurface = 2130708361;
constexpr uint32_t kAacProfileLc = 2;
constexpr int32_t kAacBitRate = 128000;
constexpr int32_t kVideoBitRateBase = 4000000;

const char* kVertexShader =
    "attribute vec2 aPosition;\n"
    "varying vec2 vUv;\n"
    "void main() {\n"
    "  vUv = vec2((aPosition.x + 1.0) * 0.5, 1.0 - (aPosition.y + 1.0) * 0.5);\n"
    "  gl_Position = vec4(aPosition, 0.0, 1.0);\n"
    "}\n";

const char* kFragmentShader =
    "precision mediump float;\n"
    "uniform sampler2D uTexture;\n"
    "varying vec2 vUv;\n"
    "void main() {\n"
    "  gl_FragColor = texture2D(uTexture, vUv);\n"
    "}\n";

GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

AMediaCodec* createEncoder(const char* typeOrName, bool byName, AMediaFormat* format,
                           std::string* error) {
    AMediaCodec* codec = byName ? AMediaCodec_createCodecByName(typeOrName)
                                 : AMediaCodec_createEncoderByType(typeOrName);
    if (codec == nullptr) {
        return nullptr;
    }
    if (AMediaCodec_configure(codec, format, nullptr, nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK) {
        if (error != nullptr) {
            *error = std::string("configure failed for ") + typeOrName;
        }
        AMediaCodec_delete(codec);
        return nullptr;
    }
    return codec;
}

void setVideoFormat(AMediaFormat* format, const char* mime, int width, int height, int fps) {
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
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
    releaseEgl();
    if (videoCodec_ != nullptr) {
        AMediaCodec_delete(videoCodec_);
    }
    if (mainCodec_ != nullptr) {
        AMediaCodec_delete(mainCodec_);
    }
    if (subCodec_ != nullptr) {
        AMediaCodec_delete(subCodec_);
    }
}

void MediaEncoder::releaseEgl() {
    if (eglDisplay_ != EGL_NO_DISPLAY) {
        if (eglSurface_ != EGL_NO_SURFACE) {
            eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(eglDisplay_, eglSurface_);
            eglSurface_ = EGL_NO_SURFACE;
        }
        if (eglContext_ != EGL_NO_CONTEXT) {
            eglDestroyContext(eglDisplay_, eglContext_);
            eglContext_ = EGL_NO_CONTEXT;
        }
        eglTerminate(eglDisplay_);
        eglDisplay_ = EGL_NO_DISPLAY;
    }
    if (program_ != 0) {
        glDeleteProgram(program_);
        program_ = 0;
    }
    if (texture_ != 0) {
        glDeleteTextures(1, &texture_);
        texture_ = 0;
    }
    if (encoderWindow_ != nullptr) {
        ANativeWindow_release(encoderWindow_);
        encoderWindow_ = nullptr;
    }
}

bool MediaEncoder::createEgl(JNIEnv* env, std::string* error) {
    ANativeWindow* window = nullptr;
    if (AMediaCodec_createInputSurface(videoCodec_, &window) != AMEDIA_OK || window == nullptr) {
        if (error != nullptr) {
            *error = "AMediaCodec_createInputSurface failed";
        }
        return false;
    }
    encoderWindow_ = window;
    ANativeWindow_setBuffersGeometry(encoderWindow_, width_, height_,
                                     WINDOW_FORMAT_RGBA_8888);

    eglDisplay_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (eglDisplay_ == EGL_NO_DISPLAY || eglInitialize(eglDisplay_, nullptr, nullptr) != EGL_TRUE) {
        if (error != nullptr) {
            *error = "eglInitialize failed";
        }
        return false;
    }

    const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig config = nullptr;
    EGLint configCount = 0;
    if (eglChooseConfig(eglDisplay_, configAttributes, &config, 1, &configCount) != EGL_TRUE ||
        configCount < 1) {
        if (error != nullptr) {
            *error = "eglChooseConfig failed";
        }
        return false;
    }

    const EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    eglContext_ = eglCreateContext(eglDisplay_, config, EGL_NO_CONTEXT, contextAttributes);
    eglSurface_ = eglCreateWindowSurface(eglDisplay_, config, encoderWindow_, nullptr);
    if (eglContext_ == EGL_NO_CONTEXT || eglSurface_ == EGL_NO_SURFACE ||
        eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_) != EGL_TRUE) {
        if (error != nullptr) {
            *error = "EGL context/surface failed";
        }
        return false;
    }

    GLuint vertex = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fragment = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (vertex == 0 || fragment == 0) {
        if (error != nullptr) {
            *error = "shader compile failed";
        }
        return false;
    }
    program_ = glCreateProgram();
    glAttachShader(program_, vertex);
    glAttachShader(program_, fragment);
    glLinkProgram(program_);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        if (error != nullptr) {
            *error = "shader link failed";
        }
        return false;
    }
    glUseProgram(program_);
    positionLocation_ = glGetAttribLocation(program_, "aPosition");
    textureLocation_ = glGetUniformLocation(program_, "uTexture");

    glGenTextures(1, &texture_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    rgba_.resize(static_cast<size_t>(width_) * height_ * 4u);
    return true;
}

bool MediaEncoder::open(JNIEnv* env, const std::string& path, int width, int height, int fps,
                        std::string* error) {
    width_ = width;
    height_ = height;
    fps_ = fps;
    if (!writer_.open(path)) {
        if (error != nullptr) {
            *error = "Fmp4Writer open failed";
        }
        return false;
    }
    writerStarted_ = false;
    pendingAudioFrames_ = 0;
    auto cleanupAndFail = [this]() {
        if (mainCodec_ != nullptr) {
            AMediaCodec_delete(mainCodec_);
            mainCodec_ = nullptr;
        }
        if (subCodec_ != nullptr) {
            AMediaCodec_delete(subCodec_);
            subCodec_ = nullptr;
        }
        if (videoCodec_ != nullptr) {
            AMediaCodec_delete(videoCodec_);
            videoCodec_ = nullptr;
        }
        releaseEgl();
        writer_.finish();
        return false;
    };

    AMediaFormat* videoFormat = AMediaFormat_new();
    setVideoFormat(videoFormat, "video/hevc", width, height, fps);
    videoCodec_ = createEncoder("video/hevc", false, videoFormat, nullptr);
    if (videoCodec_ == nullptr) {
        AMediaFormat_delete(videoFormat);
        videoFormat = AMediaFormat_new();
        setVideoFormat(videoFormat, "video/avc", width, height, fps);
        videoCodec_ = createEncoder("video/avc", false, videoFormat, error);
    }
    AMediaFormat_delete(videoFormat);
    if (videoCodec_ == nullptr) {
        return cleanupAndFail();
    }
    if (!createEgl(env, error)) {
        return cleanupAndFail();
    }
    __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", "input surface and EGL ready");
    if (AMediaCodec_start(videoCodec_) != AMEDIA_OK) {
        if (error != nullptr) {
            *error = "AMediaCodec_start failed for video";
        }
        return cleanupAndFail();
    }

    AMediaFormat* audioFormat = AMediaFormat_new();
    setAudioFormat(audioFormat);
    mainCodec_ = createEncoder("c2.android.aac.encoder", true, audioFormat, error);
    subCodec_ = createEncoder("c2.android.aac.encoder", true, audioFormat, error);
    AMediaFormat_delete(audioFormat);
    if (mainCodec_ == nullptr || subCodec_ == nullptr) {
        return cleanupAndFail();
    }
    const bool audioStarted = AMediaCodec_start(mainCodec_) == AMEDIA_OK &&
                              AMediaCodec_start(subCodec_) == AMEDIA_OK;
    __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", "audio encoders started=%d",
                        audioStarted ? 1 : 0);
    return audioStarted ? true : cleanupAndFail();
}

bool MediaEncoder::renderToEncoder(const uint8_t* yuyv, int64_t ptsUs) {
    if (eglDisplay_ == EGL_NO_DISPLAY || yuyv == nullptr) {
        return false;
    }
    yuyvToRgbaScaled(yuyv, width_, height_, rgba_.data(), width_, height_, width_ * 4);

    glViewport(0, 0, width_, height_);
    glUseProgram(program_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width_, height_, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 rgba_.data());
    glUniform1i(textureLocation_, 0);

    static const GLfloat vertices[] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    glEnableVertexAttribArray(positionLocation_);
    glVertexAttribPointer(positionLocation_, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(positionLocation_);
    using PresentationTimeFn = EGLBoolean (*)(EGLDisplay, EGLSurface, intptr_t);
    auto presentationTime = reinterpret_cast<PresentationTimeFn>(
        eglGetProcAddress("eglPresentationTimeANDROID"));
    if (presentationTime != nullptr) {
        presentationTime(eglDisplay_, eglSurface_, static_cast<intptr_t>(ptsUs * 1000));
    }
    return eglSwapBuffers(eglDisplay_, eglSurface_) == EGL_TRUE;
}

bool MediaEncoder::encodeVideo(const uint8_t* yuyv, size_t size, int64_t ptsUs) {
    if (size < static_cast<size_t>(width_) * height_ * 2u) {
        return false;
    }
    const bool rendered = renderToEncoder(yuyv, ptsUs);
    drain(videoCodec_, 0);
    return rendered;
}

static bool buildHvcC(const uint8_t* data, size_t size, const uint8_t* header,
                      std::vector<uint8_t>& out) {
    out.assign(header, header + 23);
    size_t pos = (size > 0 && data[0] == 1) ? 1u : 0u;
    const uint8_t types[3] = {0xa0, 0xa1, 0xa2};
    for (int index = 0; index < 3; ++index) {
        const size_t nalStart = pos;
        size_t nalEnd = size;
        size_t nextPos = size;
        for (size_t cursor = pos + 1; cursor + 2 < size; ++cursor) {
            if (data[cursor] != 0 || data[cursor + 1] != 0) {
                continue;
            }
            const bool three = data[cursor + 2] == 1;
            const bool four = !three && cursor + 3 < size && data[cursor + 3] == 1;
            if (!three && !four) {
                continue;
            }
            nalEnd = cursor;
            nextPos = cursor + (three ? 3u : 4u);
            break;
        }
        if (nalEnd <= nalStart || nextPos > size) {
            out.clear();
            return false;
        }
        const size_t length = nalEnd - nalStart;
        out.push_back(types[index]);
        out.push_back(0);
        out.push_back(1);
        out.push_back(static_cast<uint8_t>(length >> 8));
        out.push_back(static_cast<uint8_t>(length));
        out.insert(out.end(), data + nalStart, data + nalEnd);
        pos = nextPos;
    }
    return true;
}

static void appendAnnexB(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    size_t i = 0;
    while (i + 3 <= size) {
        if (data[i] != 0 || data[i + 1] != 0) {
            ++i;
            continue;
        }
        size_t start = 3;
        if (data[i + 2] == 0) {
            if (i + 4 > size || data[i + 3] != 1) {
                ++i;
                continue;
            }
            start = 4;
        } else if (data[i + 2] != 1) {
            ++i;
            continue;
        }
        const size_t nal = i + start;
        size_t end = nal;
        while (end + 2 <= size) {
            if (data[end] == 0 && data[end + 1] == 0 &&
                (data[end + 2] == 1 ||
                 (end + 3 <= size && data[end + 2] == 0 && data[end + 3] == 1))) {
                break;
            }
            ++end;
        }
        const uint32_t length = static_cast<uint32_t>(end - nal);
        const uint8_t prefix[4] = {
            static_cast<uint8_t>(length >> 24), static_cast<uint8_t>(length >> 16),
            static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length),
        };
        out.insert(out.end(), prefix, prefix + 4);
        out.insert(out.end(), data + nal, data + end);
        i = end;
    }
}

void MediaEncoder::appendSample(const uint8_t* data, size_t size, int stream,
                                int64_t ptsUs) {
    if (data == nullptr || size == 0) {
        return;
    }
    if (stream == 0) {
        flushFragment();
        pendingVideo_.clear();
        appendAnnexB(data, size, pendingVideo_);
        previousPtsUs_ = ptsUs;
    } else if (stream == 1) {
        pendingMain_.assign(data, data + size);
        ++pendingAudioFrames_;
    } else {
        pendingSub_.assign(data, data + size);
    }
}

void MediaEncoder::flushFragment() {
    if (!writerStarted_ || pendingVideo_.empty()) {
        return;
    }
    const int64_t durationUs = std::max<int64_t>(1, previousPtsUs_ - lastFragmentPtsUs_);
    const int64_t audioDurationUs =
        static_cast<int64_t>(pendingAudioFrames_) * 1024 * 1000000LL / 48000LL;
    writer_.writeSample(pendingVideo_, pendingMain_, pendingSub_, durationUs, audioDurationUs);
    lastFragmentPtsUs_ = previousPtsUs_;
    pendingVideo_.clear();
    pendingMain_.clear();
    pendingSub_.clear();
    pendingAudioFrames_ = 0;
}

void MediaEncoder::drain(AMediaCodec* codec, int stream) {
    if (codec == nullptr) {
        return;
    }
    for (int attempt = 0; attempt < 16; ++attempt) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            if (stream == 0 && !writerStarted_) {
                AMediaFormat* format = AMediaCodec_getOutputFormat(codec);
                std::vector<uint8_t> config;
                void* csd = nullptr;
                size_t csdSize = 0;
                const bool csdResult = format != nullptr &&
                    AMediaFormat_getBuffer(format, AMEDIAFORMAT_KEY_CSD_0,
                                           &csd, &csdSize);
                if (csdResult && csd != nullptr && csdSize > 0) {
                    const uint8_t* bytes = static_cast<const uint8_t*>(csd);
                    size_t skip = 0;
                    while (skip < csdSize && bytes[skip] == 0) {
                        ++skip;
                    }
                    if (skip < csdSize && bytes[skip] == 1) {
                        config.assign(bytes + skip, bytes + csdSize);
                    } else {
                        config.assign(bytes, bytes + csdSize);
                    }
                }
                static const uint8_t kDefaultHvcC[] = {
                    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0xb0, 0x00, 0x00, 0x00,
                    0x00, 0x00, 0x7b, 0xf0, 0x00, 0xfc, 0xfd, 0xf8, 0xf8, 0x00,
                    0x00, 0x03, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x17, 0x40, 0x01,
                    0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
                    0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x7b, 0xac,
                    0x09, 0xa1, 0x00, 0x01, 0x00, 0x26, 0x42, 0x01, 0x01, 0x01,
                    0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00,
                    0x00, 0x03, 0x00, 0x7b, 0xa0, 0x01, 0x40, 0x20, 0x0c, 0x85,
                    0x96, 0xbb, 0x93, 0x24, 0xba, 0x94, 0x82, 0x83, 0x02, 0x81,
                    0x76, 0x85, 0x09, 0x40, 0xa2, 0x00, 0x01, 0x00, 0x0b, 0x44,
                    0x01, 0xc0, 0xe3, 0x0f, 0x09, 0xc1, 0xe0, 0xf7, 0xb0, 0x84,
                };
                std::vector<uint8_t> builtHvcC;
                if (config.size() >= 8 && (config[1] & 0x1f) == 0 &&
                    buildHvcC(config.data(), config.size(), kDefaultHvcC, builtHvcC)) {
                    config = std::move(builtHvcC);
                } else {
                    config.assign(kDefaultHvcC, kDefaultHvcC + sizeof(kDefaultHvcC));
                }
                AMediaFormat_delete(format);
                writerStarted_ = writer_.start(config, {}, {}, width_, height_, fps_);
            }
            continue;
        }
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER || index < 0) {
            return;
        }
        if ((info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0) {
            AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
            continue;
        }
        size_t bufferSize = 0;
        uint8_t* buffer = AMediaCodec_getOutputBuffer(codec, static_cast<size_t>(index),
                                                      &bufferSize);
        if (buffer != nullptr && info.offset >= 0 &&
            static_cast<size_t>(info.offset) + static_cast<size_t>(info.size) <= bufferSize) {
            appendSample(buffer + info.offset, static_cast<size_t>(info.size),
                         stream, info.presentationTimeUs);
        }
        AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
    }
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
        drain(mainCodec_, 1);
    } else {
        drain(subCodec_, 2);
    }
    return true;
}

bool MediaEncoder::finish(JNIEnv* env) {
    if (videoCodec_ != nullptr && !videoEos_) {
        AMediaCodec_signalEndOfInputStream(videoCodec_);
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
        drain(videoCodec_, 0);
        drain(mainCodec_, 1);
        drain(subCodec_, 2);
    }
    flushFragment();
    writer_.finish();
    writerStarted_ = false;
    releaseEgl();
    (void)env;
    return true;
}

}  // namespace pscam
