// A local audio file as float stereo: what the MiniDisc converter, AirPlay and the WAV copies
// made for Cast devices read. The Media Kit decodes most formats; FLAC and ALAC go through
// Amp's own decoders (the Media Kit only demuxes them; see FlacDecoder.h for why). Other
// channel counts fold to stereo.
#pragma once
#include "core/AirPlay.h"
#include <SupportDefs.h>
#include <memory>
#include <random>
#include <string>
#include <vector>

class BMediaFile;
class BMediaTrack;

namespace amp {

class Resampler;

class StereoSource {
public:
    ~StereoSource();

    // Null with `error` set when the file cannot be decoded.
    static std::unique_ptr<StereoSource> Open(const std::string& path, std::string& error);

    int Rate() const;
    int64 TotalFrames() const;
    // Apple Lossless, which Cast devices cannot play.
    bool AppleLossless() const { return fAppleLossless; }
    // Replaces `frames` with the next block (interleaved stereo); false at the end or on error
    // (then `error` is set).
    bool Next(std::vector<float>& frames, std::string& error);
    // Moves to `positionMs` (to the frame); false when the file cannot seek.
    bool Seek(int64_t positionMs);

    class Decoder;

private:
    StereoSource();

    std::unique_ptr<BMediaFile> fFile;
    BMediaTrack* fTrack = nullptr;
    std::unique_ptr<Decoder> fDecoder;
    bool fAppleLossless = false;
    int64 fSkip = 0;                 // frames to drop after a seek that landed early
};

// 44.1 kHz 16-bit stereo from a StereoSource: resampled when the file's rate differs, with
// TPDF dither where samples do not already sit on a 16-bit step. For AirPlay.
class PcmReader : public airplay::PcmSource {
public:
    PcmReader(std::unique_ptr<StereoSource> source);
    ~PcmReader() override;
    size_t Read(int16_t* frames, size_t count) override;
    const std::string& Error() const { return fError; }

private:
    std::unique_ptr<StereoSource> fSource;
    std::unique_ptr<Resampler> fResampler;
    std::vector<float> fBuffer, fBlock;
    size_t fUsed = 0;
    bool fEnded = false;
    std::string fError;
    std::minstd_rand fRandom{12345};
    std::uniform_real_distribution<float> fDither{0.0f, 1.0f};
};

// Decodes `path` into a 44.1 kHz 16-bit stereo WAV file at `outputPath`. False with `error`.
bool ConvertToWav(const std::string& path, const std::string& outputPath, std::string& error);

} // namespace amp
