#include "AmpOutput.h"
#include "Messages.h"
#include "core/AmpPeer.h"
#include "core/Http.h"
#include "core/Json.h"
#include "core/MediaServer.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <sys/stat.h>
#include <vector>

namespace amp {

using namespace std::chrono_literals;

struct AmpOutput::Shared {
    RemoteDevice device;
    BMessenger control;
    int32 session;
    std::shared_ptr<MediaServer> server;
    std::atomic<float> volume{-1};
    std::atomic<int64_t> position{0};

    struct Command {
        std::string path;
        int32 generation = 0;
        RemoteTrack track{};
        int64_t start = 0;
        bool play = false, initial = false;
    };
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Command> commands;
    bool quit = false, stop = false;

    void Push(Command command)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (command.path == "stream" || command.path == "stop") {
            // Keep the latest volume even if a track change overtakes it.
            for (auto it = commands.begin(); it != commands.end();) {
                if (it->path.compare(0, 7, "volume/") != 0)
                    it = commands.erase(it);
                else
                    ++it;
            }
        } else if (!commands.empty() && ((command.path.compare(0, 7, "volume/") == 0
            && commands.back().path.compare(0, 7, "volume/") == 0)
            || (command.path.compare(0, 5, "seek/") == 0 && commands.back().path.compare(0, 5, "seek/") == 0)))
            commands.pop_back();
        commands.push_back(std::move(command));
        wake.notify_one();
    }

    // Only the worker uses these fields.
    std::string base, id, audio, art;
    int32 generation = 0;
    PlayerState state = kStopped;

    void Report(RemoteEvent event, const char* error = nullptr, bool initial = false)
    {
        BMessage message(kMsgRemoteEvent);
        message.AddInt32("session", session);
        message.AddInt32("event", event);
        message.AddInt32("generation", generation);
        message.AddInt32("state", state);
        message.AddFloat("volume", volume);
        message.AddBool("initial", initial);
        message.AddBool("ok", !error);
        if (error)
            message.AddString("error", error);
        control.SendMessage(&message);
    }

    void Retire()
    {
        server->Retire(audio);
        server->Retire(art);
        id.clear();
    }

    bool Poll(bool* pending = nullptr)
    {
        auto response = Http::Peer(base + "state", {peer::kHeader}, false);
        Json data = Json::parse(response.body, nullptr, false);
        if (!response.ok() || !data.is_object() || data["instance"] != device.deviceId
            || data["receiving"] != true || !data["volume"].is_number()
            || !data["positionMs"].is_number_integer())
            return false;
        float value = data["volume"];
        if (!(value >= 0 && value <= 1))
            return false;
        float old = volume.exchange(value);
        if (old < 0)
            Report(kRemoteReady);
        else if (old != value)
            Report(kRemoteVolume);
        if (id.empty())
            return true;
        if (data["stream"] != id) {
            if (pending) {
                *pending = true;
                return true;
            }
            // The receiver switched songs locally or another sender took over.
            Retire();
            state = kStopped;
            Report(kRemoteTransport);
            return true;
        }
        if (data["request"] == "failed")
            return false;
        if (data["request"] == "finished" || data["request"] == "next" || data["request"] == "previous") {
            Retire();
            if (data["request"] == "finished") {
                BMessage message(kMsgTrackFinished);
                message.AddInt32("generation", generation);
                control.SendMessage(&message);
            } else
                Report(data["request"] == "next" ? kRemoteNext : kRemotePrevious);
            return true;
        }
        position = data["positionMs"].get<int64_t>();
        PlayerState current = data["state"] == "playing" ? kPlaying : kPaused;
        if (current != state) {
            state = current;
            Report(kRemoteTransport);
        }
        return true;
    }

    bool Load(const Command& command)
    {
        struct stat info;
        if (stat(command.track.path.c_str(), &info) != 0 || info.st_size <= 0)
            return false;
        peer::Stream stream;
        stream.id = peer::NewId();
        stream.port = server->Port();
        stream.start = command.start;
        stream.play = command.play;
        std::string oldAudio = audio, oldArt = art;
        stream.audio = audio = server->PublishFor(command.track.path, device.host);
        stream.art = art = server->PublishFor(command.track.artPath, device.host);
        stream.track.sizeBytes = info.st_size;
        stream.track.title = command.track.title;
        stream.track.artist = command.track.artist;
        stream.track.album = command.track.album;
        stream.track.durationMs = command.track.durationMs;
        auto result = Http::Peer(base + "stream", {peer::kHeader, "X-Amp-Stream: " + stream.Encode()}, true);
        server->Retire(oldAudio);
        server->Retire(oldArt);
        if (!result.ok())
            return false;
        id = stream.id;
        generation = command.generation;
        position = command.start;
        state = command.play ? kPlaying : kPaused;
        // The receiver probes the media asynchronously. Wait for our song
        // before applying queued commands, including a quick disconnect.
        auto deadline = std::chrono::steady_clock::now() + 6s;
        do {
            std::this_thread::sleep_for(80ms);
            bool pending = false;
            if (!Poll(&pending))
                return false;
            if (!pending) {
                Report(kRemoteLoaded, nullptr, command.initial);
                return true;
            }
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }

    bool Send(const std::string& path)
    {
        std::vector<std::string> headers{peer::kHeader};
        if (path.compare(0, 7, "volume/") != 0) {
            if (id.empty())
                return true;
            headers.push_back("X-Amp-Current: " + id);
        }
        auto response = Http::Peer(base + path, headers, true);
        if (response.status == 409)
            return Poll();
        if (path == "stop")
            Retire();
        if (path == "play" || path == "pause")
            state = path == "play" ? kPlaying : kPaused;
        return response.ok();
    }

    void Run()
    {
        base = "http://" + device.host + ":" + std::to_string(device.port) + "/v1/";
        if (!peer::LocalAddress(device.host) || !Poll()) {
            Report(kRemoteFailed, "Amp is unavailable or using another output");
            return;
        }
        for (;;) {
            Command command;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait_for(lock, id.empty() ? 2s : 400ms, [&] { return quit || !commands.empty(); });
                if (quit) {
                    lock.unlock();
                    if (stop)
                        Send("stop");
                    Retire();
                    return;
                }
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                }
            }
            bool ok = command.path.empty() ? Poll()
                : command.path == "stream" ? Load(command) : Send(command.path);
            if (!ok) {
                Send("stop");
                Retire();
                Report(kRemoteFailed, "Amp could not continue playback");
                return;
            }
        }
    }
};

AmpOutput::AmpOutput(const RemoteDevice& device, const std::shared_ptr<MediaServer>& server,
    const BMessenger& control, int32 session)
    : RemoteOutput(device, session), fShared(std::make_shared<Shared>())
{
    fShared->server = server;
    fShared->device = device;
    fShared->control = control;
    fShared->session = session;
}

AmpOutput::~AmpOutput() { Release(false, false); }
void AmpOutput::Connect() { fThread = std::thread(&Shared::Run, fShared); }

void AmpOutput::Load(int32 generation, const RemoteTrack& track, int64_t startMs, bool play, bool initial)
{
    fShared->Push({"stream", generation, track, startMs, play, initial});
}

void AmpOutput::Play() { fShared->Push({"play"}); }
void AmpOutput::Pause() { fShared->Push({"pause"}); }
void AmpOutput::Stop() { fShared->Push({"stop"}); }
void AmpOutput::Seek(int64_t ms) { fShared->Push({"seek/" + std::to_string(ms)}); }
void AmpOutput::SetVolume(float volume)
{
    fShared->volume = volume;
    fShared->Push({"volume/" + std::to_string(int(volume * 100 + 0.5f))});
}

float AmpOutput::Volume() const { return fShared->volume; }
int64_t AmpOutput::PositionMs() const { return fShared->position; }

void AmpOutput::Release(bool stopPlayback, bool wait)
{
    if (!fThread.joinable())
        return;
    {
        std::lock_guard<std::mutex> lock(fShared->mutex);
        fShared->quit = true;
        fShared->stop = stopPlayback;
        fShared->wake.notify_one();
    }
    if (wait)
        fThread.join();
    else
        fThread.detach();
}

} // namespace amp
