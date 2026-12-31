// Playback on a speaker on the network: another Amp, a Sonos room (SonosOutput), an AirPlay receiver
// (AirPlayOutput) or a Google Cast device (CastOutput). Each runs a worker thread of its own
// that makes the network calls in order (they wait on the network, so neither the window nor
// the player ever does) and follows what the speaker plays. What it learns goes to the
// application looper as kMsgRemoteEvent (and kMsgTrackFinished), which hands it to the
// Player.
#pragma once
#include "core/Speakers.h"
#include <Message.h>
#include <Messenger.h>
#include <memory>
#include <string>
#include <vector>

namespace amp {

class MediaServer;

// What a speaker is told about a song.
struct RemoteTrack {
    std::string path;
    std::string title, artist, album;
    std::string artPath;            // a picture file for the speaker's display, or empty
    int64_t durationMs = 0;
};

// kMsgRemoteEvent's "event".
enum RemoteEvent {
    kRemoteReady,       // the speaker answered: "volume" float (0..1)
    kRemoteFailed,      // the speaker cannot be reached (any more): "error"
    kRemoteLoaded,      // a song went over: "generation", "initial" bool, "ok" bool, "error"
    kRemoteTransport,   // paused, resumed or stopped from elsewhere: "generation", "state"
    kRemoteNext,        // the other Amp asked to skip within our queue
    kRemotePrevious,
    kRemoteVolume,      // the volume changed from elsewhere: "volume" float
    kRemoteError,       // the speaker refused a call (it is still there): "error"
};

class RemoteOutput {
public:
    virtual ~RemoteOutput() {}

    const RemoteDevice& Device() const { return fDevice; }
    int32 Session() const { return fSession; }

    // Asks for the speaker's volume: kRemoteReady or kRemoteFailed.
    virtual void Connect() = 0;
    // Sends a song from `startMs` on, playing or paused: kRemoteLoaded. Songs that end are
    // reported as kMsgTrackFinished with `generation`.
    virtual void Load(int32 generation, const RemoteTrack& track, int64_t startMs, bool play, bool initial) = 0;
    virtual void Play() = 0;
    virtual void Pause() = 0;
    virtual void Stop() = 0;
    virtual void Seek(int64_t positionMs) = 0;
    // 0..1; a drag's many changes are sent as one.
    virtual void SetVolume(float volume) = 0;
    virtual float Volume() const = 0;           // last known, 0..1 (below zero: not known yet)
    virtual int64_t PositionMs() const = 0;     // follows the speaker between its reports
    // Lets the worker go: it stops the speaker first when asked, then ends. With `wait` this
    // returns when it has (at shutdown); otherwise the worker finishes on its own.
    virtual void Release(bool stopPlayback, bool wait) = 0;

    // The output for a device, by its kind. `server` serves the songs to speakers that
    // fetch them (Amp, Sonos, Cast).
    static std::unique_ptr<RemoteOutput> Create(const RemoteDevice& device,
        const std::shared_ptr<MediaServer>& server, const BMessenger& control, int32 session);

    // A device list in a message and back (discovery to the window to the player).
    static void AddDevice(BMessage& message, const RemoteDevice& device);
    static std::vector<RemoteDevice> Devices(const BMessage& message);

    // kMsgSpeakersFound's "source": Sonos, mDNS (AirPlay and Cast), or Amp.
    enum { kSourceSonos = 0, kSourceNetwork = 1, kSourceAmp = 2, kSourceCount = 3 };
    // Looks for speakers on threads of their own; each search sends kMsgSpeakersFound to
    // `target` when it is done.
    static void StartDiscovery(const BMessenger& target);

protected:
    RemoteOutput(const RemoteDevice& device, int32 session) : fDevice(device), fSession(session) {}

    RemoteDevice fDevice;
    int32 fSession;
};

} // namespace amp
