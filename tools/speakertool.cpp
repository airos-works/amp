// AirPlay and Google Cast without the application: list every speaker the picker would
// show, and play on an AirPlay receiver or a Cast device. Portable: builds on Haiku and on a
// development host (tools/fake-airplay.py and tools/fake-cast.py stand in for real devices).
//   speakertool list [--all]
//   speakertool airplay <host[:port]> [seconds] [volume 0-100] [file.wav]
//       a 16-bit 44.1 kHz stereo WAV, or a quiet 440 Hz tone; pauses and resumes half-way
//   speakertool cast <host[:port]> <file> [seconds] [volume 0-100]
#include "core/AirPlay.h"
#include "core/Cast.h"
#include "core/MediaServer.h"
#include "core/Mdns.h"
#include "core/Sonos.h"
#include "core/Speakers.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace amp;

namespace {

void SplitHost(const char* text, int defaultPort, std::string& host, int& port)
{
    host = text;
    port = defaultPort;
    size_t colon = host.find(':');
    if (colon != std::string::npos) {
        port = atoi(host.c_str() + colon + 1);
        host.resize(colon);
    }
}

class ToneSource : public airplay::PcmSource {
public:
    explicit ToneSource(double seconds) : fLeft((int64_t)(seconds * airplay::kSampleRate)) {}
    size_t Read(int16_t* frames, size_t count) override
    {
        size_t n = (size_t)std::min<int64_t>((int64_t)count, fLeft);
        for (size_t i = 0; i < n; i++, fFrame++) {
            int16_t value = (int16_t)(std::sin(2 * M_PI * 440.0 * fFrame / airplay::kSampleRate) * 3000);
            frames[i * 2] = frames[i * 2 + 1] = value;
        }
        fLeft -= (int64_t)n;
        return n;
    }

private:
    int64_t fLeft;
    int64_t fFrame = 0;
};

class WavSource : public airplay::PcmSource {
public:
    explicit WavSource(const char* path) : fFile(fopen(path, "rb"))
    {
        if (fFile)
            fseek(fFile, 44, SEEK_SET);   // a plain RIFF header
    }
    ~WavSource() override
    {
        if (fFile)
            fclose(fFile);
    }
    size_t Read(int16_t* frames, size_t count) override
    {
        return fFile ? fread(frames, 4, count, fFile) : 0;
    }

private:
    FILE* fFile;
};

double Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int List(bool all)
{
    std::string sonosError, networkError;
    std::vector<RemoteDevice> rooms;
    std::thread sonosThread([&] { rooms = sonos::Discover(1500, &sonosError); });
    std::vector<mdns::Service> services = mdns::Browse({"_airplay._tcp.local", "_googlecast._tcp.local"}, 1800,
        &networkError);
    sonosThread.join();
    std::vector<RemoteDevice> network;
    for (const mdns::Service& service : services) {
        RemoteDevice device;
        bool ok = service.type == "_airplay._tcp.local" ? speakers::FromAirPlayService(service, device)
            : speakers::FromCastService(service, device);
        if (all)
            printf("  %-28s %-22s %s:%d %s\n", service.instance.c_str(), service.type.c_str(),
                service.address.c_str(), service.port, ok ? "" : "(not a speaker)");
        if (ok)
            network.push_back(device);
    }
    if (!sonosError.empty())
        fprintf(stderr, "Sonos: %s\n", sonosError.c_str());
    if (!networkError.empty())
        fprintf(stderr, "mDNS: %s\n", networkError.c_str());
    std::vector<RemoteDevice> merged = speakers::Merge(rooms, network);
    for (const RemoteDevice& device : merged)
        printf("%-24s %-18s %-12s %s:%d  %s\n", device.name.c_str(), speakers::KindLabel(device).c_str(),
            speakers::ProtocolName(device.kind).c_str(), device.host.c_str(), device.port, device.uuid.c_str());
    return merged.empty() ? 1 : 0;
}

int PlayAirPlay(int argc, char** argv)
{
    RemoteDevice device;
    device.kind = RemoteDevice::kAirPlay;
    SplitHost(argv[2], 7000, device.host, device.port);
    device.name = device.host;
    double seconds = argc > 3 ? atof(argv[3]) : 6;
    int volume = argc > 4 ? atoi(argv[4]) : 10;
    airplay::Session session(device);
    std::string error;
    double start = Now();
    if (!session.Connect(error)) {
        fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    printf("connected in %.2f s; latency %d ms\n", Now() - start, session.LatencyMs());
    float current = -1;
    if (session.GetVolume(current))
        printf("volume was %.0f\n", current * 100);
    if (!session.SetVolume(volume / 100.0f, error))
        fprintf(stderr, "volume: %s\n", error.c_str());
    session.SetMetadata("Test tone", "Amp", "speakertool");
    bool ended = false;
    session.onSourceEnded = [&] { ended = true; };
    std::shared_ptr<airplay::PcmSource> source;
    if (argc > 5)
        source = std::make_shared<WavSource>(argv[5]);
    else
        source = std::make_shared<ToneSource>(seconds);
    if (!session.Play(source, error)) {
        fprintf(stderr, "play: %s\n", error.c_str());
        return 1;
    }
    bool paused = false, resumed = false;
    double playStart = Now();
    while (!session.Drained() && Now() - playStart < seconds + 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        printf("  %.1f s heard%s\n", session.HeardFrames() / (double)airplay::kSampleRate, ended ? " (all sent)" : "");
        if (!paused && Now() - playStart > seconds / 2) {
            paused = true;
            int64_t heard = session.HeardFrames();
            session.Stop();
            printf("paused at %.2f s\n", heard / (double)airplay::kSampleRate);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            source = std::make_shared<ToneSource>(seconds / 2);
            ended = false;
            if (!session.Play(source, error))
                fprintf(stderr, "resume: %s\n", error.c_str());
            resumed = true;
        }
        if (!session.KeepAlive(error)) {
            fprintf(stderr, "keepalive: %s\n", error.c_str());
            return 1;
        }
    }
    printf("done%s\n", resumed ? " (paused and resumed once)" : "");
    // leave the receiver as loud as it was
    if (current >= 0 && session.SetVolume(current, error))
        printf("volume back to %.0f\n", current * 100);
    session.Close(true);
    return 0;
}

int PlayCast(int argc, char** argv)
{
    if (argc < 4)
        return 2;
    std::string host;
    int port;
    SplitHost(argv[2], 8009, host, port);
    double seconds = argc > 4 ? atof(argv[4]) : 10;
    int volume = argc > 5 ? atoi(argv[5]) : -1;
    cast::Client client;
    std::string error;
    if (!client.Connect(host, port, error)) {
        fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    double before = client.Receiver().volume;
    printf("connected: volume %.2f, app \"%s\"\n", before, client.Receiver().appId.c_str());
    if (volume >= 0 && !client.SetVolume(volume / 100.0, error))
        fprintf(stderr, "volume: %s\n", error.c_str());
    MediaServer server;
    if (!server.Start(error)) {
        fprintf(stderr, "server: %s\n", error.c_str());
        return 1;
    }
    cast::LoadRequest request;
    request.url = "http://" + sonos::LocalAddressFor(host) + ":" + std::to_string(server.Port()) + server.Publish(argv[3]);
    request.contentType = MediaServer::MimeTypeFor(argv[3]);
    request.title = "speakertool";
    if (!client.Load(request, error)) {
        fprintf(stderr, "load: %s\n", error.c_str());
        return 1;
    }
    printf("loaded %s\n", request.url.c_str());
    double start = Now();
    bool paused = false;
    while (Now() - start < seconds) {
        std::vector<cast::Event> events;
        if (!client.Pump(1000, events)) {
            fprintf(stderr, "connection lost\n");
            return 1;
        }
        client.RequestMediaStatus();
        for (const cast::Event& event : events) {
            if (event.type == cast::Event::kMedia)
                printf("  %s %.1f/%.1f %s\n", event.media.playerState.c_str(), event.media.currentTime,
                    event.media.duration, event.media.idleReason.c_str());
            else if (event.type == cast::Event::kReceiver)
                printf("  volume %.2f app %s\n", event.receiver.volume, event.receiver.appId.c_str());
            else
                printf("  event %d %s\n", event.type, event.error.c_str());
        }
        if (!paused && Now() - start > seconds / 2) {
            paused = true;
            if (!client.Pause(error) || !client.Seek(1000, error) || !client.Play(error))
                fprintf(stderr, "pause/seek/play: %s\n", error.c_str());
            else
                printf("paused, sought to 1 s, playing again\n");
        }
    }
    if (volume >= 0 && client.SetVolume(before, error))
        printf("volume back to %.2f\n", before);
    client.StopApp();
    client.Close();
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s list [--all] | airplay <host[:port]> [s] [vol] [wav] | cast <host[:port]> <file> [s] [vol]\n",
            argv[0]);
        return 2;
    }
    std::string command = argv[1];
    if (command == "list")
        return List(argc > 2 && strcmp(argv[2], "--all") == 0);
    if (command == "airplay" && argc > 2)
        return PlayAirPlay(argc, argv);
    if (command == "cast")
        return PlayCast(argc, argv);
    return 2;
}
