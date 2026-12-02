#include "media_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <android/log.h>
#include <EGL/eglext.h>
#include <media/NdkMediaFormat.h>

#include "yuv_convert.h"

namespace pscam {

namespace {

#define PSCAM_LOG(...) __android_log_print(ANDROID_LOG_INFO, "PSCamRecorder", __VA_ARGS__)

constexpr int32_t kColorFormatSurface = 2130708361;
constexpr int32_t kAacProfileLc = 2;
constexpr int32_t kAacBitRate = 128000;
constexpr int32_t kVideoBitRateBase = 4000000;
constexpr int64_t kAacFrameDurationUs = 1024000000LL / 48000LL;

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

std::string jstringToStd(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    const std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

bool callBoolean(JNIEnv* env, jobject object, const char* method, const char* signature) {
    jclass clazz = env->GetObjectClass(object);
    jmethodID id = env->GetMethodID(clazz, method, signature);
    if (id == nullptr) {
        env->ExceptionClear();
        return false;
    }
    const bool result = env->CallBooleanMethod(object, id) == JNI_TRUE;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return result;
}

bool supportsSizeAndRate(JNIEnv* env, jobject info, const char* mime,
                         int width, int height, int fps) {
    jclass infoClass = env->GetObjectClass(info);
    jmethodID getCapabilities = env->GetMethodID(
        infoClass, "getCapabilitiesForType", "(Ljava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;");
    if (getCapabilities == nullptr) {
        env->ExceptionClear();
        return false;
    }
    jstring jMime = env->NewStringUTF(mime);
    jobject capabilities = env->CallObjectMethod(info, getCapabilities, jMime);
    env->DeleteLocalRef(jMime);
    if (capabilities == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    jclass capsClass = env->GetObjectClass(capabilities);
    jmethodID getVideo = env->GetMethodID(
        capsClass, "getVideoCapabilities", "()Landroid/media/MediaCodecInfo$VideoCapabilities;");
    if (getVideo == nullptr) {
        env->ExceptionClear();
        return false;
    }
    jobject video = env->CallObjectMethod(capabilities, getVideo);
    if (video == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    jclass videoClass = env->GetObjectClass(video);
    jmethodID supported = env->GetMethodID(videoClass, "areSizeAndRateSupported", "(IID)Z");
    if (supported == nullptr) {
        env->ExceptionClear();
        return false;
    }
    const bool result = env->CallBooleanMethod(video, supported, width, height,
                                                static_cast<double>(fps)) == JNI_TRUE;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return result;
}

std::string findHardwareEncoder(JNIEnv* env, const char* mime,
                                int width, int height, int fps) {
    jclass listClass = env->FindClass("android/media/MediaCodecList");
    if (listClass == nullptr) {
        env->ExceptionClear();
        return {};
    }
    jmethodID constructor = env->GetMethodID(listClass, "<init>", "(I)V");
    jmethodID getCodecInfos = env->GetMethodID(listClass, "getCodecInfos",
                                               "()[Landroid/media/MediaCodecInfo;");
    if (constructor == nullptr || getCodecInfos == nullptr) {
        env->ExceptionClear();
        return {};
    }
    jobject list = env->NewObject(listClass, constructor, 1);
    if (list == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    jobjectArray infos = static_cast<jobjectArray>(env->CallObjectMethod(list, getCodecInfos));
    if (infos == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }

    jclass infoClass = env->FindClass("android/media/MediaCodecInfo");
    jmethodID isEncoder = env->GetMethodID(infoClass, "isEncoder", "()Z");
    jmethodID isHardware = env->GetMethodID(infoClass, "isHardwareAccelerated", "()Z");
    jmethodID getSupportedTypes = env->GetMethodID(infoClass, "getSupportedTypes",
                                                   "()[Ljava/lang/String;");
    jmethodID getName = env->GetMethodID(infoClass, "getName", "()Ljava/lang/String;");
    if (isEncoder == nullptr || isHardware == nullptr || getSupportedTypes == nullptr ||
        getName == nullptr) {
        env->ExceptionClear();
        return {};
    }

    std::string fallback;
    const jsize count = env->GetArrayLength(infos);
    for (jsize index = 0; index < count; ++index) {
        jobject info = env->GetObjectArrayElement(infos, index);
        if (info == nullptr) {
            continue;
        }
        if (env->CallBooleanMethod(info, isEncoder) == JNI_TRUE &&
            env->CallBooleanMethod(info, isHardware) == JNI_TRUE &&
            !env->ExceptionCheck()) {
            jobjectArray types = static_cast<jobjectArray>(
                env->CallObjectMethod(info, getSupportedTypes));
            bool matched = false;
            if (types != nullptr) {
                for (jsize typeIndex = 0; typeIndex < env->GetArrayLength(types); ++typeIndex) {
                    jstring jType = static_cast<jstring>(env->GetObjectArrayElement(types, typeIndex));
                    const std::string type = jstringToStd(env, jType);
                    env->DeleteLocalRef(jType);
                    if (type == mime) {
                        matched = true;
                        break;
                    }
                }
                env->DeleteLocalRef(types);
            }
            if (matched) {
                jstring jName = static_cast<jstring>(env->CallObjectMethod(info, getName));
                const std::string name = jstringToStd(env, jName);
                env->DeleteLocalRef(jName);
                if (supportsSizeAndRate(env, info, mime, width, height, fps)) {
                    env->DeleteLocalRef(info);
                    return name;
                }
                if (fallback.empty()) {
                    fallback = name;
                }
            }
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        env->DeleteLocalRef(info);
    }
    return fallback;
}

struct AnnexBNal {
    std::vector<uint8_t> data;
    uint8_t type = 0;
};

std::vector<AnnexBNal> splitAnnexB(const uint8_t* data, size_t size) {
    std::vector<AnnexBNal> nals;
    size_t position = 0;
    while (position + 3 <= size) {
        size_t startCodeLength = 0;
        if (data[position] == 0 && data[position + 1] == 0) {
            if (data[position + 2] == 1) {
                startCodeLength = 3;
            } else if (position + 4 <= size && data[position + 3] == 1) {
                startCodeLength = 4;
            }
        }
        if (startCodeLength == 0) {
            ++position;
            continue;
        }
        const size_t start = position + startCodeLength;
        size_t end = start;
        bool foundNext = false;
        while (end + 3 <= size) {
            if (data[end] == 0 && data[end + 1] == 0 &&
                (data[end + 2] == 1 ||
                 (end + 4 <= size && data[end + 2] == 0 && data[end + 3] == 1))) {
                foundNext = true;
                break;
            }
            ++end;
        }
        if (!foundNext) {
            end = size;
        }
        if (end > start) {
            AnnexBNal nal;
            nal.data.assign(data + start, data + end);
            if (nal.data.size() >= 2) {
                nal.type = static_cast<uint8_t>((nal.data[0] & 0x7Eu) >> 1u);
            }
            nals.push_back(std::move(nal));
        }
        position = end;
    }
    return nals;
}

std::vector<uint8_t> removeEmulationPrevention(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size);
    int zeros = 0;
    for (size_t index = 0; index < size; ++index) {
        if (zeros == 2 && data[index] == 0x03 && index + 1 < size && data[index + 1] <= 0x03) {
            zeros = 0;
            continue;
        }
        out.push_back(data[index]);
        zeros = data[index] == 0 ? zeros + 1 : 0;
    }
    return out;
}

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    uint32_t bits(int count) {
        uint32_t value = 0;
        for (int index = 0; index < count; ++index) {
            if (position_ >= size_ * 8u) {
                return value;
            }
            value = (value << 1u) |
                    ((data_[position_ / 8u] >> (7u - (position_ % 8u))) & 1u);
            ++position_;
        }
        return value;
    }

    uint32_t ue() {
        int zeros = 0;
        while (bits(1) == 0) {
            if (++zeros > 32) {
                return 0;
            }
        }
        return zeros == 0 ? 0u : ((1u << zeros) - 1u) + bits(zeros);
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t position_ = 0;
};

std::vector<uint8_t> buildAvcConfig(const uint8_t* data, size_t size) {
    const std::vector<AnnexBNal> nals = splitAnnexB(data, size);
    const AnnexBNal* sps = nullptr;
    std::vector<const AnnexBNal*> pps;
    for (const AnnexBNal& nal : nals) {
        const uint8_t type = static_cast<uint8_t>(nal.data[0] & 0x1Fu);
        if (type == 7 && sps == nullptr && nal.data.size() >= 4) {
            sps = &nal;
        } else if (type == 8) {
            pps.push_back(&nal);
        }
    }
    if (sps == nullptr || pps.empty() || sps->data.size() < 4) {
        return {};
    }
    const std::vector<uint8_t> rbsp = removeEmulationPrevention(sps->data.data(), sps->data.size());
    if (rbsp.size() < 4) {
        return {};
    }
    std::vector<uint8_t> out;
    out.push_back(1);
    out.insert(out.end(), rbsp.begin() + 1, rbsp.begin() + 4);
    out.push_back(0xFF);
    out.push_back(0xE1);
    out.push_back(static_cast<uint8_t>(sps->data.size() >> 8));
    out.push_back(static_cast<uint8_t>(sps->data.size()));
    out.insert(out.end(), sps->data.begin(), sps->data.end());
    out.push_back(static_cast<uint8_t>(pps.size()));
    for (const AnnexBNal* nal : pps) {
        out.push_back(static_cast<uint8_t>(nal->data.size() >> 8));
        out.push_back(static_cast<uint8_t>(nal->data.size()));
        out.insert(out.end(), nal->data.begin(), nal->data.end());
    }
    return out;
}

std::vector<uint8_t> buildHvcConfig(const uint8_t* data, size_t size) {
    const std::vector<AnnexBNal> nals = splitAnnexB(data, size);
    const AnnexBNal* vps = nullptr;
    const AnnexBNal* sps = nullptr;
    std::vector<const AnnexBNal*> pps;
    for (const AnnexBNal& nal : nals) {
        if (nal.type == 32 && vps == nullptr) {
            vps = &nal;
        } else if (nal.type == 33 && sps == nullptr) {
            sps = &nal;
        } else if (nal.type == 34) {
            pps.push_back(&nal);
        }
    }
    if (sps == nullptr || sps->data.size() < 30) {
        return {};
    }
    const std::vector<uint8_t> rbsp = removeEmulationPrevention(sps->data.data(), sps->data.size());
    if (rbsp.size() < 30) {
        return {};
    }

    BitReader reader(rbsp.data() + 2, rbsp.size() - 2);
    reader.bits(4);
    const uint32_t maxSubLayersMinusOne = reader.bits(3);
    reader.bits(1);
    const uint32_t ptl = reader.bits(8);
    std::vector<uint8_t> compatibility;
    for (int index = 0; index < 4; ++index) {
        compatibility.push_back(static_cast<uint8_t>(reader.bits(8)));
    }
    std::vector<uint8_t> constraints;
    for (int index = 0; index < 6; ++index) {
        constraints.push_back(static_cast<uint8_t>(reader.bits(8)));
    }
    const uint32_t level = reader.bits(8);
    reader.ue();
    const uint32_t chromaFormat = reader.ue();
    if (chromaFormat == 3) {
        reader.bits(1);
    }
    reader.ue();
    reader.ue();
    if (reader.bits(1) != 0) {
        reader.ue();
        reader.ue();
        reader.ue();
        reader.ue();
    }
    const uint32_t lumaDepth = reader.ue();
    const uint32_t chromaDepth = reader.ue();

    std::vector<uint8_t> out;
    out.push_back(1);
    out.push_back(static_cast<uint8_t>(((ptl >> 6u) & 0x3u) << 6u |
                                       ((ptl >> 5u) & 1u) << 5u |
                                       (ptl & 0x1Fu)));
    out.insert(out.end(), compatibility.begin(), compatibility.end());
    out.insert(out.end(), constraints.begin(), constraints.end());
    out.push_back(static_cast<uint8_t>(level));
    out.push_back(0xF0);
    out.push_back(0x00);
    out.push_back(0x3F);
    out.push_back(static_cast<uint8_t>(0x3Fu | (chromaFormat & 0x3u)));
    out.push_back(static_cast<uint8_t>(0x1Fu | (lumaDepth & 0x7u)));
    out.push_back(static_cast<uint8_t>(0x1Fu | (chromaDepth & 0x7u)));
    out.push_back(0);
    out.push_back(0);
    out.push_back(static_cast<uint8_t>(((std::min<uint32_t>(maxSubLayersMinusOne + 1u, 7u)) << 3u) | 3u));

    std::vector<const AnnexBNal*> arrays[3];
    arrays[0].push_back(vps);
    arrays[1].push_back(sps);
    for (const AnnexBNal* nal : pps) {
        arrays[2].push_back(nal);
    }
    uint8_t arrayCount = 0;
    for (const auto& group : arrays) {
        if (!group.empty() && group.front() != nullptr) {
            ++arrayCount;
        }
    }
    out.push_back(arrayCount);
    const uint8_t types[3] = {32, 33, 34};
    for (int index = 0; index < 3; ++index) {
        if (arrays[index].empty() || arrays[index].front() == nullptr) {
            continue;
        }
        out.push_back(types[index]);
        out.push_back(static_cast<uint8_t>(arrays[index].size() >> 8));
        out.push_back(static_cast<uint8_t>(arrays[index].size()));
        for (const AnnexBNal* nal : arrays[index]) {
            out.push_back(static_cast<uint8_t>(nal->data.size() >> 8));
            out.push_back(static_cast<uint8_t>(nal->data.size()));
            out.insert(out.end(), nal->data.begin(), nal->data.end());
        }
    }
    return out;
}

std::vector<uint8_t> extractAsc(const uint8_t* data, size_t size) {
    size_t start = 0;
    while (start < size && data[start] == 0) {
        ++start;
    }
    if (start < size && data[start] == 1) {
        ++start;
    }
    if (start >= size) {
        return {};
    }
    return std::vector<uint8_t>(data + start, data + size);
}

bool getBuffer(AMediaFormat* format, const char* key, std::vector<uint8_t>* out) {
    void* data = nullptr;
    size_t size = 0;
    if (format == nullptr || !AMediaFormat_getBuffer(format, key, &data, &size) ||
        data == nullptr || size == 0) {
        return false;
    }
    out->assign(static_cast<const uint8_t*>(data),
                static_cast<const uint8_t*>(data) + size);
    return true;
}

void annexBToLengthPrefixed(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    size_t position = 0;
    while (position + 3 <= size) {
        if (data[position] != 0 || data[position + 1] != 0) {
            ++position;
            continue;
        }
        size_t startCodeLength = 0;
        if (data[position + 2] == 1) {
            startCodeLength = 3;
        } else if (position + 4 <= size && data[position + 3] == 1) {
            startCodeLength = 4;
        }
        if (startCodeLength == 0) {
            ++position;
            continue;
        }
        const size_t start = position + startCodeLength;
        size_t end = start;
        bool foundNext = false;
        while (end + 3 <= size) {
            if (data[end] == 0 && data[end + 1] == 0 &&
                (data[end + 2] == 1 ||
                 (end + 4 <= size && data[end + 2] == 0 && data[end + 3] == 1))) {
                foundNext = true;
                break;
            }
            ++end;
        }
        if (!foundNext) {
            end = size;
        }
        const uint32_t length = static_cast<uint32_t>(end - start);
        out.push_back(static_cast<uint8_t>(length >> 24));
        out.push_back(static_cast<uint8_t>(length >> 16));
        out.push_back(static_cast<uint8_t>(length >> 8));
        out.push_back(static_cast<uint8_t>(length));
        out.insert(out.end(), data + start, data + end);
        position = end;
    }
}

}  // namespace

MediaEncoder::~MediaEncoder() {
    cleanupAndClose();
}

void MediaEncoder::cleanupAndClose() {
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

bool MediaEncoder::createEgl(std::string* error) {
    ANativeWindow* window = nullptr;
    if (AMediaCodec_createInputSurface(videoCodec_, &window) != AMEDIA_OK || window == nullptr) {
        if (error != nullptr) {
            *error = "AMediaCodec_createInputSurface failed";
        }
        return false;
    }
    encoderWindow_ = window;
    ANativeWindow_setBuffersGeometry(encoderWindow_, width_, height_, WINDOW_FORMAT_RGBA_8888);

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
                        bool forceAvc, std::string* error) {
    cleanupAndClose();
    width_ = width;
    height_ = height;
    fps_ = fps;
    frameDurationUs_ = fps > 0 ? 1000000LL / fps : 16666;
    hevcTooSlow_ = false;
    slowFrames_ = 0;
    writerStarted_ = false;
    videoEos_ = false;
    mainEos_ = false;
    subEos_ = false;
    pendingVideo_.clear();
    mainAudio_.clear();
    subAudio_.clear();
    videoConfig_.clear();
    audioConfig_.clear();

    if (!writer_.open(path)) {
        if (error != nullptr) {
            *error = "Fmp4Writer open failed";
        }
        return false;
    }

    std::string name;
    if (!forceAvc) {
        name = findHardwareEncoder(env, "video/hevc", width, height, fps);
    }
    codec_ = name.empty() ? VideoCodec::Avc : VideoCodec::Hevc;
    if (codec_ == VideoCodec::Avc) {
        name = findHardwareEncoder(env, "video/avc", width, height, fps);
    }
    if (name.empty()) {
        if (error != nullptr) {
            *error = "no hardware video encoder available";
        }
        writer_.finish();
        return false;
    }
    PSCAM_LOG("video encoder: %s (%s)", name.c_str(),
              codec_ == VideoCodec::Hevc ? "hevc" : "avc");

    AMediaFormat* videoFormat = AMediaFormat_new();
    AMediaFormat_setString(videoFormat, AMEDIAFORMAT_KEY_MIME,
                           codec_ == VideoCodec::Hevc ? "video/hevc" : "video/avc");
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_COLOR_FORMAT, kColorFormatSurface);
    AMediaFormat_setInt32(videoFormat, AMEDIAFORMAT_KEY_BIT_RATE,
                          kVideoBitRateBase * (width * height) / (2560 * 800));
    videoCodec_ = AMediaCodec_createCodecByName(name.c_str());
    if (videoCodec_ == nullptr ||
        AMediaCodec_configure(videoCodec_, videoFormat, nullptr, nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK) {
        AMediaFormat_delete(videoFormat);
        if (error != nullptr) {
            *error = "hardware video encoder configure failed";
        }
        cleanupAndClose();
        return false;
    }
    AMediaFormat_delete(videoFormat);

    if (!createEgl(error) || AMediaCodec_start(videoCodec_) != AMEDIA_OK) {
        if (error != nullptr && eglDisplay_ == EGL_NO_DISPLAY) {
            *error = "EGL setup failed";
        }
        cleanupAndClose();
        return false;
    }

    AMediaFormat* audioFormat = AMediaFormat_new();
    AMediaFormat_setString(audioFormat, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(audioFormat, AMEDIAFORMAT_KEY_SAMPLE_RATE, 48000);
    AMediaFormat_setInt32(audioFormat, AMEDIAFORMAT_KEY_CHANNEL_COUNT, 2);
    AMediaFormat_setInt32(audioFormat, AMEDIAFORMAT_KEY_AAC_PROFILE, kAacProfileLc);
    AMediaFormat_setInt32(audioFormat, AMEDIAFORMAT_KEY_BIT_RATE, kAacBitRate);
    mainCodec_ = AMediaCodec_createEncoderByType("audio/mp4a-latm");
    subCodec_ = AMediaCodec_createEncoderByType("audio/mp4a-latm");
    const bool configured =
        mainCodec_ != nullptr && subCodec_ != nullptr &&
        AMediaCodec_configure(mainCodec_, audioFormat, nullptr, nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK &&
        AMediaCodec_configure(subCodec_, audioFormat, nullptr, nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK;
    AMediaFormat_delete(audioFormat);
    const bool started = configured && AMediaCodec_start(mainCodec_) == AMEDIA_OK &&
                         AMediaCodec_start(subCodec_) == AMEDIA_OK;
    if (!started) {
        if (error != nullptr) {
            *error = "AAC encoder start failed";
        }
        cleanupAndClose();
        return false;
    }
    drain(mainCodec_, 1);
    drain(subCodec_, 2);
    return true;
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

bool MediaEncoder::encodeVideo(const uint8_t* yuyv, int64_t ptsUs) {
    if (yuyv == nullptr) {
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    const bool rendered = renderToEncoder(yuyv, ptsUs);
    const int64_t elapsedUs = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count());
    if (codec_ == VideoCodec::Hevc && !hevcTooSlow_) {
        if (elapsedUs > frameDurationUs_ * 2) {
            if (++slowFrames_ >= 15) {
                hevcTooSlow_ = true;
                PSCAM_LOG("HEVC encoder cannot keep up at %d fps", fps_);
            }
        } else {
            slowFrames_ = 0;
        }
    }
    drain(videoCodec_, 0);
    return rendered;
}

void MediaEncoder::maybeStartWriter() {
    if (writerStarted_ || videoConfig_.empty() || audioConfig_.empty()) {
        return;
    }
    writerStarted_ = writer_.start(videoConfig_, audioConfig_, codec_,
                                   width_, height_, fps_);
    if (writerStarted_) {
        PSCAM_LOG("fMP4 writer started: %s", codec_ == VideoCodec::Hevc ? "hevc" : "avc");
    }
}

void MediaEncoder::flushFragment() {
    maybeStartWriter();
    if (!writerStarted_ ||
        (pendingVideo_.empty() && mainAudio_.empty() && subAudio_.empty())) {
        return;
    }

    std::vector<MediaSample> video;
    for (size_t index = 0; index < pendingVideo_.size(); ++index) {
        MediaSample sample = pendingVideo_[index];
        if (sample.durationUs <= 0) {
            sample.durationUs = index + 1 < pendingVideo_.size()
                ? pendingVideo_[index + 1].decodeTimeUs - sample.decodeTimeUs
                : frameDurationUs_;
        }
        video.push_back(std::move(sample));
    }

    auto audioSamples = [](const std::deque<AudioSample>& queue) {
        std::vector<MediaSample> samples;
        for (size_t index = 0; index < queue.size(); ++index) {
            MediaSample sample;
            sample.data = queue[index].data;
            sample.decodeTimeUs = queue[index].ptsUs;
            sample.durationUs = index + 1 < queue.size()
                ? queue[index + 1].ptsUs - queue[index].ptsUs
                : kAacFrameDurationUs;
            sample.sync = true;
            samples.push_back(std::move(sample));
        }
        return samples;
    };

    writer_.writeSample(video, audioSamples(mainAudio_), audioSamples(subAudio_));
    pendingVideo_.clear();
    mainAudio_.clear();
    subAudio_.clear();
}

void MediaEncoder::drain(AMediaCodec* codec, int stream) {
    if (codec == nullptr) {
        return;
    }
    for (int attempt = 0; attempt < 32; ++attempt) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* format = AMediaCodec_getOutputFormat(codec);
            if (stream == 0) {
                std::vector<uint8_t> csd;
                if (getBuffer(format, AMEDIAFORMAT_KEY_CSD_0, &csd)) {
                    videoConfig_ = codec_ == VideoCodec::Hevc
                        ? buildHvcConfig(csd.data(), csd.size())
                        : buildAvcConfig(csd.data(), csd.size());
                }
            } else if (audioConfig_.empty()) {
                std::vector<uint8_t> csd;
                if (getBuffer(format, AMEDIAFORMAT_KEY_CSD_0, &csd)) {
                    audioConfig_ = extractAsc(csd.data(), csd.size());
                }
            }
            AMediaFormat_delete(format);
            maybeStartWriter();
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
            const uint8_t* data = buffer + info.offset;
            const size_t size = static_cast<size_t>(info.size);
            if (stream == 0) {
                if (!pendingVideo_.empty()) {
                    const int64_t duration = info.presentationTimeUs -
                                             pendingVideo_.back().decodeTimeUs;
                    pendingVideo_.back().durationUs = std::max<int64_t>(1, duration);
                }
                flushFragment();
                MediaSample sample;
                annexBToLengthPrefixed(data, size, sample.data);
                sample.decodeTimeUs = info.presentationTimeUs;
                sample.sync = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;
                if (!sample.data.empty()) {
                    pendingVideo_.push_back(std::move(sample));
                }
            } else {
                AudioSample sample;
                sample.data.assign(data, data + size);
                sample.ptsUs = info.presentationTimeUs;
                if (stream == 1) {
                    mainAudio_.push_back(std::move(sample));
                } else {
                    subAudio_.push_back(std::move(sample));
                }
            }
        }
        AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
    }
}

bool MediaEncoder::encodeAudio(bool main, const int16_t* pcm, size_t frames, int64_t ptsUs) {
    AMediaCodec* codec = main ? mainCodec_ : subCodec_;
    if (codec == nullptr || pcm == nullptr) {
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
    drain(main ? mainCodec_ : subCodec_, main ? 1 : 2);
    return true;
}

bool MediaEncoder::finish() {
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

    for (int attempt = 0; attempt < 128; ++attempt) {
        drain(videoCodec_, 0);
        drain(mainCodec_, 1);
        drain(subCodec_, 2);
    }
    flushFragment();
    writer_.finish();
    writerStarted_ = false;
    releaseEgl();
    return true;
}

}  // namespace pscam
