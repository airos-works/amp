#include "StereoSource.h"
#include "core/AlacDecoder.h"
#include "core/FlacDecoder.h"
#include "core/Model.h"
#include "core/Resampler.h"
#include <Entry.h>
#include <MediaDefs.h>
#include <MediaFile.h>
#include <MediaTrack.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace amp {

namespace {

const int kOutputRate = 44100;

// Converts one decoded buffer to interleaved float stereo.
void ToStereoFloat(const void* data, int64 frames, const media_raw_audio_format& format, std::vector<float>& out)
{
    int channels = std::max(1, (int)format.channel_count);
    out.resize((size_t)frames * 2);
    auto sample = [&](int64 frame, int channel) -> float {
        int64 index = frame * channels + channel;
        switch (format.format) {
            case media_raw_audio_format::B_AUDIO_FLOAT:
                return static_cast<const float*>(data)[index];
            case media_raw_audio_format::B_AUDIO_DOUBLE:
                return (float)static_cast<const double*>(data)[index];
            case media_raw_audio_format::B_AUDIO_INT:
                return static_cast<const int32*>(data)[index] / 2147483648.0f;
            case media_raw_audio_format::B_AUDIO_SHORT:
                return static_cast<const int16*>(data)[index] / 32768.0f;
            case media_raw_audio_format::B_AUDIO_CHAR:
                return static_cast<const int8*>(data)[index] / 128.0f;
            case media_raw_audio_format::B_AUDIO_UCHAR:
                return ((int)static_cast<const uint8*>(data)[index] - 128) / 128.0f;
        }
        return 0.0f;
    };
    for (int64 i = 0; i < frames; i++) {
        float left = sample(i, 0);
        float right = channels > 1 ? sample(i, 1) : left;
        if (channels >= 5) {
            // 5.1 order L R C LFE Ls Rs: fold the centre and surrounds in at -3 dB
            float center = sample(i, 2) * 0.7071f;
            left = (left + center + sample(i, 4) * 0.7071f) / 2.4142f;
            right = (right + center + sample(i, 5 < channels ? 5 : 4) * 0.7071f) / 2.4142f;
        }
        out[(size_t)i * 2] = left;
        out[(size_t)i * 2 + 1] = right;
    }
}

} // namespace

class StereoSource::Decoder {
public:
    virtual ~Decoder() {}
    virtual int Rate() const = 0;
    virtual bool Next(std::vector<float>& frames, std::string& error) = 0;
};

namespace {

// Everything the Media Kit decodes.
class MediaKitDecoder : public StereoSource::Decoder {
public:
    bool Init(BMediaTrack* track, std::string& error)
    {
        fTrack = track;
        media_format format;
        format.type = B_MEDIA_RAW_AUDIO;
        format.u.raw_audio = media_raw_audio_format::wildcard;
        format.u.raw_audio.format = media_raw_audio_format::B_AUDIO_FLOAT;
        format.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;
        if (track->DecodedFormat(&format) != B_OK) {
            error = "cannot decode the audio";
            return false;
        }
        fRaw = format.u.raw_audio;
        fRate = fRaw.frame_rate > 0 ? (int)std::lround(fRaw.frame_rate) : kOutputRate;
        fBuffer.resize((std::max<size_t>(fRaw.buffer_size, 4096) + 4096) * 2);
        return true;
    }
    int Rate() const override { return fRate; }
    bool Next(std::vector<float>& frames, std::string& error) override
    {
        int errors = 0;
        size_t frameBytes = std::max(1, (int)fRaw.channel_count) * (fRaw.format & media_raw_audio_format::B_AUDIO_SIZE_MASK);
        while (true) {
            int64 count = 0;
            media_header header;
            status_t status = fTrack->ReadFrames(fBuffer.data(), &count, &header);
            if (count > 0 && (size_t)count * frameBytes <= fBuffer.size()) {
                ToStereoFloat(fBuffer.data(), count, fRaw, frames);
                return true;
            }
            if (status == B_LAST_BUFFER_ERROR)
                return false;
            if (status != B_OK && ++errors > 8) {
                error = "the file cannot be decoded";
                return false;
            }
        }
    }

private:
    BMediaTrack* fTrack = nullptr;
    media_raw_audio_format fRaw;
    int fRate = kOutputRate;
    std::vector<char> fBuffer;
};

// FLAC and ALAC: the Media Kit only demuxes, Amp decodes.
class LosslessDecoder : public StereoSource::Decoder {
public:
    // False when the track is neither FLAC nor ALAC, or its setup data is unusable.
    bool Init(BMediaTrack* track)
    {
        media_codec_info info;
        media_format encoded;
        if (track->GetCodecInfo(&info) != B_OK || track->EncodedFormat(&encoded) != B_OK)
            return false;
        std::string name = ToLower(std::string(info.short_name) + " " + info.pretty_name);
        const uint8_t* setup = static_cast<const uint8_t*>(encoded.MetaData());
        size_t setupSize = encoded.MetaDataSize() > 0 ? (size_t)encoded.MetaDataSize() : 0;
        if (!setup || setupSize == 0)
            return false;
        if (name.find("flac") != std::string::npos && fFlac.Init(setup, setupSize)) {
            fIsFlac = true;
            fRate = fFlac.SampleRate();
            fBits = fFlac.BitsPerSample();
        } else if (name.find("alac") != std::string::npos || name.find("apple lossless") != std::string::npos) {
            if (!fAlac.Init(setup, setupSize))
                return false;
            fRate = fAlac.SampleRate();
            fBits = fAlac.BitsPerSample();
        } else
            return false;
        fTrack = track;
        return fRate > 0;
    }
    bool IsAlac() const { return !fIsFlac; }
    int Rate() const override { return fRate; }
    bool Next(std::vector<float>& frames, std::string& error) override
    {
        while (true) {
            char* chunk = nullptr;
            int32 size = 0;
            media_header header;
            if (fTrack->ReadChunk(&chunk, &size, &header) != B_OK)
                return false;
            if (!chunk || size <= 0)
                continue;
            fSamples.clear();
            const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk);
            int count = fIsFlac ? fFlac.DecodeFrame(data, (size_t)size, fSamples)
                : fAlac.DecodePacket(data, (size_t)size, fSamples);
            if (count < 0) {
                error = fIsFlac ? "damaged FLAC data" : "damaged Apple Lossless data";
                return false;
            }
            if (count == 0)
                continue;
            int channels = (int)(fSamples.size() / count);
            float scale = 1.0f / (float)(1u << (fBits - 1));
            frames.resize((size_t)count * 2);
            for (int i = 0; i < count; i++) {
                float left = fSamples[(size_t)i * channels] * scale;
                frames[(size_t)i * 2] = left;
                frames[(size_t)i * 2 + 1] = channels > 1 ? fSamples[(size_t)i * channels + 1] * scale : left;
            }
            return true;
        }
    }

private:
    BMediaTrack* fTrack = nullptr;
    FlacDecoder fFlac;
    AlacDecoder fAlac;
    bool fIsFlac = false;
    int fRate = 0;
    int fBits = 16;
    std::vector<int32_t> fSamples;
};

} // namespace

StereoSource::StereoSource() = default;

StereoSource::~StereoSource()
{
    fDecoder.reset();
    if (fFile && fTrack)
        fFile->ReleaseTrack(fTrack);
}

std::unique_ptr<StereoSource> StereoSource::Open(const std::string& path, std::string& error)
{
    entry_ref ref;
    if (get_ref_for_path(path.c_str(), &ref) != B_OK) {
        error = "file not found";
        return nullptr;
    }
    std::unique_ptr<StereoSource> source(new StereoSource());
    source->fFile.reset(new BMediaFile(&ref));
    BMediaFile& file = *source->fFile;
    if (file.InitCheck() != B_OK) {
        error = "unsupported file format";
        return nullptr;
    }
    for (int32 i = 0; i < file.CountTracks() && !source->fTrack; i++) {
        BMediaTrack* candidate = file.TrackAt(i);
        media_format encoded;
        if (candidate && candidate->EncodedFormat(&encoded) == B_OK && encoded.IsAudio())
            source->fTrack = candidate;
        else if (candidate)
            file.ReleaseTrack(candidate);
    }
    if (!source->fTrack) {
        error = "no audio in the file";
        return nullptr;
    }
    std::unique_ptr<LosslessDecoder> lossless(new LosslessDecoder());
    if (lossless->Init(source->fTrack)) {
        source->fAppleLossless = lossless->IsAlac();
        source->fDecoder = std::move(lossless);
    } else {
        std::unique_ptr<MediaKitDecoder> media(new MediaKitDecoder());
        if (!media->Init(source->fTrack, error))
            return nullptr;
        source->fDecoder = std::move(media);
    }
    return source;
}

int StereoSource::Rate() const
{
    return fDecoder->Rate();
}

int64 StereoSource::TotalFrames() const
{
    return fTrack->CountFrames();
}

bool StereoSource::Next(std::vector<float>& frames, std::string& error)
{
    while (fDecoder->Next(frames, error)) {
        if (fSkip <= 0)
            return true;
        size_t count = frames.size() / 2;
        if ((int64)count <= fSkip) {
            fSkip -= (int64)count;
            continue;
        }
        frames.erase(frames.begin(), frames.begin() + (size_t)fSkip * 2);
        fSkip = 0;
        return true;
    }
    return false;
}

bool StereoSource::Seek(int64_t positionMs)
{
    bigtime_t time = positionMs * 1000;
    if (fTrack->SeekToTime(&time) != B_OK)
        return false;
    // it lands on a frame at or before the one asked for: the rest is decoded and dropped
    fSkip = time < positionMs * 1000 ? (positionMs * 1000 - time) * Rate() / 1000000 : 0;
    return true;
}

// #pragma mark - PcmReader

PcmReader::PcmReader(std::unique_ptr<StereoSource> source)
    : fSource(std::move(source))
{
    if (fSource->Rate() != kOutputRate)
        fResampler.reset(new Resampler(fSource->Rate(), kOutputRate, 2));
}

PcmReader::~PcmReader() = default;

size_t PcmReader::Read(int16_t* frames, size_t count)
{
    size_t done = 0;
    while (done < count) {
        if (fUsed >= fBuffer.size()) {
            if (fEnded)
                break;
            fBuffer.clear();
            fUsed = 0;
            if (!fSource->Next(fBlock, fError)) {
                fEnded = true;
                if (fResampler)
                    fResampler->Flush(fBuffer);
                if (fBuffer.empty())
                    break;
            } else if (fResampler)
                fResampler->Process(fBlock.data(), fBlock.size() / 2, fBuffer);
            else
                fBuffer.swap(fBlock);
            continue;
        }
        size_t take = std::min(count - done, (fBuffer.size() - fUsed) / 2);
        for (size_t i = 0; i < take * 2; i++) {
            float scaled = fBuffer[fUsed + i] * 32768.0f;
            float rounded = std::nearbyint(scaled);
            if (scaled != rounded)
                rounded = std::nearbyint(scaled + fDither(fRandom) - fDither(fRandom));
            frames[done * 2 + i] = (int16_t)std::max(-32768.0f, std::min(32767.0f, rounded));
        }
        fUsed += take * 2;
        done += take;
    }
    return done;
}

// #pragma mark - WAV

bool ConvertToWav(const std::string& path, const std::string& outputPath, std::string& error)
{
    std::unique_ptr<StereoSource> source = StereoSource::Open(path, error);
    if (!source)
        return false;
    FILE* out = fopen(outputPath.c_str(), "wb");
    if (!out) {
        error = "cannot create a temporary file";
        return false;
    }
    setvbuf(out, nullptr, _IOFBF, 256 * 1024);
    PcmReader reader(std::move(source));
    auto put32 = [](uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    };
    uint8_t header[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
        16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0};
    put32(header + 24, kOutputRate);
    put32(header + 28, kOutputRate * 4);
    bool ok = fwrite(header, 1, sizeof(header), out) == sizeof(header);
    std::vector<int16_t> block(4096 * 2);
    uint32_t bytes = 0;
    while (ok) {
        size_t got = reader.Read(block.data(), 4096);
        if (got == 0)
            break;
        // WAV is little-endian; so is every machine Haiku runs on
        ok = fwrite(block.data(), 4, got, out) == got;
        bytes += (uint32_t)got * 4;
    }
    if (ok && !reader.Error().empty()) {
        error = reader.Error();
        ok = false;
    } else if (!ok)
        error = "cannot write the temporary file (disk full?)";
    if (ok) {
        put32(header + 4, 36 + bytes);
        put32(header + 40, bytes);
        ok = fseek(out, 0, SEEK_SET) == 0 && fwrite(header, 1, sizeof(header), out) == sizeof(header);
    }
    if (fclose(out) != 0 && ok) {
        error = "cannot write the temporary file";
        ok = false;
    }
    if (!ok)
        remove(outputPath.c_str());
    return ok;
}

} // namespace amp
