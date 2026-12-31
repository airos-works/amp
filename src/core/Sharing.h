// Amp Remote v1. The browser and other controllers use the same LAN API.
#pragma once
#include "AmpPeer.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace amp {

class Library;

class Sharing {
public:
    struct Playback {
        std::string state;
        int64_t track, position, duration;
        float volume;
        std::string stream, request; // remote song and queue action requested at this end
        bool receiving = true;
    };
    enum Action { Play, Pause, Previous, Next, StopPlayback, Seek, Volume, PlayTrack, QueueTrack };
    using Control = std::function<bool(Action, int64_t, const std::string&)>;

    Sharing(Library& library, std::function<Playback()> status, Control control);
    ~Sharing();
    bool Start(std::string& error, int port = peer::kPort);
    void Stop();
    bool Running() const { return fRunning; }
    int Port() const { return fPort; }
    std::function<bool(const peer::Stream&)> onStream;
    std::string Address() const;

private:
    void Run();
    std::string Respond(const std::string& request, const std::string& sender, const std::string& local);

    Library& fLibrary;
    std::function<Playback()> fStatus;
    Control fControl;
    int fSocket = -1;
    int fPort = 0;
    std::atomic<bool> fRunning{false};
    std::thread fThread;
};

} // namespace amp
