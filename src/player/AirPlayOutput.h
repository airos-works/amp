// Playback on an AirPlay 2 receiver. Unlike a Sonos room or a Cast device, an AirPlay
// receiver does not fetch songs: Amp decodes them (StereoSource, as for MiniDisc) and streams
// the sound in real time (core/AirPlay.h), a second or so ahead of when it is heard. One
// worker thread makes the RTSP calls in order and keeps the session alive; the session's own
// thread sends the audio. A song read to its end is reported as finished at once, so the next
// one follows it without a gap.
#pragma once
#include "RemoteOutput.h"
#include <memory>
#include <thread>

namespace amp {

class AirPlayOutput : public RemoteOutput {
public:
    AirPlayOutput(const RemoteDevice& device, const BMessenger& control, int32 session);
    ~AirPlayOutput() override;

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

private:
    struct Shared;
    static void Run(std::shared_ptr<Shared> shared);

    std::shared_ptr<Shared> fShared;
    std::thread fThread;
    bool fReleased = false;
};

} // namespace amp
