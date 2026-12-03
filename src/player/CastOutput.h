// Playback on a Google Cast device (a Chromecast, a Google/Nest speaker, a TV with
// Chromecast built in). The device's Default Media Receiver fetches each song from Amp's
// media server, as a Sonos room does; songs in formats Cast devices cannot play (Apple
// Lossless, AIFF, WMA) go over as WAV copies made for the purpose. One worker thread keeps
// the TLS session (see core/Cast.h), makes the calls in order and follows the device's
// status: position, pause and play from elsewhere, the end of a song, the volume.
#pragma once
#include "RemoteOutput.h"
#include <memory>
#include <thread>

namespace amp {

class CastOutput : public RemoteOutput {
public:
    CastOutput(const RemoteDevice& device, const std::shared_ptr<MediaServer>& server, const BMessenger& control,
        int32 session);
    ~CastOutput() override;

    void Connect() override;
    void Load(int32 generation, const RemoteTrack& track, int64_t startMs, bool play, bool initial) override;
    void Play() override;
    void Pause() override;
    void Stop() override;
    void Seek(int64_t positionMs) override;
    void SetVolume(float volume) override;
    float Volume() const override;
    int64_t PositionMs() const override;
    void Release(bool stopPlayback, bool wait) override;

    // Whether a Cast device plays `path` as it is (by its name and, for MP4, its codec).
    static bool Playable(const std::string& path);

private:
    struct Shared;
    static void Run(std::shared_ptr<Shared> shared);

    std::shared_ptr<Shared> fShared;
    std::thread fThread;
    bool fReleased = false;
};

} // namespace amp
