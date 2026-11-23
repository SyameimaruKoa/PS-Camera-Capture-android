#include "fmp4_writer.h"

#include <algorithm>

namespace pscam {

namespace {

constexpr int64_t kTimescale = 1000000;
constexpr int kVideoTrackId = 1;
constexpr int kMainAudioTrackId = 2;
constexpr int kSubAudioTrackId = 3;
constexpr int kNextTrackId = 4;

void appendU16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void appendU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void appendU64(std::vector<uint8_t>& out, uint64_t value) {
    appendU32(out, static_cast<uint32_t>(value >> 32));
    appendU32(out, static_cast<uint32_t>(value));
}

void appendAscii(std::vector<uint8_t>& out, const char* text) {
    while (*text != '\0') {
        out.push_back(static_cast<uint8_t>(*text++));
    }
}

std::vector<uint8_t> box(const char* type, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> result;
    result.reserve(8 + body.size());
    appendU32(result, static_cast<uint32_t>(8 + body.size()));
    appendAscii(result, type);
    result.insert(result.end(), body.begin(), body.end());
    return result;
}

std::vector<uint8_t> fullBox(const char* type, uint8_t version, uint32_t flags,
                             const std::vector<uint8_t>& body) {
    std::vector<uint8_t> content;
    content.reserve(4 + body.size());
    content.push_back(version);
    content.push_back(static_cast<uint8_t>(flags >> 16));
    content.push_back(static_cast<uint8_t>(flags >> 8));
    content.push_back(static_cast<uint8_t>(flags));
    content.insert(content.end(), body.begin(), body.end());
    return box(type, content);
}

std::vector<uint8_t> matrix() {
    std::vector<uint8_t> result;
    appendU32(result, 0x00010000);
    appendU32(result, 0);
    appendU32(result, 0);
    appendU32(result, 0);
    appendU32(result, 0x00010000);
    appendU32(result, 0);
    appendU32(result, 0);
    appendU32(result, 0);
    appendU32(result, 0x40000000);
    return result;
}

void writeAll(std::FILE* file, const std::vector<uint8_t>& data) {
    if (file != nullptr && !data.empty()) {
        std::fwrite(data.data(), 1, data.size(), file);
    }
}

}  // namespace

Fmp4Writer::~Fmp4Writer() {
    finish();
}

bool Fmp4Writer::open(const std::string& path) {
    finish();
    file_ = std::fopen(path.c_str(), "wb");
    if (file_ == nullptr) {
        return false;
    }
    writeOffset_ = 0;
    fragmentNumber_ = 0;
    fragmentOffsets_.clear();
    fragmentTimes_.clear();
    started_ = false;
    return true;
}

bool Fmp4Writer::start(const std::vector<uint8_t>& videoConfig,
                       const std::vector<uint8_t>& mainAudioConfig,
                       const std::vector<uint8_t>& subAudioConfig,
                       int width, int height, int fps) {
    if (file_ == nullptr || started_) {
        return false;
    }
    videoConfig_ = videoConfig;
    mainAudioConfig_ = mainAudioConfig;
    subAudioConfig_ = subAudioConfig;
    width_ = width;
    height_ = height;
    frameDurationUs_ = fps > 0 ? 1000000LL / fps : 16666;
    audioDecodeUs_ = 0;

    std::vector<uint8_t> ftypBody;
    appendAscii(ftypBody, "isom");
    appendU32(ftypBody, 0);
    appendAscii(ftypBody, "isomiso2avc1mp41");
    writeAll(file_, box("ftyp", ftypBody));

    const std::vector<uint8_t> moov = buildHeadMoov();
    writeAll(file_, moov);
    writeOffset_ = static_cast<int64_t>(28 + ftypBody.size()) +
                   static_cast<int64_t>(moov.size());
    std::fflush(file_);
    started_ = true;
    return true;
}

std::vector<uint8_t> Fmp4Writer::buildHeadMoov() const {
    std::vector<uint8_t> mvhdBody;
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, static_cast<uint32_t>(kTimescale));
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, 0x00010000);
    appendU16(mvhdBody, 0x0100);
    appendU16(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    const std::vector<uint8_t> identity = matrix();
    mvhdBody.insert(mvhdBody.end(), identity.begin(), identity.end());
    mvhdBody.resize(mvhdBody.size() + 24, 0);
    appendU32(mvhdBody, kNextTrackId);

    std::vector<uint8_t> trexVideo;
    appendU32(trexVideo, kVideoTrackId);
    appendU32(trexVideo, 1);
    appendU32(trexVideo, 0);
    appendU32(trexVideo, 0);
    appendU32(trexVideo, 0);
    auto makeTrex = [](int id) {
        std::vector<uint8_t> body;
        appendU32(body, static_cast<uint32_t>(id));
        appendU32(body, 1);
        appendU32(body, 0);
        appendU32(body, 0);
        appendU32(body, 0);
        return fullBox("trex", 0, 0, body);
    };
    std::vector<uint8_t> mvexBody = fullBox("trex", 0, 0, trexVideo);
    for (int id : {kMainAudioTrackId, kSubAudioTrackId}) {
        const std::vector<uint8_t> entry = makeTrex(id);
        mvexBody.insert(mvexBody.end(), entry.begin(), entry.end());
    }

    std::vector<uint8_t> moovBody = fullBox("mvhd", 0, 0, mvhdBody);
    const std::vector<uint8_t> videoTrak =
        buildTrak(kVideoTrackId, "vide", buildVideoSampleEntry());
    const std::vector<uint8_t> audioEntry = buildAudioSampleEntry();
    const std::vector<uint8_t> mainTrak = buildTrak(kMainAudioTrackId, "soun", audioEntry);
    const std::vector<uint8_t> subTrak = buildTrak(kSubAudioTrackId, "soun", audioEntry);
    const std::vector<uint8_t> mvex = box("mvex", mvexBody);
    moovBody.insert(moovBody.end(), videoTrak.begin(), videoTrak.end());
    moovBody.insert(moovBody.end(), mainTrak.begin(), mainTrak.end());
    moovBody.insert(moovBody.end(), subTrak.begin(), subTrak.end());
    moovBody.insert(moovBody.end(), mvex.begin(), mvex.end());
    return box("moov", moovBody);
}

std::vector<uint8_t> Fmp4Writer::buildTrak(
    int id, const char* handler, const std::vector<uint8_t>& sampleEntry) const {
    std::vector<uint8_t> tkhdBody;
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, static_cast<uint32_t>(id));
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    for (int index = 0; index < 4; ++index) {
        appendU32(tkhdBody, 0);
    }
    const std::vector<uint8_t> identity = matrix();
    tkhdBody.insert(tkhdBody.end(), identity.begin(), identity.end());
    appendU32(tkhdBody, static_cast<uint32_t>(width_) << 16);
    appendU32(tkhdBody, static_cast<uint32_t>(height_) << 16);

    std::vector<uint8_t> mdhdBody;
    appendU32(mdhdBody, 0);
    appendU32(mdhdBody, 0);
    appendU32(mdhdBody, static_cast<uint32_t>(kTimescale));
    appendU32(mdhdBody, 0);
    appendU16(mdhdBody, 0x55c4);
    appendU16(mdhdBody, 0);

    std::vector<uint8_t> hdlrBody;
    appendU32(hdlrBody, 0);
    appendAscii(hdlrBody, handler);
    appendU32(hdlrBody, 0);
    appendU32(hdlrBody, 0);
    appendU32(hdlrBody, 0);
    hdlrBody.push_back(0);

    std::vector<uint8_t> stsdBody;
    appendU32(stsdBody, 1);
    stsdBody.insert(stsdBody.end(), sampleEntry.begin(), sampleEntry.end());

    std::vector<uint8_t> stblBody = fullBox("stsd", 0, 0, stsdBody);
    std::vector<uint8_t> empty32(4, 0);
    const std::vector<uint8_t> sttsBox = fullBox("stts", 0, 0, empty32);
    const std::vector<uint8_t> stscBox = fullBox("stsc", 0, 0, empty32);
    std::vector<uint8_t> empty8(8, 0);
    const std::vector<uint8_t> stszBox = fullBox("stsz", 0, 0, empty8);
    const std::vector<uint8_t> stcoBox = fullBox("stco", 0, 0, empty32);
    for (const std::vector<uint8_t>* boxData : {&sttsBox, &stscBox, &stszBox, &stcoBox}) {
        stblBody.insert(stblBody.end(), boxData->begin(), boxData->end());
    }

    std::vector<uint8_t> headerBody;
    if (std::string(handler) == "vide") {
        appendU16(headerBody, 0);
        appendU16(headerBody, 0);
        appendU16(headerBody, 0);
        appendU16(headerBody, 0);
    } else {
        appendU16(headerBody, 0);
        appendU16(headerBody, 0);
    }
    const char* headerType = std::string(handler) == "vide" ? "vmhd" : "smhd";

    std::vector<uint8_t> drefBody;
    appendU32(drefBody, 1);
    const std::vector<uint8_t> urlBody;
    const std::vector<uint8_t> urlBox = fullBox("url ", 0, 1, urlBody);
    drefBody.insert(drefBody.end(), urlBox.begin(), urlBox.end());

    std::vector<uint8_t> minfBody = fullBox(headerType, 0, 0, headerBody);
    const std::vector<uint8_t> dinf = box("dinf", fullBox("dref", 0, 0, drefBody));
    const std::vector<uint8_t> stbl = box("stbl", stblBody);
    minfBody.insert(minfBody.end(), dinf.begin(), dinf.end());
    minfBody.insert(minfBody.end(), stbl.begin(), stbl.end());

    std::vector<uint8_t> mdiaBody = fullBox("mdhd", 0, 0, mdhdBody);
    const std::vector<uint8_t> hdlr = fullBox("hdlr", 0, 0, hdlrBody);
    const std::vector<uint8_t> minf = box("minf", minfBody);
    mdiaBody.insert(mdiaBody.end(), hdlr.begin(), hdlr.end());
    mdiaBody.insert(mdiaBody.end(), minf.begin(), minf.end());

    std::vector<uint8_t> trakBody = fullBox("tkhd", 0, 3, tkhdBody);
    const std::vector<uint8_t> mdia = box("mdia", mdiaBody);
    trakBody.insert(trakBody.end(), mdia.begin(), mdia.end());
    return box("trak", trakBody);
}

std::vector<uint8_t> Fmp4Writer::buildVideoSampleEntry() const {
    std::vector<uint8_t> body(6, 0);
    appendU16(body, 1);
    body.resize(body.size() + 16, 0);
    appendU16(body, static_cast<uint16_t>(width_));
    appendU16(body, static_cast<uint16_t>(height_));
    appendU32(body, 0x00480000);
    appendU32(body, 0x00480000);
    appendU32(body, 0);
    appendU16(body, 1);
    body.resize(body.size() + 32, 0);
    appendU16(body, 0x0018);
    appendU16(body, 0xffff);
    if (!videoConfig_.empty()) {
        const std::vector<uint8_t> hvcC = box("hvcC", videoConfig_);
        body.insert(body.end(), hvcC.begin(), hvcC.end());
    }
    return box("hvc1", body);
}

std::vector<uint8_t> Fmp4Writer::buildAudioSampleEntry() const {
    std::vector<uint8_t> body(6, 0);
    appendU16(body, 1);
    body.resize(body.size() + 8, 0);
    appendU16(body, 2);
    appendU16(body, 16);
    appendU16(body, 0);
    appendU16(body, 0);
    appendU32(body, 48000ULL << 16);
    const std::vector<uint8_t> esdsBody = {
        0x03, 0x19, 0x00, 0x01, 0x00,
        0x04, 0x13, 0x40, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x05, 0x02, 0x12, 0x10,
        0x06, 0x01, 0x02,
    };
    const std::vector<uint8_t> esds = fullBox("esds", 0, 0, esdsBody);
    body.insert(body.end(), esds.begin(), esds.end());
    return box("mp4a", body);
}

std::vector<uint8_t> Fmp4Writer::buildTraf(
    int id, int64_t decodeTime, int sampleSize, int64_t deltaUs,
    int dataOffset, bool key) const {
    std::vector<uint8_t> tfhdBody;
    appendU32(tfhdBody, static_cast<uint32_t>(id));
    std::vector<uint8_t> tfdtBody;
    appendU64(tfdtBody, static_cast<uint64_t>(decodeTime));

    std::vector<uint8_t> trunBody;
    appendU32(trunBody, 1);
    appendU32(trunBody, static_cast<uint32_t>(dataOffset));
    appendU32(trunBody, static_cast<uint32_t>(deltaUs));
    appendU32(trunBody, static_cast<uint32_t>(sampleSize));
    appendU32(trunBody, key ? 0x02000000 : 0x01010000);

    std::vector<uint8_t> trafBody = fullBox("tfhd", 0, 0x020000, tfhdBody);
    const std::vector<uint8_t> tfdt = fullBox("tfdt", 1, 0, tfdtBody);
    const std::vector<uint8_t> trun = fullBox("trun", 0, 0x000701, trunBody);
    trafBody.insert(trafBody.end(), tfdt.begin(), tfdt.end());
    trafBody.insert(trafBody.end(), trun.begin(), trun.end());
    return box("traf", trafBody);
}

bool Fmp4Writer::writeSample(const std::vector<uint8_t>& video,
                             const std::vector<uint8_t>& mainAudio,
                             const std::vector<uint8_t>& subAudio,
                             int64_t durationUs, int64_t audioDurationUs) {
    if (file_ == nullptr || !started_) {
        return false;
    }
    const int64_t baseDecode = fragmentNumber_ * frameDurationUs_;
    constexpr int kTrafSize = 76;
    constexpr int kMfhdSize = 16;
    int trafCount = 0;
    if (!video.empty()) ++trafCount;
    if (!mainAudio.empty()) ++trafCount;
    if (!subAudio.empty()) ++trafCount;
    const int moofSize = 8 + kMfhdSize + trafCount * kTrafSize;
    const int dataStart = moofSize + 8;

    std::vector<uint8_t> mfhdBody;
    appendU32(mfhdBody, static_cast<uint32_t>(fragmentNumber_));
    std::vector<uint8_t> moofBody = fullBox("mfhd", 0, 0, mfhdBody);
    int offset = dataStart;
    const auto appendTraf = [&](int id, const std::vector<uint8_t>& data,
                                bool key, int64_t sampleDuration, int64_t decodeTime) {
        if (data.empty()) {
            return;
        }
        const std::vector<uint8_t> traf = buildTraf(
            id, decodeTime, static_cast<int>(data.size()), sampleDuration, offset, key);
        moofBody.insert(moofBody.end(), traf.begin(), traf.end());
        offset += static_cast<int>(data.size());
    };
    appendTraf(kVideoTrackId, video, true, durationUs, baseDecode);
    appendTraf(kMainAudioTrackId, mainAudio, false, audioDurationUs, audioDecodeUs_);
    appendTraf(kSubAudioTrackId, subAudio, false, audioDurationUs, audioDecodeUs_);
    if (!mainAudio.empty() || !subAudio.empty()) {
        audioDecodeUs_ += audioDurationUs;
    }
    const std::vector<uint8_t> moof = box("moof", moofBody);

    std::vector<uint8_t> mdatHeader;
    const size_t mediaSize =
        8 + video.size() + mainAudio.size() + subAudio.size();
    appendU32(mdatHeader, static_cast<uint32_t>(mediaSize));
    appendAscii(mdatHeader, "mdat");

    fragmentOffsets_.push_back(writeOffset_);
    fragmentTimes_.push_back(baseDecode);
    writeOffset_ += static_cast<int64_t>(moof.size()) +
                    static_cast<int64_t>(mediaSize);

    writeAll(file_, moof);
    writeAll(file_, mdatHeader);
    writeAll(file_, video);
    writeAll(file_, mainAudio);
    writeAll(file_, subAudio);
    ++fragmentNumber_;
    return true;
}

std::vector<uint8_t> Fmp4Writer::buildMfra() const {
    std::vector<uint8_t> entries;
    for (size_t index = 0; index < fragmentOffsets_.size(); ++index) {
        appendU32(entries, kVideoTrackId);
        appendU64(entries, static_cast<uint64_t>(fragmentTimes_[index]));
        appendU64(entries, static_cast<uint64_t>(fragmentOffsets_[index]));
    }
    std::vector<uint8_t> tfraBody;
    appendU32(tfraBody, kVideoTrackId);
    appendU32(tfraBody, 0);
    appendU32(tfraBody, 0);
    appendU32(tfraBody, 0);
    appendU32(tfraBody, static_cast<uint32_t>(fragmentOffsets_.size()));
    tfraBody.insert(tfraBody.end(), entries.begin(), entries.end());
    const std::vector<uint8_t> tfra = fullBox("tfra", 1, 0, tfraBody);

    std::vector<uint8_t> mfroBody;
    appendU32(mfroBody, static_cast<uint32_t>(8 + tfra.size() + 16));
    const std::vector<uint8_t> mfro = fullBox("mfro", 0, 0, mfroBody);

    std::vector<uint8_t> mfraBody = tfra;
    mfraBody.insert(mfraBody.end(), mfro.begin(), mfro.end());
    return box("mfra", mfraBody);
}

void Fmp4Writer::finish() {
    if (file_ == nullptr) {
        return;
    }
    if (started_) {
        writeAll(file_, buildMfra());
        std::fflush(file_);
    }
    std::fclose(file_);
    file_ = nullptr;
    started_ = false;
}

}  // namespace pscam
