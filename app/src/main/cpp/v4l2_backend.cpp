#include "v4l2_backend.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace pscam {

namespace {

bool ioctlRetry(int fd, unsigned long request, void* argument, std::string* error) {
    int result = -1;
    do {
        result = ::ioctl(fd, request, argument);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        if (error != nullptr) {
            *error = std::string("V4L2 ioctl failed: ") + std::strerror(errno);
        }
        return false;
    }
    return true;
}

void setControl(int fd, uint32_t id, int value) {
    struct v4l2_control control{};
    control.id = id;
    control.value = value;
    ::ioctl(fd, VIDIOC_S_CTRL, &control);
}

void setControlToMax(int fd, uint32_t id) {
    struct v4l2_queryctrl query{};
    query.id = id;
    if (::ioctl(fd, VIDIOC_QUERYCTRL, &query) != 0) {
        return;
    }
    setControl(fd, id, query.maximum);
}

}  // namespace

V4L2Backend::~V4L2Backend() {
    close();
}

bool V4L2Backend::open(const std::string& path, std::string* error) {
    close();
    fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        if (error != nullptr) {
            *error = "cannot open " + path + ": " + std::strerror(errno);
        }
        return false;
    }

    struct v4l2_capability capability{};
    if (!ioctlRetry(fd_, VIDIOC_QUERYCAP, &capability, error)) {
        close();
        return false;
    }
    const uint32_t required = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
    if ((capability.capabilities & required) != required) {
        if (error != nullptr) {
            *error = "device is not a streaming capture device";
        }
        close();
        return false;
    }
    return true;
}

bool V4L2Backend::configure(uint32_t width, uint32_t height, uint32_t fps, std::string* error) {
    if (fd_ < 0) {
        if (error != nullptr) {
            *error = "V4L2 device not open";
        }
        return false;
    }

    struct v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    format.fmt.pix.width = width;
    format.fmt.pix.height = height;
    format.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    format.fmt.pix.field = V4L2_FIELD_NONE;
    if (!ioctlRetry(fd_, VIDIOC_S_FMT, &format, error)) {
        return false;
    }
    if (format.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV) {
        if (error != nullptr) {
            *error = "driver rejected YUYV format";
        }
        return false;
    }
    width_ = format.fmt.pix.width;
    height_ = format.fmt.pix.height;

    struct v4l2_streamparm parm{};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = fps;
    ioctlRetry(fd_, VIDIOC_S_PARM, &parm, nullptr);

    setControl(fd_, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
    setControl(fd_, V4L2_CID_EXPOSURE_ABSOLUTE, 1000);
    setControl(fd_, V4L2_CID_BRIGHTNESS, 4);
    setControl(fd_, V4L2_CID_GAIN, 4);
    return true;
}

bool V4L2Backend::start(std::string* error) {
    if (fd_ < 0 || started_) {
        if (error != nullptr) {
            *error = "V4L2 device not open or already started";
        }
        return false;
    }

    constexpr uint32_t kBufferCount = 16;
    struct v4l2_requestbuffers request{};
    request.count = kBufferCount;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (!ioctlRetry(fd_, VIDIOC_REQBUFS, &request, error)) {
        return false;
    }

    buffers_.clear();
    lengths_.clear();
    for (uint32_t index = 0; index < request.count; ++index) {
        struct v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        if (!ioctlRetry(fd_, VIDIOC_QUERYBUF, &buffer, error)) {
            stop();
            return false;
        }
        void* memory = ::mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE,
                              MAP_SHARED, fd_, static_cast<off_t>(buffer.m.offset));
        if (memory == MAP_FAILED) {
            if (error != nullptr) {
                *error = std::string("mmap failed: ") + std::strerror(errno);
            }
            stop();
            return false;
        }
        buffers_.push_back(memory);
        lengths_.push_back(buffer.length);
    }

    for (uint32_t index = 0; index < buffers_.size(); ++index) {
        struct v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        if (!ioctlRetry(fd_, VIDIOC_QBUF, &buffer, error)) {
            stop();
            return false;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (!ioctlRetry(fd_, VIDIOC_STREAMON, &type, error)) {
        stop();
        return false;
    }
    started_ = true;
    return true;
}

bool V4L2Backend::nextFrame(V4L2Frame* frame, std::string* error) {
    if (!started_ || frame == nullptr) {
        if (error != nullptr) {
            *error = "V4L2 streaming not active";
        }
        return false;
    }

    struct v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    if (!ioctlRetry(fd_, VIDIOC_DQBUF, &buffer, error)) {
        return false;
    }
    if (buffer.index >= buffers_.size()) {
        if (error != nullptr) {
            *error = "invalid V4L2 buffer index";
        }
        return false;
    }

    const uint8_t* source = static_cast<const uint8_t*>(buffers_[buffer.index]);
    frame->data.assign(source, source + buffer.bytesused);
    frame->width = width_;
    frame->height = height_;
    frame->timestampUs = static_cast<uint64_t>(buffer.timestamp.tv_sec) * 1000000ull +
                         static_cast<uint64_t>(buffer.timestamp.tv_usec);

    struct v4l2_buffer requeue{};
    requeue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    requeue.memory = V4L2_MEMORY_MMAP;
    requeue.index = buffer.index;
    ioctlRetry(fd_, VIDIOC_QBUF, &requeue, nullptr);
    return true;
}

bool V4L2Backend::queryControls(std::vector<V4L2ControlInfo>* controls, std::string* error) {
    if (fd_ < 0 || controls == nullptr) {
        if (error != nullptr) {
            *error = "V4L2 device not open";
        }
        return false;
    }
    controls->clear();
    uint32_t nextId = V4L2_CTRL_FLAG_NEXT_CTRL;
    while (true) {
        struct v4l2_queryctrl query{};
        query.id = nextId;
        if (::ioctl(fd_, VIDIOC_QUERYCTRL, &query) != 0) {
            break;
        }
        if ((query.flags & V4L2_CTRL_FLAG_DISABLED) == 0 &&
            query.type != V4L2_CTRL_TYPE_BUTTON) {
            V4L2ControlInfo info;
            info.id = query.id;
            info.name = reinterpret_cast<const char*>(query.name);
            info.minimum = query.minimum;
            info.maximum = query.maximum;
            info.step = query.step > 0 ? query.step : 1;
            info.defaultValue = query.default_value;
            struct v4l2_control control{};
            control.id = query.id;
            if (::ioctl(fd_, VIDIOC_G_CTRL, &control) == 0) {
                info.value = control.value;
            } else {
                info.value = query.default_value;
            }
            controls->push_back(info);
        }
        nextId = query.id | V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    return true;
}

bool V4L2Backend::setControlValue(uint32_t id, int32_t value, std::string* error) {
    if (fd_ < 0) {
        if (error != nullptr) {
            *error = "V4L2 device not open";
        }
        return false;
    }
    struct v4l2_control control{};
    control.id = id;
    control.value = value;
    if (!ioctlRetry(fd_, VIDIOC_S_CTRL, &control, error)) {
        return false;
    }
    return true;
}

void V4L2Backend::wake() {
    if (fd_ >= 0 && started_) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctlRetry(fd_, VIDIOC_STREAMOFF, &type, nullptr);
        started_ = false;
    }
}

void V4L2Backend::stop() {
    if (fd_ >= 0 && started_) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctlRetry(fd_, VIDIOC_STREAMOFF, &type, nullptr);
        started_ = false;
    }
    for (size_t index = 0; index < buffers_.size(); ++index) {
        if (buffers_[index] != nullptr && buffers_[index] != MAP_FAILED) {
            ::munmap(buffers_[index], lengths_[index]);
        }
    }
    buffers_.clear();
    lengths_.clear();
}

void V4L2Backend::close() {
    stop();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

}  // namespace pscam
