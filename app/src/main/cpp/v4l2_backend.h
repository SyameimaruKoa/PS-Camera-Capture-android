#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pscam {

struct V4L2Frame {
    std::vector<uint8_t> data;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t timestampUs = 0;
};

class V4L2Backend {
public:
    ~V4L2Backend();

    bool open(const std::string& path, std::string* error);
    bool configure(uint32_t width, uint32_t height, uint32_t fps, std::string* error);
    bool start(std::string* error);
    bool nextFrame(V4L2Frame* frame, std::string* error);
    void stop();
    void close();

private:
    int fd_ = -1;
    std::vector<void*> buffers_;
    std::vector<size_t> lengths_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool started_ = false;
};

}  // namespace pscam
