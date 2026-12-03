// Google Cast (Chromecast, Google/Nest speakers, TVs with Chromecast built in): the
// CASTV2 channel. A TLS connection to the device (port 8009; its certificate is its own and
// not checked) carrying length-prefixed protobuf CastMessages, each a JSON payload in a
// namespace between a sender and a receiver id. Amp has the device launch its Default Media
// Receiver and LOAD songs by URL from Amp's media server, as with Sonos. Portable C++ over
// POSIX sockets and OpenSSL.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace amp {
namespace cast {

extern const char* const kConnection;   // urn:x-cast:com.google.cast.tp.connection
extern const char* const kHeartbeat;    // ...tp.heartbeat
extern const char* const kReceiver;     // ...receiver
extern const char* const kMedia;        // ...media
extern const char* const kDefaultMediaReceiver;   // the app id that plays URLs: CC1AD845

struct Message {
    std::string source = "sender-0";
    std::string destination = "receiver-0";
    std::string space;              // the namespace
    std::string payload;            // JSON
};

// The protobuf body, without the length in front (public for the tests).
std::string Encode(const Message& message);
bool Decode(const std::string& data, Message& message);

class Channel {
public:
    Channel();
    ~Channel();

    bool Connect(const std::string& host, int port, int timeoutMs, std::string& error);
    bool Open() const;
    bool Send(const Message& message);
    // 1: a message came; 0: none within `timeoutMs`; -1: the connection is gone.
    int Receive(Message& message, int timeoutMs);
    void Close();

private:
    struct Tls;
    std::unique_ptr<Tls> fTls;
    std::string fBuffer;
};

// What the device says about itself: its volume, and the app it runs.
struct ReceiverStatus {
    bool valid = false;
    double volume = -1;             // 0..1
    bool muted = false;
    std::string appId;              // the app running, or empty
    std::string sessionId;          // ...its session
    std::string transportId;        // ...where its namespaces are spoken to
};

// What the media app plays.
struct MediaStatus {
    bool valid = false;
    int64_t mediaSessionId = 0;
    std::string playerState;        // IDLE, BUFFERING, PLAYING, PAUSED
    std::string idleReason;         // FINISHED, CANCELLED, INTERRUPTED, ERROR (when IDLE)
    double currentTime = 0;         // s
    double duration = 0;            // s, 0 unknown
    std::string contentId;          // the URL playing
};

// What came in while the client was not looking (see Client::Pump).
struct Event {
    enum Type { kReceiver, kMedia, kLoadFailed, kAppClosed };
    Type type = kReceiver;
    ReceiverStatus receiver;
    MediaStatus media;
    std::string error;
};

struct LoadRequest {
    std::string url, contentType;
    std::string title, artist, album, artUrl;
    int64_t durationMs = 0;
    int64_t startMs = 0;
    bool autoplay = true;
};

// A session with one device: the receiver, then the Default Media Receiver on it. The calls
// wait for the answer (a few seconds at most); messages that come meanwhile, and the ones
// Pump reads, become Events. Not thread-safe: one worker uses it.
class Client {
public:
    Client();
    ~Client();

    // Connects and asks for the receiver's status (its volume).
    bool Connect(const std::string& host, int port, std::string& error);
    bool Connected() const;
    const ReceiverStatus& Receiver() const { return fReceiver; }
    const MediaStatus& Media() const { return fMedia; }
    // The media app runs, launched if need be, and is connected to.
    bool Launch(std::string& error);
    bool Launched() const { return !fTransportId.empty(); }
    // Loads a song; true once the device has taken it (its status says so).
    bool Load(const LoadRequest& request, std::string& error);
    bool Play(std::string& error);
    bool Pause(std::string& error);
    bool Seek(int64_t positionMs, std::string& error);
    bool StopMedia(std::string& error);
    bool SetVolume(double volume, std::string& error);
    // Asks for the media status (the answer comes through Pump).
    void RequestMediaStatus();
    // Ends the media app (the device goes back to idle), then leaves it.
    void StopApp();
    // Leaves the device as it is.
    void Close();

    // Reads what comes for up to `timeoutMs`, answers the device's pings and pings it in
    // turn. False when the connection is gone.
    bool Pump(int timeoutMs, std::vector<Event>& events);

private:
    bool SendJson(const std::string& space, const std::string& destination, const std::string& json);
    int64_t Request(const std::string& space, const std::string& destination, std::string json);
    // Waits for the answer to `requestId`; other messages become events.
    bool Await(int64_t requestId, int timeoutMs, std::string& type, std::string& payload, std::string& error);
    void Handle(const Message& message, std::vector<Event>& events, int64_t* answered, std::string* answer,
        std::string* answerType);

    Channel fChannel;
    ReceiverStatus fReceiver;
    MediaStatus fMedia;
    std::string fTransportId, fSessionId;
    int64_t fNextRequest = 1;
    int64_t fLastPing = 0;
    std::vector<Event> fPending;
};

} // namespace cast
} // namespace amp
