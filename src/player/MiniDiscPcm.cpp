#include "MiniDiscPcm.h"
#include "StereoSource.h"
#include "core/Resampler.h"
#include <cmath>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

namespace amp {

namespace {

const int kOutputRate = 44100;

// Writes float stereo frames as 16-bit big-endian. Samples that already sit on a 16-bit step
// (a 16-bit source that needed no resampling) pass through untouched; the rest get TPDF dither.
class PcmWriter {
public:
    explicit PcmWriter(FILE* file) : fFile(file) {}

    bool Write(const float* frames, size_t count)
    {
        fBytes.resize(count * 4);
        uint8_t* out = fBytes.data();
        for (size_t i = 0; i < count * 2; i++) {
            float scaled = frames[i] * 32768.0f;
            float rounded = std::nearbyint(scaled);
            if (scaled != rounded)
                rounded = std::nearbyint(scaled + fDither(fRandom) - fDither(fRandom));
            int value = (int)std::max(-32768.0f, std::min(32767.0f, rounded));
            *out++ = (uint8_t)(value >> 8);
            *out++ = (uint8_t)value;
        }
        if (fwrite(fBytes.data(), 1, fBytes.size(), fFile) != fBytes.size())
            return false;
        fWritten += fBytes.size();
        return true;
    }

    int64_t Written() const { return fWritten; }

private:
    FILE* fFile;
    std::vector<uint8_t> fBytes;
    std::minstd_rand fRandom{12345};
    std::uniform_real_distribution<float> fDither{0.0f, 1.0f};
    int64_t fWritten = 0;
};

} // namespace

int64_t ConvertToMiniDiscPcm(const std::string& path, const std::string& outputPath,
    const std::function<bool(float)>& progress, std::string& error)
{
    std::unique_ptr<StereoSource> source = StereoSource::Open(path, error);
    if (!source)
        return -1;
    int64 totalFrames = source->TotalFrames();

    FILE* out = fopen(outputPath.c_str(), "wb");
    if (!out) {
        error = "cannot create a temporary file";
        return -1;
    }
    setvbuf(out, nullptr, _IOFBF, 256 * 1024);
    PcmWriter writer(out);
    std::unique_ptr<Resampler> resampler;
    if (source->Rate() != kOutputRate)
        resampler.reset(new Resampler(source->Rate(), kOutputRate, 2));
    std::vector<float> stereo, resampled;
    int64 decoded = 0;
    bool ok = true;
    while (source->Next(stereo, error)) {
        size_t frames = stereo.size() / 2;
        if (resampler) {
            resampled.clear();
            resampler->Process(stereo.data(), frames, resampled);
            ok = writer.Write(resampled.data(), resampled.size() / 2);
        } else
            ok = writer.Write(stereo.data(), frames);
        if (!ok) {
            error = "cannot write the temporary file (disk full?)";
            break;
        }
        decoded += (int64)frames;
        if (progress && !progress(totalFrames > 0 ? std::min(1.0f, (float)decoded / totalFrames) : 0.0f)) {
            error = "cancelled";
            ok = false;
            break;
        }
    }
    if (ok && !error.empty())
        ok = false; // the source failed
    if (ok && resampler) {
        resampled.clear();
        resampler->Flush(resampled);
        ok = writer.Write(resampled.data(), resampled.size() / 2);
        if (!ok)
            error = "cannot write the temporary file (disk full?)";
    }
    if (fclose(out) != 0 && ok) {
        error = "cannot write the temporary file";
        ok = false;
    }
    if (ok && writer.Written() == 0) {
        error = "the file contains no audio";
        ok = false;
    }
    if (!ok) {
        remove(outputPath.c_str());
        return -1;
    }
    return writer.Written();
}

PcmFileSource::PcmFileSource(const std::string& path)
    : fFile(fopen(path.c_str(), "rb"))
{
    if (fFile)
        setvbuf(fFile, nullptr, _IOFBF, 256 * 1024);
}

PcmFileSource::~PcmFileSource()
{
    if (fFile)
        fclose(fFile);
}

size_t PcmFileSource::Read(uint8_t* buffer, size_t length)
{
    return fFile ? fread(buffer, 1, length, fFile) : 0;
}

} // namespace amp
