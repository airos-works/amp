// Playback on a Sonos room. One worker thread makes the speaker's UPnP calls in order and
// follows what it plays: position, pause and play from elsewhere, the end of a song, the
// volume (see RemoteOutput).
#pragma once
#include "RemoteOutput.h"
#include "core/Sonos.h"
#include <Message.h>
#include <Messenger.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace amp {

class SonosOutput : public RemoteOutput {
public:
    SonosOutput(const RemoteDevice& device, const std::shared_ptr<MediaServer>& server,
        const BMessenger& control, int32 session);
    // Releases without stopping the room, if Release() has not been called.
    ~SonosOutput() override;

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
