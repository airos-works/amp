#include "CastOutput.h"
#include "Messages.h"
#include "StereoSource.h"
#include "core/Cast.h"
#include "core/MediaServer.h"
#include "core/Model.h"
#include "core/Sonos.h"
#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unistd.h>

namespace amp {

namespace {

int64_t NowMs()
{
    return system_time() / 1000;
}

const int64_t kPollInterval = 1000;      // ms between asking for the media status
const int64_t kVolumeQuiet = 2500;       // after we set the volume, its echo is not news
const int64_t kWatchGap = 15000;         // no look for longer: we were not watching (asleep)

std::string Extension(const std::string& path)
{
    size_t dot = path.rfind('.');
    return dot == std::string::npos ? std::string() : ToLower(path.substr(dot + 1));
}

std::string TempPath(int number)
{
    BPath temp;
    if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &temp) != B_OK)
        temp.SetTo("/tmp");
    char name[64];
    snprintf(name, sizeof(name), "/amp-cast-%d-%d.wav", (int)getpid(), number);
    return std::string(temp.Path()) + name;
}

struct Command {
    enum Kind { kConnect, kLoad, kPlay, kPause, kStop, kSeek } kind;
    explicit Command(Kind what) : kind(what) {}
    int32 generation = 0;
    RemoteTrack track;
    int64_t ms = 0;
    bool play = false;
    bool initial = false;
};

} // namespace

struct CastOutput::Shared {
    RemoteDevice device;
    std::shared_ptr<MediaServer> server;
    BMessenger control;
    int32 session = 0;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Command> queue;
    bool quit = false;
    bool stopOnQuit = false;
    bool volumeDirty = false;
    int volumeWanted = 0;
    std::atomic<uint32_t> serial{0};

    std::atomic<int> volume{-1};               // 0..100
    std::atomic<int64_t> volumeSetAt{0};
    std::atomic<int64_t> positionMs{0};
    std::atomic<int64_t> durationMs{0};
    std::atomic<int64_t> positionAt{0};
    std::atomic<bool> playing{false};

    void Post(RemoteEvent event, BMessage& message)
    {
        message.what = kMsgRemoteEvent;
        message.AddInt32("event", event);
        message.AddInt32("session", session);
        control.SendMessage(&message);
    }

    void Enqueue(const Command& command)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            queue.push_back(command);
            serial++;
        }
        wake.notify_one();
    }

    int64_t Position() const
    {
        int64_t position = positionMs;
        if (playing)
            position += NowMs() - positionAt;
        int64_t duration = durationMs;
        if (duration > 0 && position > duration)
            position = duration;
        return position < 0 ? 0 : position;
    }

    void SetPosition(int64_t position, bool isPlaying)
    {
        positionMs = position;
        positionAt = NowMs();
        playing = isPlaying;
    }
};

bool CastOutput::Playable(const std::string& path)
{
    std::string extension = Extension(path);
    if (extension == "mp3" || extension == "flac" || extension == "ogg" || extension == "oga"
        || extension == "opus" || extension == "wav" || extension == "aac" || extension == "webm")
        return true;
    if (extension == "m4a" || extension == "mp4" || extension == "m4b") {
        // AAC plays; Apple Lossless in the same box does not
        std::string error;
        std::unique_ptr<StereoSource> source = StereoSource::Open(path, error);
        return source && !source->AppleLossless();
    }
    return false;
}

CastOutput::CastOutput(const RemoteDevice& device, const std::shared_ptr<MediaServer>& server,
    const BMessenger& control, int32 session)
    : RemoteOutput(device, session), fShared(std::make_shared<Shared>())
{
    fShared->device = device;
    fShared->server = server;
    fShared->control = control;
    fShared->session = session;
    std::shared_ptr<Shared> shared = fShared;
    fThread = std::thread([shared] { Run(shared); });
}

CastOutput::~CastOutput()
{
    if (!fReleased)
        Release(false, false);
}

void CastOutput::Release(bool stopPlayback, bool wait)
{
    if (fReleased)
        return;
    fReleased = true;
    {
        std::lock_guard<std::mutex> lock(fShared->mutex);
        fShared->quit = true;
        fShared->stopOnQuit = stopPlayback;
        fShared->queue.clear();
    }
    fShared->wake.notify_one();
    if (wait && fThread.joinable())
        fThread.join();
    else if (fThread.joinable())
        fThread.detach();
}

void CastOutput::Connect()
{
    fShared->Enqueue(Command(Command::kConnect));
}

void CastOutput::Load(int32 generation, const RemoteTrack& track, int64_t startMs, bool play, bool initial)
{
    Command command(Command::kLoad);
    command.generation = generation;
    command.track = track;
    command.ms = startMs;
    command.play = play;
    command.initial = initial;
    fShared->durationMs = track.durationMs;
    fShared->SetPosition(startMs, false);
    fShared->Enqueue(command);
}

void CastOutput::Play()
{
    fShared->SetPosition(fShared->Position(), true);
    fShared->Enqueue(Command(Command::kPlay));
}

void CastOutput::Pause()
{
    fShared->SetPosition(fShared->Position(), false);
    fShared->Enqueue(Command(Command::kPause));
}

void CastOutput::Stop()
{
    fShared->SetPosition(0, false);
    fShared->Enqueue(Command(Command::kStop));
}

void CastOutput::Seek(int64_t positionMs)
{
    fShared->SetPosition(positionMs, fShared->playing);
    Command command(Command::kSeek);
    command.ms = positionMs;
    fShared->Enqueue(command);
}

void CastOutput::SetVolume(float volume)
{
    int value = (int)(volume * 100 + 0.5f);
    value = value < 0 ? 0 : (value > 100 ? 100 : value);
    {
        std::lock_guard<std::mutex> lock(fShared->mutex);
        fShared->volumeWanted = value;
        fShared->volumeDirty = true;
    }
    fShared->volume = value;
    fShared->volumeSetAt = NowMs();
    fShared->wake.notify_one();
}

float CastOutput::Volume() const
{
    int volume = fShared->volume;
    return volume < 0 ? -1.0f : volume / 100.0f;
}

int64_t CastOutput::PositionMs() const
{
    return fShared->Position();
}

void CastOutput::Run(std::shared_ptr<Shared> s)
{
    cast::Client client;
    bool connected = false;
    bool loaded = false;            // a song of ours is on the device
    int32 generation = 0;
    std::string url;                // ...at this address
    int64_t mediaSession = 0;
    int lastState = -1;
    int64_t nextPoll = 0, lastLook = 0;
    std::string tempFile;           // the WAV copy being served
    int tempNumber = 0;

    auto dropTemp = [&]() {
        if (!tempFile.empty())
            remove(tempFile.c_str());
        tempFile.clear();
    };
    auto fail = [&](const std::string& error) {
        BMessage message;
        message.AddString("error", error.c_str());
        s->Post(kRemoteFailed, message);
        client.Close();
        connected = loaded = false;
    };
    auto refused = [&](const char* what, const std::string& error) {
        if (!client.Connected()) {
            fail(error);
            return;
        }
        BMessage message;
        message.AddString("error", (std::string(what) + ": " + error).c_str());
        s->Post(kRemoteError, message);
    };
    auto stoppedElsewhere = [&]() {
        loaded = false;
        s->SetPosition(0, false);
        BMessage message;
        message.AddInt32("generation", generation);
        message.AddInt32("state", kStopped);
        s->Post(kRemoteTransport, message);
    };

    for (;;) {
        Command command(Command::kConnect);
        bool haveCommand = false, setVolume = false, quit = false, stop = false;
        int volume = 0;
        {
            std::unique_lock<std::mutex> lock(s->mutex);
            // connected, the socket is read between commands: wake often
            auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(connected ? 20 : 60000);
            s->wake.wait_until(lock, until, [&] { return s->quit || !s->queue.empty() || s->volumeDirty; });
            if (s->quit) {
                quit = true;
                stop = s->stopOnQuit;
            } else if (!s->queue.empty()) {
                command = s->queue.front();
                s->queue.pop_front();
                haveCommand = true;
            } else if (s->volumeDirty) {
                setVolume = true;
                volume = s->volumeWanted;
                s->volumeDirty = false;
            }
        }
        if (quit) {
            // leaving on purpose closes the media player Amp started there (a TV goes back
            // to what it showed); a device that went away is not told
            if (stop && client.Launched())
                client.StopApp();
            client.Close();
            dropTemp();
            break;
        }
        std::string error;
        if (setVolume) {
            if (connected && !client.SetVolume(volume / 100.0, error))
                refused("Volume", error);
            continue;
        }
        if (haveCommand) {
            switch (command.kind) {
                case Command::kConnect: {
                    if (!client.Connect(s->device.host, s->device.port, error)) {
                        fail(error);
                        break;
                    }
                    connected = true;
                    double level = client.Receiver().volume;
                    s->volume = level < 0 ? 50 : (int)(level * 100 + 0.5);
                    BMessage message;
                    message.AddFloat("volume", s->volume / 100.0f);
                    s->Post(kRemoteReady, message);
                    break;
                }
                case Command::kLoad: {
                    if (!connected)
                        break;
                    BMessage message;
                    message.AddInt32("generation", command.generation);
                    message.AddBool("initial", command.initial);
                    std::string address = sonos::LocalAddressFor(s->device.host);
                    if (address.empty()) {
                        fail("no network route to the device");
                        break;
                    }
                    loaded = false;
                    std::string path = command.track.path;
                    std::string mimeType = MediaServer::MimeTypeFor(path);
                    bool ok = true;
                    dropTemp();
                    if (!Playable(path)) {
                        std::string wav = TempPath(++tempNumber);
                        ok = ConvertToWav(path, wav, error);
                        if (ok) {
                            tempFile = path = wav;
                            mimeType = "audio/wav";
                        }
                    }
                    if (ok) {
                        std::string base = "http://" + address + ":" + std::to_string(s->server->Port());
                        cast::LoadRequest request;
                        request.url = base + s->server->Publish(path);
                        request.contentType = mimeType;
                        request.title = command.track.title;
                        request.artist = command.track.artist;
                        request.album = command.track.album;
                        if (!command.track.artPath.empty())
                            request.artUrl = base + s->server->Publish(command.track.artPath);
                        request.durationMs = command.track.durationMs;
                        request.startMs = command.ms;
                        request.autoplay = command.play;
                        ok = client.Load(request, error);
                        if (ok) {
                            url = request.url;
                            mediaSession = client.Media().mediaSessionId;
                        }
                    }
                    if (!client.Connected()) {
                        fail(error);
                        break;
                    }
                    message.AddBool("ok", ok);
                    if (!ok)
                        message.AddString("error", error.c_str());
                    else {
                        loaded = true;
                        generation = command.generation;
                        lastState = -1;
                        lastLook = NowMs();
                        s->SetPosition(command.ms, command.play);
                        nextPoll = NowMs() + kPollInterval;
                    }
                    s->Post(kRemoteLoaded, message);
                    break;
                }
                case Command::kPlay:
                    if (loaded && !client.Play(error))
                        refused("Play", error);
                    break;
                case Command::kPause:
                    if (loaded && !client.Pause(error))
                        refused("Pause", error);
                    break;
                case Command::kStop:
                    if (loaded && !client.StopMedia(error))
                        refused("Stop", error);
                    loaded = false;
                    break;
                case Command::kSeek:
                    if (loaded && !client.Seek(command.ms, error))
                        refused("Seek", error);
                    break;
            }
            continue;
        }
        if (!connected)
            continue;

        // nothing asked of us: read what the device says
        if (loaded && NowMs() >= nextPoll) {
            nextPoll = NowMs() + kPollInterval;
            client.RequestMediaStatus();
        }
        uint32_t serial = s->serial;
        std::vector<cast::Event> events;
        if (!client.Pump(100, events)) {
            fail("the device stopped answering");
            continue;
        }
        int64_t now = NowMs();
        bool watched = now - lastLook <= kWatchGap;
        if (!events.empty())
            lastLook = now;
        for (const cast::Event& event : events) {
            switch (event.type) {
                case cast::Event::kReceiver: {
                    double level = event.receiver.volume;
                    int value = level < 0 ? -1 : (int)(level * 100 + 0.5);
                    if (value >= 0 && value != s->volume && now - s->volumeSetAt > kVolumeQuiet) {
                        s->volume = value;
                        BMessage message;
                        message.AddFloat("volume", value / 100.0f);
                        s->Post(kRemoteVolume, message);
                    }
                    break;
                }
                case cast::Event::kAppClosed:
                    // another sender took the device, or it was stopped from its app
                    if (loaded)
                        stoppedElsewhere();
                    break;
                case cast::Event::kLoadFailed:
                    break;   // Load reports its own
                case cast::Event::kMedia: {
                    if (!loaded || serial != s->serial)
                        break;   // not ours, or out of date: a command came meanwhile
                    const cast::MediaStatus& media = event.media;
                    if (!media.contentId.empty() && media.contentId != url) {
                        stoppedElsewhere();   // something else plays there now
                        break;
                    }
                    if (media.mediaSessionId != 0 && media.mediaSessionId != mediaSession) {
                        stoppedElsewhere();
                        break;
                    }
                    if (media.playerState == "IDLE") {
                        if (media.idleReason == "FINISHED" && watched) {
                            loaded = false;
                            s->SetPosition(s->Position(), false);
                            BMessage message(kMsgTrackFinished);
                            message.AddInt32("generation", generation);
                            s->control.SendMessage(&message);
                        } else if (media.idleReason == "ERROR") {
                            loaded = false;
                            BMessage message;
                            message.AddInt32("generation", generation);
                            message.AddBool("initial", false);
                            message.AddBool("ok", false);
                            message.AddString("error", "the device could not play it");
                            s->Post(kRemoteLoaded, message);
                        } else if (!media.idleReason.empty() || media.mediaSessionId == 0)
                            stoppedElsewhere();
                        break;
                    }
                    bool playing = media.playerState == "PLAYING" || media.playerState == "BUFFERING";
                    if (media.duration > 0)
                        s->durationMs = (int64_t)(media.duration * 1000);
                    int64_t reported = (int64_t)(media.currentTime * 1000);
                    if (!playing || s->playing != playing || std::llabs(s->Position() - reported) > 1500)
                        s->SetPosition(reported, media.playerState == "PLAYING");
                    int state = media.playerState == "PAUSED" ? kPaused
                        : (media.playerState == "PLAYING" ? kPlaying : -1);
                    if (state >= 0 && state != lastState) {
                        lastState = state;
                        BMessage message;
                        message.AddInt32("generation", generation);
                        message.AddInt32("state", state);
                        s->Post(kRemoteTransport, message);
                    }
                    break;
                }
            }
        }
    }
}

} // namespace amp
