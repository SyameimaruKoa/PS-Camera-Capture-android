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

void appendAscii(std::vector<uint8_t>& out, const char* text) {
    while (*text != '\0') {
        out.push_back(static_cast<uint8_t>(*text++));
    }
}

void patchU32(std::vector<uint8_t>& data, size_t offset, uint32_t value) {
    data[offset] = static_cast<uint8_t>(value >> 24);
    data[offset + 1] = static_cast<uint8_t>(value >> 16);
    data[offset + 2] = static_cast<uint8_t>(value >> 8);
    data[offset + 3] = static_cast<uint8_t>(value);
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
    mdatHeaderOffset_ = 0;
    videoSamples_.clear();
    mainAudioSamples_.clear();
    subAudioSamples_.clear();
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
    appendAscii(ftypBody, "isom");
    appendU32(ftypBody, 0);
    appendAscii(ftypBody, "isom");
    appendAscii(ftypBody, "iso2");
    appendAscii(ftypBody, codec_ == VideoCodec::Hevc ? "hvc1" : "avc1");
    appendAscii(ftypBody, "mp41");

    std::vector<uint8_t> mdatHeader(8, 0);
    mdatHeader[4] = 'm';
    mdatHeader[5] = 'd';
    mdatHeader[6] = 'a';
    mdatHeader[7] = 't';
    mdatHeaderOffset_ = writeOffset_;
    if (!writeAll(box("ftyp", ftypBody)) || !writeAll(mdatHeader)) {
        return false;
    }
    std::fflush(file_);
    started_ = true;
    (void)fps;
    return true;
}

bool Fmp4Writer::writeSample(const std::vector<MediaSample>& video,
                             const std::vector<MediaSample>& mainAudio,
                             const std::vector<MediaSample>& subAudio) {
    if (file_ == nullptr || !started_) {
        return false;
    }
    bool ok = true;
    auto appendSamples = [&](const std::vector<MediaSample>& samples,
                             std::vector<SampleInfo>& info) {
        for (const MediaSample& sample : samples) {
            SampleInfo entry;
            entry.offset = writeOffset_;
            entry.size = static_cast<uint32_t>(sample.data.size());
            entry.duration = static_cast<uint32_t>(std::max<int64_t>(1, sample.durationUs));
            entry.sync = sample.sync;
            ok = writeAll(sample.data) && ok;
            info.push_back(entry);
        }
    };
    appendSamples(video, videoSamples_);
    appendSamples(mainAudio, mainAudioSamples_);
    appendSamples(subAudio, subAudioSamples_);
    return ok;
}

std::vector<uint8_t> Fmp4Writer::buildStbl(const std::vector<uint8_t>& sampleEntry,
                                           const std::vector<SampleInfo>& samples,
                                           bool video) const {
    std::vector<uint8_t> stsdBody;
    appendU32(stsdBody, 1);
    stsdBody.insert(stsdBody.end(), sampleEntry.begin(), sampleEntry.end());
    std::vector<uint8_t> stblBody = fullBox("stsd", 0, 0, stsdBody);

    std::vector<uint8_t> sttsBody(4, 0);
    uint32_t runCount = 0;
    for (size_t index = 0; index < samples.size();) {
        const uint32_t duration = samples[index].duration;
        size_t end = index + 1;
        while (end < samples.size() && samples[end].duration == duration) {
            ++end;
        }
        appendU32(sttsBody, static_cast<uint32_t>(end - index));
        appendU32(sttsBody, duration);
        ++runCount;
        index = end;
    }
    patchU32(sttsBody, 0, runCount);
    const std::vector<uint8_t> stts = fullBox("stts", 0, 0, sttsBody);
    stblBody.insert(stblBody.end(), stts.begin(), stts.end());

    std::vector<uint8_t> stscBody;
    appendU32(stscBody, 1);
    appendU32(stscBody, 1);
    appendU32(stscBody, 1);
    appendU32(stscBody, 1);
    const std::vector<uint8_t> stsc = fullBox("stsc", 0, 0, stscBody);
    stblBody.insert(stblBody.end(), stsc.begin(), stsc.end());

    std::vector<uint8_t> stszBody;
    appendU32(stszBody, 0);
    appendU32(stszBody, static_cast<uint32_t>(samples.size()));
    for (const SampleInfo& sample : samples) {
        appendU32(stszBody, sample.size);
    }
    const std::vector<uint8_t> stsz = fullBox("stsz", 0, 0, stszBody);
    stblBody.insert(stblBody.end(), stsz.begin(), stsz.end());

    std::vector<uint8_t> stcoBody;
    appendU32(stcoBody, static_cast<uint32_t>(samples.size()));
    for (const SampleInfo& sample : samples) {
        appendU32(stcoBody, static_cast<uint32_t>(sample.offset));
    }
    const std::vector<uint8_t> stco = fullBox("stco", 0, 0, stcoBody);
    stblBody.insert(stblBody.end(), stco.begin(), stco.end());

    if (video) {
        bool allSync = true;
        for (const SampleInfo& sample : samples) {
            if (!sample.sync) {
                allSync = false;
                break;
            }
        }
        if (!allSync) {
            std::vector<uint8_t> stssBody;
            appendU32(stssBody, 0);
            uint32_t count = 0;
            for (size_t index = 0; index < samples.size(); ++index) {
                if (samples[index].sync) {
                    appendU32(stssBody, static_cast<uint32_t>(index + 1));
                    ++count;
                }
            }
            patchU32(stssBody, 0, count);
            const std::vector<uint8_t> stss = fullBox("stss", 0, 0, stssBody);
            stblBody.insert(stblBody.end(), stss.begin(), stss.end());
        }
    }
    return box("stbl", stblBody);
}

std::vector<uint8_t> Fmp4Writer::buildTrak(
    int id, const char* handler, const std::vector<uint8_t>& sampleEntry,
    const std::vector<SampleInfo>& samples) const {
    const bool audio = std::string(handler) == "soun";
    int64_t durationUs = 0;
    for (const SampleInfo& sample : samples) {
        durationUs += sample.duration;
    }

    std::vector<uint8_t> tkhdBody;
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, static_cast<uint32_t>(id));
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, 0);
    appendU32(tkhdBody, static_cast<uint32_t>(durationUs * kTimescale / 1000000));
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
    appendU32(mdhdBody, static_cast<uint32_t>(durationUs));
    appendU16(mdhdBody, 0x55c4);
    appendU16(mdhdBody, 0);

    std::vector<uint8_t> hdlrBody;
    appendU32(hdlrBody, 0);
    appendAscii(hdlrBody, handler);
    appendU32(hdlrBody, 0);
    appendU32(hdlrBody, 0);
    appendU32(hdlrBody, 0);
    hdlrBody.push_back(0);

    std::vector<uint8_t> mediaHeaderBody(4, 0);
    if (!audio) {
        mediaHeaderBody.resize(8, 0);
    }
    std::vector<uint8_t> drefBody;
    appendU32(drefBody, 1);
    const std::vector<uint8_t> urlBox = fullBox("url ", 0, 1, {});
    drefBody.insert(drefBody.end(), urlBox.begin(), urlBox.end());

    std::vector<uint8_t> minfBody =
        fullBox(audio ? "smhd" : "vmhd", 0, audio ? 0u : 1u, mediaHeaderBody);
    const std::vector<uint8_t> dinf = box("dinf", fullBox("dref", 0, 0, drefBody));
    const std::vector<uint8_t> stbl = buildStbl(sampleEntry, samples, !audio);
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

std::vector<uint8_t> Fmp4Writer::buildMoov() const {
    int64_t movieDurationUs = 0;
    for (const SampleInfo& sample : videoSamples_) {
        movieDurationUs += sample.duration;
    }
    int64_t audioDurationUs = 0;
    for (const SampleInfo& sample : mainAudioSamples_) {
        audioDurationUs += sample.duration;
    }
    movieDurationUs = std::max(movieDurationUs, audioDurationUs);

    std::vector<uint8_t> mvhdBody;
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, static_cast<uint32_t>(kTimescale));
    appendU32(mvhdBody, static_cast<uint32_t>(movieDurationUs));
    appendU32(mvhdBody, 0x00010000);
    appendU16(mvhdBody, 0x0100);
    appendU16(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    appendU32(mvhdBody, 0);
    const std::vector<uint8_t> identity = matrix();
    mvhdBody.insert(mvhdBody.end(), identity.begin(), identity.end());
    mvhdBody.resize(mvhdBody.size() + 24, 0);
    appendU32(mvhdBody, kNextTrackId);

    std::vector<uint8_t> moovBody = fullBox("mvhd", 0, 0, mvhdBody);
    const std::vector<uint8_t> videoEntry = buildVideoSampleEntry();
    const std::vector<uint8_t> audioEntry = buildAudioSampleEntry();
    const struct {
        int id;
        const char* handler;
        const std::vector<uint8_t>* entry;
        const std::vector<SampleInfo>* samples;
    } tracks[] = {
        {kVideoTrackId, "vide", &videoEntry, &videoSamples_},
        {kMainAudioTrackId, "soun", &audioEntry, &mainAudioSamples_},
        {kSubAudioTrackId, "soun", &audioEntry, &subAudioSamples_},
    };
    for (const auto& track : tracks) {
        const std::vector<uint8_t> trak =
            buildTrak(track.id, track.handler, *track.entry, *track.samples);
        moovBody.insert(moovBody.end(), trak.begin(), trak.end());
    }
    return box("moov", moovBody);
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

void Fmp4Writer::finish() {
    if (file_ == nullptr) {
        return;
    }
    if (started_) {
        const uint32_t mdatSize = static_cast<uint32_t>(writeOffset_ - mdatHeaderOffset_);
        std::vector<uint8_t> sizeBytes(4, 0);
        patchU32(sizeBytes, 0, mdatSize);
        if (std::fseek(file_, static_cast<long>(mdatHeaderOffset_), SEEK_SET) == 0) {
            const size_t written = std::fwrite(sizeBytes.data(), 1, sizeBytes.size(), file_);
            if (written == sizeBytes.size()) {
                std::fflush(file_);
            }
        }
        std::fseek(file_, 0, SEEK_END);
        writeAll(buildMoov());
        std::fflush(file_);
    }
    std::fclose(file_);
    file_ = nullptr;
    started_ = false;
}

}  // namespace pscam
