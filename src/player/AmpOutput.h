// Send songs to another Amp on the LAN, keeping the queue on this machine.
#pragma once
#include "RemoteOutput.h"
#include <memory>
#include <thread>

namespace amp {

class AmpOutput : public RemoteOutput {
public:
    AmpOutput(const RemoteDevice& device, const std::shared_ptr<MediaServer>& server,
        const BMessenger& control, int32 session);
    // Releases without stopping the room, if Release() has not been called.
    ~AmpOutput() override;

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

    std::shared_ptr<Shared> fShared;
    std::thread fThread;
};

} // namespace amp
