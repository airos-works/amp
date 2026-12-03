#include "Cast.h"
#include "Json.h"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace amp {
namespace cast {

const char* const kConnection = "urn:x-cast:com.google.cast.tp.connection";
const char* const kHeartbeat = "urn:x-cast:com.google.cast.tp.heartbeat";
const char* const kReceiver = "urn:x-cast:com.google.cast.receiver";
const char* const kMedia = "urn:x-cast:com.google.cast.media";
const char* const kDefaultMediaReceiver = "CC1AD845";

namespace {

void PutVarint(std::string& out, uint64_t value)
{
    while (value >= 0x80) {
        out.push_back((char)(value | 0x80));
        value >>= 7;
    }
    out.push_back((char)value);
}

bool GetVarint(const std::string& data, size_t& at, uint64_t& value)
{
    value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (at >= data.size())
            return false;
        uint8_t byte = (uint8_t)data[at++];
        value |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80))
            return true;
    }
    return false;
}

void PutString(std::string& out, int field, const std::string& value)
{
    PutVarint(out, (uint64_t)(field << 3 | 2));
    PutVarint(out, value.size());
    out += value;
}

} // namespace

std::string Encode(const Message& message)
{
    // CastMessage: 1 protocol_version (0: CASTV2_1_0), 2 source_id, 3 destination_id,
    // 4 namespace, 5 payload_type (0: STRING), 6 payload_utf8
    std::string out;
    PutVarint(out, 1 << 3 | 0);
    PutVarint(out, 0);
    PutString(out, 2, message.source);
    PutString(out, 3, message.destination);
    PutString(out, 4, message.space);
    PutVarint(out, 5 << 3 | 0);
    PutVarint(out, 0);
    PutString(out, 6, message.payload);
    return out;
}

bool Decode(const std::string& data, Message& message)
{
    message = Message();
    message.source.clear();
    message.destination.clear();
    size_t at = 0;
    while (at < data.size()) {
        uint64_t key;
        if (!GetVarint(data, at, key))
            return false;
        int field = (int)(key >> 3), type = (int)(key & 7);
        if (type == 0) {
            uint64_t ignored;
            if (!GetVarint(data, at, ignored))
                return false;
        } else if (type == 2) {
            uint64_t length;
            if (!GetVarint(data, at, length) || at + length > data.size())
                return false;
            std::string value = data.substr(at, (size_t)length);
            at += (size_t)length;
            switch (field) {
                case 2: message.source = value; break;
                case 3: message.destination = value; break;
                case 4: message.space = value; break;
                case 6: message.payload = value; break;
                default: break;   // 7: binary payloads, not used here
            }
        } else if (type == 5) {
            at += 4;
        } else if (type == 1) {
            at += 8;
        } else
            return false;
    }
    return at == data.size();
}

// #pragma mark - Channel

struct Channel::Tls {
    SSL_CTX* context = nullptr;
    SSL* ssl = nullptr;
    int socket = -1;

    ~Tls()
    {
        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        if (context)
            SSL_CTX_free(context);
        if (socket >= 0)
            close(socket);
    }
};

Channel::Channel() = default;

Channel::~Channel()
{
    Close();
}

bool Channel::Open() const
{
    return fTls && fTls->ssl;
}

void Channel::Close()
{
    fTls.reset();
    fBuffer.clear();
}

bool Channel::Connect(const std::string& host, int port, int timeoutMs, std::string& error)
{
    Close();
    std::unique_ptr<Tls> tls(new Tls());
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        error = "not an address: " + host;
        return false;
    }
    tls->socket = socket(AF_INET, SOCK_STREAM, 0);
    if (tls->socket < 0) {
        error = strerror(errno);
        return false;
    }
    int flags = fcntl(tls->socket, F_GETFL, 0);
    fcntl(tls->socket, F_SETFL, flags | O_NONBLOCK);
    int result = connect(tls->socket, (sockaddr*)&address, sizeof(address));
    if (result != 0 && errno != EINPROGRESS) {
        error = strerror(errno);
        return false;
    }
    if (result != 0) {
        pollfd pfd{tls->socket, POLLOUT, 0};
        int problem = 0;
        socklen_t length = sizeof(problem);
        if (poll(&pfd, 1, timeoutMs) <= 0) {
            error = "the device did not answer";
            return false;
        }
        getsockopt(tls->socket, SOL_SOCKET, SO_ERROR, &problem, &length);
        if (problem != 0) {
            error = strerror(problem);
            return false;
        }
    }
    fcntl(tls->socket, F_SETFL, flags & ~O_NONBLOCK);
    int one = 1;
    setsockopt(tls->socket, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // a read or write that stalls mid-record gives up rather than hanging the worker
    timeval timeout{(time_t)(timeoutMs / 1000), (suseconds_t)(timeoutMs % 1000) * 1000};
    setsockopt(tls->socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(tls->socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    tls->context = SSL_CTX_new(TLS_client_method());
    if (!tls->context) {
        error = "cannot start TLS";
        return false;
    }
    // Cast devices present a certificate of their own, signed by Google's device CA; the
    // connection is for privacy on the LAN, not to prove who the device is
    SSL_CTX_set_verify(tls->context, SSL_VERIFY_NONE, nullptr);
    tls->ssl = SSL_new(tls->context);
    SSL_set_fd(tls->ssl, tls->socket);
    if (SSL_connect(tls->ssl) != 1) {
        unsigned long code = ERR_get_error();
        char text[160] = "the secure connection failed";
        if (code)
            ERR_error_string_n(code, text, sizeof(text));
        error = text;
        SSL_free(tls->ssl);
        tls->ssl = nullptr;
        return false;
    }
    fTls = std::move(tls);
    return true;
}

bool Channel::Send(const Message& message)
{
    if (!Open())
        return false;
    std::string body = Encode(message);
    std::string frame(4, '\0');
    uint32_t size = (uint32_t)body.size();
    frame[0] = (char)(size >> 24);
    frame[1] = (char)(size >> 16);
    frame[2] = (char)(size >> 8);
    frame[3] = (char)size;
    frame += body;
    size_t at = 0;
    while (at < frame.size()) {
        int written = SSL_write(fTls->ssl, frame.data() + at, (int)(frame.size() - at));
        if (written <= 0) {
            Close();
            return false;
        }
        at += (size_t)written;
    }
    return true;
}

int Channel::Receive(Message& message, int timeoutMs)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (true) {
        if (!Open())
            return -1;
        if (fBuffer.size() >= 4) {
            uint32_t size = (uint32_t)(uint8_t)fBuffer[0] << 24 | (uint32_t)(uint8_t)fBuffer[1] << 16
                | (uint32_t)(uint8_t)fBuffer[2] << 8 | (uint8_t)fBuffer[3];
            if (size > 1 << 20) {
                Close();
                return -1;
            }
            if (fBuffer.size() >= 4 + size) {
                std::string body = fBuffer.substr(4, size);
                fBuffer.erase(0, 4 + size);
                if (Decode(body, message))
                    return 1;
                continue;   // not one we can read: skip it
            }
        }
        if (SSL_pending(fTls->ssl) <= 0) {
            int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0)
                return 0;
            pollfd pfd{fTls->socket, POLLIN, 0};
            int ready = poll(&pfd, 1, left);
            if (ready == 0)
                return 0;
            if (ready < 0 && errno != EINTR) {
                Close();
                return -1;
            }
            if (ready < 0)
                continue;
        }
        char buffer[16384];
        int got = SSL_read(fTls->ssl, buffer, sizeof(buffer));
        if (got <= 0) {
            int reason = SSL_get_error(fTls->ssl, got);
            if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE)
                continue;
            Close();
            return -1;
        }
        fBuffer.append(buffer, (size_t)got);
    }
}

// #pragma mark - Client

namespace {

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

const char* kIdleScreen = "E8C28D3C";   // the backdrop a Chromecast shows when idle

ReceiverStatus ParseReceiver(const Json& status)
{
    ReceiverStatus receiver;
    receiver.valid = true;
    if (status.contains("volume") && status["volume"].is_object()) {
        const Json& volume = status["volume"];
        if (volume.contains("level") && volume["level"].is_number())
            receiver.volume = volume["level"].get<double>();
        if (volume.contains("muted") && volume["muted"].is_boolean())
            receiver.muted = volume["muted"].get<bool>();
    }
    if (status.contains("applications") && status["applications"].is_array()) {
        for (const Json& app : status["applications"]) {
            std::string id = app.value("appId", "");
            if (id.empty() || id == kIdleScreen || app.value("isIdleScreen", false))
                continue;
            receiver.appId = id;
            receiver.sessionId = app.value("sessionId", "");
            receiver.transportId = app.value("transportId", "");
            break;
        }
    }
    return receiver;
}

MediaStatus ParseMedia(const Json& payload)
{
    MediaStatus media;
    media.valid = true;
    if (!payload.contains("status") || !payload["status"].is_array() || payload["status"].empty()) {
        media.playerState = "IDLE";
        return media;
    }
    const Json& status = payload["status"][0];
    if (status.contains("mediaSessionId") && status["mediaSessionId"].is_number())
        media.mediaSessionId = status["mediaSessionId"].get<int64_t>();
    media.playerState = status.value("playerState", "");
    media.idleReason = status.value("idleReason", "");
    if (status.contains("currentTime") && status["currentTime"].is_number())
        media.currentTime = status["currentTime"].get<double>();
    if (status.contains("media") && status["media"].is_object()) {
        const Json& item = status["media"];
        if (item.contains("duration") && item["duration"].is_number())
            media.duration = item["duration"].get<double>();
        media.contentId = item.value("contentId", "");
    }
    return media;
}

} // namespace

Client::Client() = default;

Client::~Client()
{
    Close();
}

bool Client::Connected() const
{
    return fChannel.Open();
}

bool Client::SendJson(const std::string& space, const std::string& destination, const std::string& json)
{
    Message message;
    message.destination = destination;
    message.space = space;
    message.payload = json;
    return fChannel.Send(message);
}

int64_t Client::Request(const std::string& space, const std::string& destination, std::string json)
{
    int64_t id = fNextRequest++;
    // "{...}" -> "{"requestId":n,...}"
    json.insert(1, "\"requestId\":" + std::to_string(id) + (json.size() > 2 ? "," : ""));
    return SendJson(space, destination, json) ? id : 0;
}

void Client::Handle(const Message& message, std::vector<Event>& events, int64_t* answered, std::string* answer,
    std::string* answerType)
{
    Json payload = Json::parse(message.payload, nullptr, false);
    if (!payload.is_object())
        return;
    std::string type = payload.value("type", "");
    int64_t requestId = payload.contains("requestId") && payload["requestId"].is_number()
        ? payload["requestId"].get<int64_t>() : 0;
    // AMP_CAST_DEBUG=1: what the device says (not its heartbeat), on stderr
    static const bool debug = getenv("AMP_CAST_DEBUG") != nullptr;
    if (debug && message.space != kHeartbeat)
        fprintf(stderr, "cast: %s %.400s\n", message.source.c_str(), message.payload.c_str());
    if (message.space == kHeartbeat) {
        if (type == "PING")
            SendJson(kHeartbeat, message.source, "{\"type\":\"PONG\"}");
        return;
    }
    if (message.space == kConnection) {
        if (type == "CLOSE") {
            if (message.source == "receiver-0")
                fChannel.Close();
            else if (message.source == fTransportId) {
                fTransportId.clear();
                fSessionId.clear();
                Event event;
                event.type = Event::kAppClosed;
                events.push_back(event);
            }
        }
        return;
    }
    if (message.space == kReceiver && type == "RECEIVER_STATUS" && payload.contains("status")) {
        fReceiver = ParseReceiver(payload["status"]);
        if (!fTransportId.empty() && fReceiver.transportId != fTransportId) {
            // our app is no longer there: another sender launched its own
            fTransportId.clear();
            fSessionId.clear();
            Event closed;
            closed.type = Event::kAppClosed;
            events.push_back(closed);
        }
        Event event;
        event.type = Event::kReceiver;
        event.receiver = fReceiver;
        events.push_back(event);
    } else if (message.space == kMedia && type == "MEDIA_STATUS") {
        fMedia = ParseMedia(payload);
        Event event;
        event.type = Event::kMedia;
        event.media = fMedia;
        events.push_back(event);
    } else if (message.space == kMedia && (type == "LOAD_FAILED" || type == "LOAD_CANCELLED")) {
        Event event;
        event.type = Event::kLoadFailed;
        event.error = type == "LOAD_FAILED" ? "the device cannot play this song" : "the song was cancelled";
        events.push_back(event);
    }
    if (requestId != 0 && answered) {
        *answered = requestId;
        *answer = message.payload;
        *answerType = type;
    }
}

bool Client::Await(int64_t requestId, int timeoutMs, std::string& type, std::string& payload, std::string& error)
{
    if (requestId == 0) {
        error = "the connection is closed";
        return false;
    }
    int64_t deadline = NowMs() + timeoutMs;
    while (true) {
        int left = (int)(deadline - NowMs());
        if (left <= 0) {
            error = "the device did not answer";
            return false;
        }
        Message message;
        int got = fChannel.Receive(message, left);
        if (got < 0) {
            error = "the device closed the connection";
            return false;
        }
        if (got == 0)
            continue;
        int64_t answered = 0;
        Handle(message, fPending, &answered, &payload, &type);
        if (answered == requestId) {
            if (type == "INVALID_REQUEST" || type == "LAUNCH_ERROR" || type == "LOAD_FAILED"
                || type == "LOAD_CANCELLED") {
                Json json = Json::parse(payload, nullptr, false);
                std::string reason = json.is_object() ? json.value("reason", "") : std::string();
                error = type == "LOAD_FAILED" ? "the device cannot play this song"
                    : (type == "LAUNCH_ERROR" ? "the device cannot start its media player"
                        : "the device refused (" + (reason.empty() ? type : reason) + ")");
                return false;
            }
            return true;
        }
    }
}

bool Client::Connect(const std::string& host, int port, std::string& error)
{
    if (!fChannel.Connect(host, port, 5000, error))
        return false;
    SendJson(kConnection, "receiver-0", "{\"type\":\"CONNECT\"}");
    fLastPing = NowMs();
    std::string type, payload;
    if (!Await(Request(kReceiver, "receiver-0", "{\"type\":\"GET_STATUS\"}"), 5000, type, payload, error)) {
        fChannel.Close();
        return false;
    }
    return true;
}

bool Client::Launch(std::string& error)
{
    if (!fTransportId.empty())
        return true;
    if (fReceiver.appId != kDefaultMediaReceiver) {
        std::string type, payload;
        if (!Await(Request(kReceiver, "receiver-0",
                std::string("{\"type\":\"LAUNCH\",\"appId\":\"") + kDefaultMediaReceiver + "\"}"),
                15000, type, payload, error))
            return false;
        // the app may take a moment more to appear in the status
        int64_t deadline = NowMs() + 10000;
        while (fReceiver.appId != kDefaultMediaReceiver && NowMs() < deadline) {
            Message message;
            int got = fChannel.Receive(message, 500);
            if (got < 0) {
                error = "the device closed the connection";
                return false;
            }
            if (got > 0)
                Handle(message, fPending, nullptr, nullptr, nullptr);
            else
                Request(kReceiver, "receiver-0", "{\"type\":\"GET_STATUS\"}");
        }
        if (fReceiver.appId != kDefaultMediaReceiver) {
            error = "the device did not start its media player";
            return false;
        }
    }
    fTransportId = fReceiver.transportId;
    fSessionId = fReceiver.sessionId;
    SendJson(kConnection, fTransportId, "{\"type\":\"CONNECT\"}");
    // what the player is doing already (a song left there earlier)
    std::string type, payload, ignored;
    Await(Request(kMedia, fTransportId, "{\"type\":\"GET_STATUS\"}"), 5000, type, payload, ignored);
    return true;
}

bool Client::Load(const LoadRequest& request, std::string& error)
{
    if (!Launch(error))
        return false;
    Json metadata = {{"metadataType", 3}, {"title", request.title}};
    if (!request.artist.empty()) {
        metadata["artist"] = request.artist;
        metadata["albumArtist"] = request.artist;
    }
    if (!request.album.empty())
        metadata["albumName"] = request.album;
    if (!request.artUrl.empty())
        metadata["images"] = Json::array({{{"url", request.artUrl}}});
    Json media = {{"contentId", request.url}, {"contentUrl", request.url}, {"contentType", request.contentType},
        {"streamType", "BUFFERED"}, {"metadata", metadata}};
    if (request.durationMs > 0)
        media["duration"] = request.durationMs / 1000.0;
    Json load = {{"type", "LOAD"}, {"sessionId", fSessionId}, {"media", media}, {"autoplay", request.autoplay},
        {"currentTime", request.startMs / 1000.0}};
    std::string type, payload;
    if (!Await(Request(kMedia, fTransportId, load.dump()), 20000, type, payload, error))
        return false;
    // Some devices (a Chromecast Audio) answer the LOAD with no media at all and name the new
    // media session a moment later: wait for it, so that Play, Pause and Seek have it and the
    // statuses that came before it are not taken for the song's.
    auto ours = [&](const MediaStatus& media) {
        return media.mediaSessionId != 0 && (media.contentId.empty() || media.contentId == request.url);
    };
    int64_t deadline = NowMs() + 10000;
    while (!ours(fMedia)) {
        int left = (int)(deadline - NowMs());
        if (left <= 0) {
            error = "the device did not start the song";
            return false;
        }
        Message message;
        int got = fChannel.Receive(message, std::min(left, 1000));
        if (got < 0) {
            error = "the device closed the connection";
            return false;
        }
        if (got == 0) {
            RequestMediaStatus();
            continue;
        }
        Handle(message, fPending, nullptr, nullptr, nullptr);
        if (!fPending.empty() && fPending.back().type == Event::kLoadFailed) {
            error = fPending.back().error;
            fPending.pop_back();
            return false;
        }
        if (fMedia.valid && fMedia.playerState == "IDLE" && fMedia.idleReason == "ERROR" && ours(fMedia)) {
            error = "the device cannot play this song";
            return false;
        }
    }
    // what was said about other media sessions (none, the song before) is out of date
    int64_t session = fMedia.mediaSessionId;
    for (size_t i = 0; i < fPending.size();) {
        if (fPending[i].type == Event::kMedia && fPending[i].media.mediaSessionId != session)
            fPending.erase(fPending.begin() + (long)i);
        else
            i++;
    }
    return true;
}

bool Client::Play(std::string& error)
{
    std::string type, payload;
    return Await(Request(kMedia, fTransportId, "{\"type\":\"PLAY\",\"mediaSessionId\":"
        + std::to_string(fMedia.mediaSessionId) + "}"), 5000, type, payload, error);
}

bool Client::Pause(std::string& error)
{
    std::string type, payload;
    return Await(Request(kMedia, fTransportId, "{\"type\":\"PAUSE\",\"mediaSessionId\":"
        + std::to_string(fMedia.mediaSessionId) + "}"), 5000, type, payload, error);
}

bool Client::Seek(int64_t positionMs, std::string& error)
{
    Json seek = {{"type", "SEEK"}, {"mediaSessionId", fMedia.mediaSessionId}, {"currentTime", positionMs / 1000.0}};
    std::string type, payload;
    return Await(Request(kMedia, fTransportId, seek.dump()), 8000, type, payload, error);
}

bool Client::StopMedia(std::string& error)
{
    std::string type, payload;
    return Await(Request(kMedia, fTransportId, "{\"type\":\"STOP\",\"mediaSessionId\":"
        + std::to_string(fMedia.mediaSessionId) + "}"), 5000, type, payload, error);
}

bool Client::SetVolume(double volume, std::string& error)
{
    Json request = {{"type", "SET_VOLUME"}, {"volume", {{"level", std::max(0.0, std::min(1.0, volume))}}}};
    std::string type, payload;
    return Await(Request(kReceiver, "receiver-0", request.dump()), 5000, type, payload, error);
}

void Client::RequestMediaStatus()
{
    if (!fTransportId.empty())
        Request(kMedia, fTransportId, "{\"type\":\"GET_STATUS\"}");
}

void Client::StopApp()
{
    if (fSessionId.empty() || !fChannel.Open())
        return;
    std::string type, payload, error;
    Await(Request(kReceiver, "receiver-0", "{\"type\":\"STOP\",\"sessionId\":\"" + fSessionId + "\"}"), 3000,
        type, payload, error);
    fTransportId.clear();
    fSessionId.clear();
}

void Client::Close()
{
    if (fChannel.Open()) {
        if (!fTransportId.empty())
            SendJson(kConnection, fTransportId, "{\"type\":\"CLOSE\"}");
        SendJson(kConnection, "receiver-0", "{\"type\":\"CLOSE\"}");
    }
    fChannel.Close();
    fTransportId.clear();
    fSessionId.clear();
}

bool Client::Pump(int timeoutMs, std::vector<Event>& events)
{
    events.insert(events.end(), fPending.begin(), fPending.end());
    fPending.clear();
    if (!fChannel.Open())
        return false;
    if (NowMs() - fLastPing >= 5000) {
        fLastPing = NowMs();
        if (!SendJson(kHeartbeat, "receiver-0", "{\"type\":\"PING\"}"))
            return false;
    }
    int64_t deadline = NowMs() + timeoutMs;
    while (true) {
        Message message;
        int got = fChannel.Receive(message, std::max<int>(0, (int)(deadline - NowMs())));
        if (got < 0)
            return false;
        if (got == 0)
            return fChannel.Open();
        Handle(message, events, nullptr, nullptr, nullptr);
        if (NowMs() >= deadline)
            return fChannel.Open();
    }
}

} // namespace cast
} // namespace amp
