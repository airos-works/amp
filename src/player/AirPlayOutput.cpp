#include "AirPlayOutput.h"
#include "Messages.h"
#include "StereoSource.h"
#include "core/AirPlay.h"
#include "core/MediaServer.h"
#include <OS.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>

namespace amp {

namespace {

int64_t NowMs()
{
    return system_time() / 1000;
}

const int64_t kKeepAliveInterval = 2000;  // ms between /feedback calls
const float kDefaultVolume = 0.4f;          // when the receiver does not say what it is at

struct Command {
    enum Kind { kConnect, kLoad, kPlay, kPause, kStop, kSeek } kind;
    explicit Command(Kind what) : kind(what) {}
    int32 generation = 0;
    RemoteTrack track;
    int64_t ms = 0;
    bool play = false;
    bool initial = false;
};

std::string ReadSmallFile(const std::string& path)
{
    std::string bytes;
    if (FILE* file = fopen(path.c_str(), "rb")) {
        char buffer[65536];
        size_t got;
        while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0 && bytes.size() < 4 * 1024 * 1024)
            bytes.append(buffer, got);
        fclose(file);
    }
    return bytes.size() < 4 * 1024 * 1024 ? bytes : std::string();
}

} // namespace

struct AirPlayOutput::Shared {
    RemoteDevice device;
    BMessenger control;
    int32 session = 0;
    std::shared_ptr<airplay::Session> stream;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Command> queue;
    bool quit = false;
    bool stopOnQuit = false;
    bool volumeDirty = false;
    float volumeWanted = 0;
    bool sourceEnded = false;                // the session read a song to its end

    std::atomic<int> volume{-1};             // 0..100
    // where the song playing started on the stream, and whether it is paused (then at pausedMs)
    std::atomic<int64_t> segmentStartMs{0};
    std::atomic<bool> paused{true};
    std::atomic<int64_t> pausedMs{0};
    std::atomic<int64_t> durationMs{0};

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
        }
        wake.notify_one();
    }

    int64_t Position() const
    {
        if (paused)
            return pausedMs;
        int64_t position = segmentStartMs + stream->HeardFrames() * 1000 / airplay::kSampleRate;
        int64_t duration = durationMs;
        return duration > 0 && position > duration ? duration : position;
    }
};

AirPlayOutput::AirPlayOutput(const RemoteDevice& device, const BMessenger& control, int32 session)
    : RemoteOutput(device, session), fShared(std::make_shared<Shared>())
{
    fShared->device = device;
    fShared->control = control;
    fShared->session = session;
    fShared->stream = std::make_shared<airplay::Session>(device);
    std::shared_ptr<Shared> shared = fShared;
    fThread = std::thread([shared] { Run(shared); });
}

AirPlayOutput::~AirPlayOutput()
{
    if (!fReleased)
        Release(false, false);
}

void AirPlayOutput::Release(bool stopPlayback, bool wait)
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

void AirPlayOutput::Connect()
{
    fShared->Enqueue(Command(Command::kConnect));
}

void AirPlayOutput::Load(int32 generation, const RemoteTrack& track, int64_t startMs, bool play, bool initial)
{
    Command command(Command::kLoad);
    command.generation = generation;
    command.track = track;
    command.ms = startMs;
    command.play = play;
    command.initial = initial;
    fShared->durationMs = track.durationMs;
    fShared->Enqueue(command);
}

void AirPlayOutput::Play()
{
    fShared->Enqueue(Command(Command::kPlay));
}

void AirPlayOutput::Pause()
{
    // the position stops now, not when the worker gets to it
    fShared->pausedMs = fShared->Position();
    fShared->paused = true;
    fShared->Enqueue(Command(Command::kPause));
}

void AirPlayOutput::Stop()
{
    fShared->pausedMs = 0;
    fShared->paused = true;
    fShared->Enqueue(Command(Command::kStop));
}

void AirPlayOutput::Seek(int64_t positionMs)
{
    if (fShared->paused)
        fShared->pausedMs = positionMs;
    Command command(Command::kSeek);
    command.ms = positionMs;
    fShared->Enqueue(command);
}

void AirPlayOutput::SetVolume(float volume)
{
    {
        std::lock_guard<std::mutex> lock(fShared->mutex);
        fShared->volumeWanted = volume;
        fShared->volumeDirty = true;
    }
    fShared->volume = (int)(volume * 100 + 0.5f);
    fShared->wake.notify_one();
}

float AirPlayOutput::Volume() const
{
    int volume = fShared->volume;
    return volume < 0 ? -1.0f : volume / 100.0f;
}

int64_t AirPlayOutput::PositionMs() const
{
    return fShared->Position();
}

void AirPlayOutput::Run(std::shared_ptr<Shared> s)
{
    airplay::Session& stream = *s->stream;
    bool connected = false;
    bool loaded = false;            // a song is on the stream (playing or paused)
    bool ended = false;             // ...and has been read to its end
    int32 generation = 0;
    RemoteTrack track;
    std::shared_ptr<PcmReader> waiting;   // a song loaded paused: what Play sends
    int64_t nextKeepAlive = 0;
    std::weak_ptr<Shared> weak = s;
    stream.onSourceEnded = [weak] {
        if (std::shared_ptr<Shared> shared = weak.lock()) {
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->sourceEnded = true;
            }
            shared->wake.notify_one();
        }
    };

    auto fail = [&](const std::string& error) {
        BMessage message;
        message.AddString("error", error.c_str());
        s->Post(kRemoteFailed, message);
        stream.Close(false);
        connected = loaded = false;
        s->paused = true;
    };
    // the song from `ms` on, decoded afresh
    auto open = [&](int64_t ms, std::string& error) -> std::shared_ptr<PcmReader> {
        std::unique_ptr<StereoSource> source = StereoSource::Open(track.path, error);
        if (!source)
            return nullptr;
        if (ms > 0 && !source->Seek(ms)) {
            error = "cannot move to the place in the song";
            return nullptr;
        }
        return std::make_shared<PcmReader>(std::move(source));
    };
    auto start = [&](const std::shared_ptr<PcmReader>& reader, int64_t ms) {
        std::string error;
        s->segmentStartMs = ms;
        if (!stream.Play(reader, error)) {
            fail(error);
            return false;
        }
        s->paused = false;
        ended = false;
        return true;
    };

    for (;;) {
        Command command(Command::kConnect);
        bool haveCommand = false, setVolume = false, quit = false, stop = false, sourceEnded = false;
        float volume = 0;
        {
            std::unique_lock<std::mutex> lock(s->mutex);
            auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(connected ? 250 : 60000);
            s->wake.wait_until(lock, until,
                [&] { return s->quit || !s->queue.empty() || s->volumeDirty || s->sourceEnded; });
            if (s->quit) {
                quit = true;
                stop = s->stopOnQuit;
            } else if (s->sourceEnded) {
                sourceEnded = true;
                s->sourceEnded = false;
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
            // nothing plays there without Amp sending it: the session ends either way
            if (stop && loaded)
                stream.Stop();
            stream.Close(connected);
            break;
        }
        std::string error;
        if (sourceEnded) {
            if (loaded && !s->paused) {
                // the song has been sent to its end and is heard to it in a moment: the next
                // one goes straight after it
                ended = true;
                BMessage message(kMsgTrackFinished);
                message.AddInt32("generation", generation);
                s->control.SendMessage(&message);
            }
            continue;
        }
        if (setVolume) {
            if (connected && !stream.SetVolume(volume, error)) {
                if (!stream.KeepAlive(error))
                    fail(error);
            }
            continue;
        }
        if (haveCommand) {
            switch (command.kind) {
                case Command::kConnect: {
                    if (!stream.Connect(error)) {
                        fail(error);
                        break;
                    }
                    connected = true;
                    nextKeepAlive = NowMs() + kKeepAliveInterval;
                    float current = -1;
                    if (!stream.GetVolume(current)) {
                        // a receiver that does not say starts where the slider will show it
                        current = kDefaultVolume;
                        stream.SetVolume(current, error);
                    }
                    s->volume = (int)(current * 100 + 0.5f);
                    BMessage message;
                    message.AddFloat("volume", current);
                    s->Post(kRemoteReady, message);
                    break;
                }
                case Command::kLoad: {
                    if (!connected)
                        break;
                    BMessage message;
                    message.AddInt32("generation", command.generation);
                    message.AddBool("initial", command.initial);
                    track = command.track;
                    std::shared_ptr<PcmReader> reader = open(command.ms, error);
                    message.AddBool("ok", reader != nullptr);
                    if (!reader) {
                        message.AddString("error", error.c_str());
                        s->Post(kRemoteLoaded, message);
                        break;
                    }
                    // straight after the song that just ended, or from scratch
                    bool follow = loaded && ended && !s->paused && command.play && command.ms == 0
                        && !command.initial;
                    generation = command.generation;
                    waiting.reset();
                    if (follow && stream.Queue(reader)) {
                        s->segmentStartMs = 0;
                        ended = false;
                    } else if (command.play) {
                        if (!start(reader, command.ms))
                            break;
                    } else {
                        stream.Stop();
                        waiting = reader;
                        s->pausedMs = command.ms;
                        s->paused = true;
                        ended = false;
                    }
                    loaded = true;
                    s->Post(kRemoteLoaded, message);
                    stream.SetMetadata(track.title, track.artist, track.album);
                    if (!track.artPath.empty())
                        stream.SetArtwork(ReadSmallFile(track.artPath), MediaServer::MimeTypeFor(track.artPath));
                    stream.SetProgress(command.ms, track.durationMs);
                    break;
                }
                case Command::kPlay: {
                    if (!loaded || !s->paused)
                        break;
                    std::shared_ptr<PcmReader> reader = waiting;
                    int64_t from = s->pausedMs;
                    waiting.reset();
                    if (!reader)
                        reader = open(from, error);
                    if (!reader) {
                        BMessage message;
                        message.AddString("error", ("Play: " + error).c_str());
                        s->Post(kRemoteError, message);
                        break;
                    }
                    if (start(reader, from))
                        stream.SetProgress(from, track.durationMs);
                    break;
                }
                case Command::kPause:
                    if (loaded) {
                        stream.Stop();
                        waiting.reset();
                    }
                    break;
                case Command::kStop:
                    stream.Stop();
                    waiting.reset();
                    loaded = false;
                    break;
                case Command::kSeek: {
                    if (!loaded)
                        break;
                    std::shared_ptr<PcmReader> reader = open(command.ms, error);
                    if (!reader) {
                        BMessage message;
                        message.AddString("error", ("Seek: " + error).c_str());
                        s->Post(kRemoteError, message);
                        break;
                    }
                    if (s->paused) {
                        waiting = reader;
                        s->pausedMs = command.ms;
                    } else if (start(reader, command.ms))
                        stream.SetProgress(command.ms, track.durationMs);
                    break;
                }
            }
            continue;
        }
        if (connected && NowMs() >= nextKeepAlive) {
            nextKeepAlive = NowMs() + kKeepAliveInterval;
            if (!stream.KeepAlive(error))
                fail(error.empty() ? "the receiver stopped answering" : error);
        }
    }
}

} // namespace amp
