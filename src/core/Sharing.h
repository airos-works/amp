// Amp Remote v1. The browser and other controllers use the same LAN API.
#pragma once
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
    };
    enum Action { Play, Pause, Previous, Next, StopPlayback, Seek, Volume, PlayTrack, QueueTrack };
    using Control = std::function<bool(Action, int64_t)>;

    Sharing(Library& library, std::function<Playback()> status, Control control);
    ~Sharing();
    bool Start(std::string& error, int port = 8790);
    void Stop();
    bool Running() const { return fRunning; }
    int Port() const { return fPort; }
    const std::string& Code() const { return fCode; }
    std::string Address() const;

private:
    void Run();
    std::string Respond(const std::string& request);

    Library& fLibrary;
    std::function<Playback()> fStatus;
    Control fControl;
    std::string fCode;
    int fSocket = -1;
    int fPort = 0;
    std::atomic<bool> fRunning{false};
    std::thread fThread;
};

} // namespace amp
