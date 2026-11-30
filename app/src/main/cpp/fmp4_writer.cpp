#include "fmp4_writer.h"

#include <algorithm>
#include <cstddef>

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

void appendDescriptor(std::vector<uint8_t>& out, uint8_t tag,
                      const std::vector<uint8_t>& payload) {
    out.push_back(tag);
    size_t remaining = payload.size();
    do {
        const uint8_t byte = static_cast<uint8_t>(remaining & 0x7Fu);
        remaining >>= 7;
        out.push_back(static_cast<uint8_t>(byte | (remaining > 0 ? 0x80u : 0u)));
    } while (remaining > 0);
    out.insert(out.end(), payload.begin(), payload.end());
}

}  // namespace

Fmp4Writer::~Fmp4Writer() {
    finish();
}

bool Fmp4Writer::writeAll(const std::vector<uint8_t>& data) {
    if (file_ == nullptr || data.empty()) {
        return data.empty();
    }
    const size_t written = std::fwrite(data.data(), 1, data.size(), file_);
    writeOffset_ += static_cast<int64_t>(written);
    return written == data.size();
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
                       const std::vector<uint8_t>& audioConfig,
                       VideoCodec codec, int width, int height, int fps) {
    if (file_ == nullptr || started_ || videoConfig.empty() || audioConfig.empty()) {
        return false;
    }
    videoConfig_ = videoConfig;
    audioConfig_ = audioConfig;
    codec_ = codec;
    width_ = width;
    height_ = height;

    std::vector<uint8_t> ftypBody;
    appendAscii(ftypBody, "iso6");
    appendU32(ftypBody, 0);
    appendAscii(ftypBody, "iso6");
    appendAscii(ftypBody, "isom");
    appendAscii(ftypBody, "iso2");
    appendAscii(ftypBody, "mp41");
    appendAscii(ftypBody, codec_ == VideoCodec::Hevc ? "hvc1" : "avc1");

    const std::vector<uint8_t> ftyp = box("ftyp", ftypBody);
    const std::vector<uint8_t> moov = buildHeadMoov();
    if (!writeAll(ftyp) || !writeAll(moov)) {
        return false;
    }
    std::fflush(file_);
    started_ = true;
    (void)fps;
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

    auto makeTrex = [](int id) {
        std::vector<uint8_t> body;
        appendU32(body, static_cast<uint32_t>(id));
        appendU32(body, 1);
        appendU32(body, 0);
        appendU32(body, 0);
        appendU32(body, 0);
        return fullBox("trex", 0, 0, body);
    };
    std::vector<uint8_t> mvexBody = makeTrex(kVideoTrackId);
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
    for (const std::vector<uint8_t>* part : {&videoTrak, &mainTrak, &subTrak, &mvex}) {
        moovBody.insert(moovBody.end(), part->begin(), part->end());
    }
    return box("moov", moovBody);
}

std::vector<uint8_t> Fmp4Writer::buildTrak(
    int id, const char* handler, const std::vector<uint8_t>& sampleEntry) const {
    const bool audio = std::string(handler) == "soun";

    std::vector<uint8_t> tkhdBody;
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, static_cast<uint32_t>(id));
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU16(tkhdBody, 0);
    appendU16(tkhdBody, 0);
    appendU16(tkhdBody, audio ? 0x0100 : 0);
    appendU16(tkhdBody, 0);
    const std::vector<uint8_t> identity = matrix();
    tkhdBody.insert(tkhdBody.end(), identity.begin(), identity.end());
    appendU32(tkhdBody, audio ? 0u : (static_cast<uint32_t>(width_) << 16));
    appendU32(tkhdBody, audio ? 0u : (static_cast<uint32_t>(height_) << 16));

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
    const std::vector<uint8_t> empty32(4, 0);
    const std::vector<uint8_t> empty8(8, 0);
    const std::vector<uint8_t> boxes[] = {
        fullBox("stts", 0, 0, empty32),
        fullBox("stsc", 0, 0, empty32),
        fullBox("stsz", 0, 0, empty8),
        fullBox("stco", 0, 0, empty32),
    };
    for (const std::vector<uint8_t>& part : boxes) {
        stblBody.insert(stblBody.end(), part.begin(), part.end());
    }

    std::vector<uint8_t> mediaHeaderBody;
    if (audio) {
        appendU16(mediaHeaderBody, 0);
        appendU16(mediaHeaderBody, 0);
    } else {
        appendU16(mediaHeaderBody, 0);
        appendU16(mediaHeaderBody, 0);
        appendU16(mediaHeaderBody, 0);
        appendU16(mediaHeaderBody, 0);
    }
    const char* headerType = audio ? "smhd" : "vmhd";
    const uint8_t headerFlags = audio ? 0u : 1u;
    std::vector<uint8_t> drefBody;
    appendU32(drefBody, 1);
    const std::vector<uint8_t> urlBox = fullBox("url ", 0, 1, {});
    drefBody.insert(drefBody.end(), urlBox.begin(), urlBox.end());
    std::vector<uint8_t> minfBody = fullBox(headerType, 0, headerFlags, mediaHeaderBody);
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
    const bool hevc = codec_ == VideoCodec::Hevc;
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
    const std::vector<uint8_t> configBox = box(hevc ? "hvcC" : "avcC", videoConfig_);
    body.insert(body.end(), configBox.begin(), configBox.end());
    return box(hevc ? "hvc1" : "avc1", body);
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

    std::vector<uint8_t> decoderSpecific;
    appendDescriptor(decoderSpecific, 0x05, audioConfig_);

    std::vector<uint8_t> decoderConfig;
    decoderConfig.push_back(0x40);
    decoderConfig.push_back(0x15);
    decoderConfig.push_back(0);
    decoderConfig.push_back(0);
    decoderConfig.push_back(0);
    appendU32(decoderConfig, 128000);
    appendU32(decoderConfig, 128000);
    decoderConfig.insert(decoderConfig.end(),
                         decoderSpecific.begin(), decoderSpecific.end());

    std::vector<uint8_t> esBody;
    appendU16(esBody, 1);
    esBody.push_back(0);
    appendDescriptor(esBody, 0x04, decoderConfig);
    appendDescriptor(esBody, 0x06, {0x02});
    std::vector<uint8_t> descriptor;
    appendDescriptor(descriptor, 0x03, esBody);

    const std::vector<uint8_t> esds = fullBox("esds", 0, 0, descriptor);
    body.insert(body.end(), esds.begin(), esds.end());
    return box("mp4a", body);
}

bool Fmp4Writer::writeSample(const std::vector<MediaSample>& video,
                             const std::vector<MediaSample>& mainAudio,
                             const std::vector<MediaSample>& subAudio) {
    if (file_ == nullptr || !started_) {
        return false;
    }

    std::vector<uint8_t> mfhdBody;
    appendU32(mfhdBody, fragmentNumber_);
    std::vector<uint8_t> moofBody = fullBox("mfhd", 0, 0, mfhdBody);
    std::vector<size_t> dataOffsetPositions;

    auto appendTraf = [&](int id, const std::vector<MediaSample>& samples) {
        if (samples.empty()) {
            return;
        }

        std::vector<uint8_t> tfhdBody;
        appendU32(tfhdBody, static_cast<uint32_t>(id));
        const std::vector<uint8_t> tfhd = fullBox("tfhd", 0, 0x020000, tfhdBody);

        std::vector<uint8_t> tfdtBody;
        appendU64(tfdtBody, static_cast<uint64_t>(samples.front().decodeTimeUs));
        const std::vector<uint8_t> tfdt = fullBox("tfdt", 1, 0, tfdtBody);

        std::vector<uint8_t> trunBody;
        appendU32(trunBody, static_cast<uint32_t>(samples.size()));
        const size_t placeholderPosition = trunBody.size();
        appendU32(trunBody, 0);
        for (const MediaSample& sample : samples) {
            appendU32(trunBody, static_cast<uint32_t>(std::max<int64_t>(1, sample.durationUs)));
            appendU32(trunBody, static_cast<uint32_t>(sample.data.size()));
            appendU32(trunBody, sample.sync ? 0x02000000u : 0x01010000u);
        }
        const std::vector<uint8_t> trun = fullBox("trun", 0, 0x000701, trunBody);

        dataOffsetPositions.push_back(moofBody.size() + tfhd.size() + tfdt.size() +
                                      12u + placeholderPosition);
        moofBody.insert(moofBody.end(), tfhd.begin(), tfhd.end());
        moofBody.insert(moofBody.end(), tfdt.begin(), tfdt.end());
        moofBody.insert(moofBody.end(), trun.begin(), trun.end());
    };

    appendTraf(kVideoTrackId, video);
    appendTraf(kMainAudioTrackId, mainAudio);
    appendTraf(kSubAudioTrackId, subAudio);

    std::vector<uint8_t> moof = box("moof", moofBody);
    const uint32_t dataStart = static_cast<uint32_t>(moof.size()) + 8u;

    // Patch every traf's data_offset with the position of its payload in mdat.
    size_t payloadOffset = dataStart;
    size_t index = 0;
    auto advance = [&](const std::vector<MediaSample>& samples) {
        if (samples.empty()) {
            return;
        }
        for (size_t byte = 0; byte < 4; ++byte) {
            moof[8u + dataOffsetPositions[index] + byte] =
                static_cast<uint8_t>(payloadOffset >> (8u * (3u - byte)));
        }
        ++index;
        for (const MediaSample& sample : samples) {
            payloadOffset += sample.data.size();
        }
    };
    advance(video);
    advance(mainAudio);
    advance(subAudio);

    size_t mediaSize = 8;
    for (const MediaSample& sample : video) mediaSize += sample.data.size();
    for (const MediaSample& sample : mainAudio) mediaSize += sample.data.size();
    for (const MediaSample& sample : subAudio) mediaSize += sample.data.size();

    std::vector<uint8_t> mdatHeader;
    appendU32(mdatHeader, static_cast<uint32_t>(mediaSize));
    appendAscii(mdatHeader, "mdat");

    if (!video.empty()) {
        fragmentOffsets_.push_back(writeOffset_);
        fragmentTimes_.push_back(video.front().decodeTimeUs);
    }

    bool ok = writeAll(moof) && writeAll(mdatHeader);
    auto writeSamples = [&](const std::vector<MediaSample>& samples) {
        for (const MediaSample& sample : samples) {
            ok = writeAll(sample.data) && ok;
        }
    };
    writeSamples(video);
    writeSamples(mainAudio);
    writeSamples(subAudio);
    std::fflush(file_);
    ++fragmentNumber_;
    return ok;
}

std::vector<uint8_t> Fmp4Writer::buildMfra() const {
    std::vector<uint8_t> entries;
    for (size_t index = 0; index < fragmentOffsets_.size(); ++index) {
        appendU64(entries, static_cast<uint64_t>(fragmentTimes_[index]));
        appendU64(entries, static_cast<uint64_t>(fragmentOffsets_[index]));
        appendU32(entries, 1);
        appendU32(entries, 1);
        appendU32(entries, 1);
    }

    std::vector<uint8_t> tfraBody;
    appendU32(tfraBody, kVideoTrackId);
    appendU32(tfraBody, 0x0000003F);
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
        writeAll(buildMfra());
        std::fflush(file_);
    }
    std::fclose(file_);
    file_ = nullptr;
    started_ = false;
}

}  // namespace pscam
