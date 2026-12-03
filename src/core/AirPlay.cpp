#include "AirPlay.h"
#include "Crypto.h"
#include "Plist.h"
#include "Sonos.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace amp {
namespace airplay {

namespace {

// TLV types of pair-setup
const uint8_t kTlvMethod = 0x00;
const uint8_t kTlvSalt = 0x02;
const uint8_t kTlvPublicKey = 0x03;
const uint8_t kTlvProof = 0x04;
const uint8_t kTlvState = 0x06;
const uint8_t kTlvError = 0x07;
const uint8_t kTlvFlags = 0x13;

const uint8_t kPayloadType = 0x60;     // 96: real-time audio
const int kResendBuffer = 1024;         // packets kept for retransmission (~8 s)
const uint64_t kNtpEpochOffset = 2208988800ull;   // 1900 -> 1970

std::string Hex(const uint8_t* data, size_t size, bool colons = false)
{
    std::string out;
    char digits[4];
    for (size_t i = 0; i < size; i++) {
        snprintf(digits, sizeof(digits), colons && i + 1 < size ? "%02X:" : "%02X", data[i]);
        out += digits;
    }
    return out;
}

void Put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void Put32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
void Put64(uint8_t* p, uint64_t v)
{
    Put32(p, (uint32_t)(v >> 32));
    Put32(p + 4, (uint32_t)v);
}
uint16_t Get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// This computer's clock as NTP time (32.32 fixed point): the receiver asks for it and the
// sync packets state it. Monotonic, offset to wall-clock time once.
class Clock {
public:
    Clock()
    {
        auto wall = std::chrono::system_clock::now().time_since_epoch();
        fStart = std::chrono::steady_clock::now();
        fBaseNs = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(wall).count()
            + kNtpEpochOffset * 1000000000ull;
    }
    uint64_t Ntp() const
    {
        uint64_t ns = fBaseNs + (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - fStart).count();
        uint64_t seconds = ns / 1000000000ull;
        uint64_t fraction = ((ns % 1000000000ull) << 32) / 1000000000ull;
        return seconds << 32 | fraction;
    }

private:
    std::chrono::steady_clock::time_point fStart;
    uint64_t fBaseNs;
};

double Seconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int UdpSocket(int& port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return -1;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    socklen_t length = sizeof(address);
    if (bind(sock, (sockaddr*)&address, sizeof(address)) != 0
        || getsockname(sock, (sockaddr*)&address, &length) != 0) {
        close(sock);
        return -1;
    }
    port = ntohs(address.sin_port);
    return sock;
}

class BitWriter {
public:
    void Write(uint32_t value, int bits)
    {
        for (int i = bits - 1; i >= 0; i--) {
            if (fBit == 0)
                fOut.push_back(0);
            if ((value >> i) & 1)
                fOut.back() |= (char)(0x80 >> fBit);
            fBit = (fBit + 1) & 7;
        }
    }
    std::string& Out() { return fOut; }

private:
    std::string fOut;
    int fBit = 0;
};

} // namespace

std::string EncodeTlv(const std::vector<std::pair<uint8_t, std::string>>& items)
{
    std::string out;
    for (const auto& item : items) {
        size_t at = 0;
        do {
            size_t piece = std::min<size_t>(255, item.second.size() - at);
            out.push_back((char)item.first);
            out.push_back((char)piece);
            out.append(item.second, at, piece);
            at += piece;
        } while (at < item.second.size());
    }
    return out;
}

std::map<uint8_t, std::string> DecodeTlv(const std::string& data)
{
    std::map<uint8_t, std::string> items;
    size_t at = 0;
    int last = -1;
    while (at + 2 <= data.size()) {
        uint8_t type = (uint8_t)data[at];
        size_t length = (uint8_t)data[at + 1];
        if (at + 2 + length > data.size())
            break;
        std::string value = data.substr(at + 2, length);
        // a value longer than 255 bytes comes in consecutive pieces of the same type
        if (type == last)
            items[type] += value;
        else
            items[type] = value;
        last = type;
        at += 2 + length;
    }
    return items;
}

std::string AlacFrame(const int16_t* samples, size_t count, size_t frames)
{
    BitWriter bits;
    bits.Write(1, 3);           // a channel pair element
    bits.Write(0, 4);           // element instance
    bits.Write(0, 12);          // unused
    bits.Write(1, 1);           // the frame count follows
    bits.Write(0, 2);           // unused
    bits.Write(1, 1);           // not compressed
    bits.Write((uint32_t)frames, 32);
    for (size_t i = 0; i < frames; i++) {
        int16_t left = i < count ? samples[i * 2] : 0;
        int16_t right = i < count ? samples[i * 2 + 1] : 0;
        bits.Write((uint16_t)left, 16);
        bits.Write((uint16_t)right, 16);
    }
    bits.Write(7, 3);           // the end
    return bits.Out();
}

double VolumeToDb(float volume)
{
    if (volume <= 0.001f)
        return -144.0;
    return -30.0 + 30.0 * std::min(1.0f, volume);
}

float DbToVolume(double db)
{
    if (db <= -30.0)
        return 0.0f;
    return (float)std::min(1.0, (db + 30.0) / 30.0);
}

std::string DmapItem(const std::string& title, const std::string& artist, const std::string& album)
{
    auto tag = [](const char* code, const std::string& value) {
        std::string out(code, 4);
        uint8_t size[4];
        Put32(size, (uint32_t)value.size());
        out.append(reinterpret_cast<char*>(size), 4);
        return out + value;
    };
    return tag("mlit", tag("minm", title) + tag("asar", artist) + tag("asal", album));
}

// #pragma mark - Channel

// The RTSP connection: plain until pairing is done, then each direction sealed in blocks of
// at most 1024 bytes ([length, 2 bytes LE][ciphertext][tag]; the length is the AAD, the nonce
// a per-direction counter).
class Session::Channel {
public:
    ~Channel() { Close(); }

    bool Connect(const std::string& host, int port, int timeoutMs, std::string& error)
    {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
            error = "not an address: " + host;
            return false;
        }
        fSocket = socket(AF_INET, SOCK_STREAM, 0);
        if (fSocket < 0) {
            error = strerror(errno);
            return false;
        }
        int flags = fcntl(fSocket, F_GETFL, 0);
        fcntl(fSocket, F_SETFL, flags | O_NONBLOCK);
        int result = connect(fSocket, (sockaddr*)&address, sizeof(address));
        if (result != 0 && errno != EINPROGRESS) {
            error = strerror(errno);
            Close();
            return false;
        }
        if (result != 0) {
            pollfd pfd{fSocket, POLLOUT, 0};
            int problem = 0;
            socklen_t length = sizeof(problem);
            if (poll(&pfd, 1, timeoutMs) <= 0) {
                error = "the receiver did not answer";
                Close();
                return false;
            }
            getsockopt(fSocket, SOL_SOCKET, SO_ERROR, &problem, &length);
            if (problem != 0) {
                error = strerror(problem);
                Close();
                return false;
            }
        }
        fcntl(fSocket, F_SETFL, flags & ~O_NONBLOCK);
        int one = 1;
        setsockopt(fSocket, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return true;
    }

    void Close()
    {
        if (fSocket >= 0)
            close(fSocket);
        fSocket = -1;
    }

    bool Open() const { return fSocket >= 0; }
    int Socket() const { return fSocket; }

    void Encrypt(const crypto::Bytes& writeKey, const crypto::Bytes& readKey)
    {
        memcpy(fWriteKey, writeKey.data(), 32);
        memcpy(fReadKey, readKey.data(), 32);
        fWriteCount = fReadCount = 0;
        fEncrypted = true;
        fRaw.clear();
        fPlain.clear();
    }

    bool Send(const std::string& data)
    {
        if (!fEncrypted)
            return SendRaw(data);
        std::string out;
        for (size_t at = 0; at < data.size(); at += 1024) {
            size_t size = std::min<size_t>(1024, data.size() - at);
            uint8_t header[2] = {(uint8_t)size, (uint8_t)(size >> 8)};
            uint8_t nonce[12] = {0};
            for (int i = 0; i < 8; i++)
                nonce[4 + i] = (uint8_t)(fWriteCount >> (8 * i));
            fWriteCount++;
            std::string block(size, '\0');
            uint8_t tag[16];
            crypto::Seal(fWriteKey, nonce, header, 2, reinterpret_cast<const uint8_t*>(data.data() + at), size,
                reinterpret_cast<uint8_t*>(&block[0]), tag);
            out.append(reinterpret_cast<char*>(header), 2);
            out += block;
            out.append(reinterpret_cast<char*>(tag), 16);
        }
        return SendRaw(out);
    }

    // Reads one response; false when none came within `timeoutMs`.
    bool Receive(RtspResponse& response, int timeoutMs)
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (true) {
            size_t end = fPlain.find("\r\n\r\n");
            if (end != std::string::npos) {
                std::string head = fPlain.substr(0, end);
                size_t length = 0;
                std::map<std::string, std::string> headers;
                size_t lineStart = head.find("\r\n");
                std::string statusLine = head.substr(0, lineStart);
                while (lineStart != std::string::npos) {
                    size_t lineEnd = head.find("\r\n", lineStart + 2);
                    std::string line = head.substr(lineStart + 2,
                        lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart - 2);
                    size_t colon = line.find(':');
                    if (colon != std::string::npos) {
                        std::string name = line.substr(0, colon);
                        for (char& c : name)
                            c = (char)tolower((unsigned char)c);
                        size_t valueStart = line.find_first_not_of(' ', colon + 1);
                        headers[name] = valueStart == std::string::npos ? std::string() : line.substr(valueStart);
                    }
                    lineStart = lineEnd;
                }
                if (headers.count("content-length"))
                    length = (size_t)strtoul(headers["content-length"].c_str(), nullptr, 10);
                if (fPlain.size() >= end + 4 + length) {
                    response.headers = headers;
                    response.body = fPlain.substr(end + 4, length);
                    fPlain.erase(0, end + 4 + length);
                    size_t space = statusLine.find(' ');
                    response.firstLine = statusLine;
                    response.status = space == std::string::npos ? 0 : atoi(statusLine.c_str() + space + 1);
                    if (response.status == 0)
                        response.error = "an answer Amp cannot read";
                    return response.status != 0;
                }
            }
            int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || fSocket < 0) {
                response.error = fSocket < 0 ? "the connection is closed" : "the receiver did not answer";
                return false;
            }
            pollfd pfd{fSocket, POLLIN, 0};
            if (poll(&pfd, 1, left) <= 0)
                continue;
            char buffer[8192];
            ssize_t size = recv(fSocket, buffer, sizeof(buffer), 0);
            if (size <= 0) {
                Close();
                response.error = "the receiver closed the connection";
                return false;
            }
            if (!fEncrypted) {
                fPlain.append(buffer, (size_t)size);
                continue;
            }
            fRaw.append(buffer, (size_t)size);
            while (fRaw.size() >= 2) {
                size_t blockSize = (uint8_t)fRaw[0] | (size_t)(uint8_t)fRaw[1] << 8;
                if (fRaw.size() < 2 + blockSize + 16)
                    break;
                uint8_t nonce[12] = {0};
                for (int i = 0; i < 8; i++)
                    nonce[4 + i] = (uint8_t)(fReadCount >> (8 * i));
                fReadCount++;
                std::string plain(blockSize, '\0');
                const uint8_t* raw = reinterpret_cast<const uint8_t*>(fRaw.data());
                if (!crypto::Open(fReadKey, nonce, raw, 2, raw + 2, blockSize, raw + 2 + blockSize,
                        reinterpret_cast<uint8_t*>(&plain[0]))) {
                    Close();
                    response.error = "the receiver's answer did not decrypt";
                    return false;
                }
                fPlain += plain;
                fRaw.erase(0, 2 + blockSize + 16);
            }
        }
    }

private:
    bool SendRaw(const std::string& data)
    {
        size_t at = 0;
        while (at < data.size() && fSocket >= 0) {
            ssize_t sent = send(fSocket, data.data() + at, data.size() - at, 0);
            if (sent <= 0) {
                if (sent < 0 && errno == EINTR)
                    continue;
                Close();
                return false;
            }
            at += (size_t)sent;
        }
        return fSocket >= 0;
    }

    int fSocket = -1;
    bool fEncrypted = false;
    uint8_t fWriteKey[32], fReadKey[32];
    uint64_t fWriteCount = 0, fReadCount = 0;
    std::string fRaw, fPlain;
};

// #pragma mark - Media

// What the media thread works from; the session's methods change it under `mutex`.
struct Session::Media {
    std::mutex mutex;
    std::condition_variable wake;
    std::shared_ptr<PcmSource> current, next;
    bool sending = false;
    bool first = true;              // the first packet since a start: marker bit, first sync
    bool ended = false;             // the current source has been read to its end
    bool notified = false;          // ...and onSourceEnded has been called for it
    bool dirty = false;             // packets went out since the last FLUSH
    uint64_t rtpNext = 0;           // the next packet's timestamp (64-bit here, 32 on the wire)
    uint16_t seqNext = 0;
    uint32_t ssrc = 0;
    double anchorTime = 0;          // when rtpAnchor was "now"
    uint64_t rtpAnchor = 0;
    uint64_t segmentStart = 0;      // the current source's first frame
    uint64_t segmentEnd = 0;        // ...and its end, once known
    int64_t frozenHeard = 0;        // what was heard when sending stopped
    double lastSync = 0;
    double endedAt = 0;             // when the current source ended (silence since)
    std::vector<std::string> sent = std::vector<std::string>(kResendBuffer);   // by seq % size
    Clock clock;

    uint64_t RtpNow(double now) const
    {
        return rtpAnchor + (uint64_t)std::max(0.0, (now - anchorTime) * kSampleRate);
    }
};

// #pragma mark - Session

Session::Session(const RemoteDevice& device)
    : fDevice(device), fChannel(new Channel()), fEvents(new Channel()), fMedia(new Media())
{
    crypto::Bytes random = crypto::Random(48);
    fDacpId = Hex(random.data(), 8);
    fActiveRemote = std::to_string(((uint32_t)random[8] << 24 | random[9] << 16 | random[10] << 8 | random[11]) >> 1);
    fSessionId = ((uint32_t)random[12] << 24 | random[13] << 16 | random[14] << 8 | random[15]) >> 1;
    char uuid[40];
    snprintf(uuid, sizeof(uuid), "%s-%s-%s-%s-%s", Hex(&random[16], 4).c_str(), Hex(&random[20], 2).c_str(),
        Hex(&random[22], 2).c_str(), Hex(&random[24], 2).c_str(), Hex(&random[26], 6).c_str());
    fSessionUuid = uuid;
    memcpy(fStreamKey, &random[32], 16);
    crypto::Bytes more = crypto::Random(32);
    memcpy(fStreamKey + 16, more.data(), 16);
    fMedia->ssrc = (uint32_t)more[16] << 24 | more[17] << 16 | more[18] << 8 | more[19];
    fMedia->seqNext = (uint16_t)(more[20] << 8 | more[21]);
    fMedia->rtpNext = (uint32_t)more[22] << 16 | more[23] << 8;
    if (const char* format = getenv("AMP_AIRPLAY_FORMAT"))
        fUseAlac = strcmp(format, "pcm") != 0;
    if (const char* latency = getenv("AMP_AIRPLAY_LATENCY_MS"))
        fLatency = std::max(100, atoi(latency)) * (int64_t)kSampleRate / 1000;
}

Session::~Session()
{
    Close(false);
}

RtspResponse Session::Request(const std::string& method, const std::string& uri,
    const std::vector<std::string>& headers, const std::string& contentType, const std::string& body,
    int timeoutMs)
{
    std::lock_guard<std::mutex> lock(fRtspLock);
    RtspResponse response;
    if (!fChannel->Open()) {
        response.error = "the connection is closed";
        return response;
    }
    std::string request = method + " " + uri + " RTSP/1.0\r\n";
    request += "CSeq: " + std::to_string(++fCSeq) + "\r\n";
    request += "User-Agent: AirPlay/381.13\r\n";
    request += "DACP-ID: " + fDacpId + "\r\n";
    request += "Active-Remote: " + fActiveRemote + "\r\n";
    request += "Client-Instance: " + fDacpId + "\r\n";
    for (const std::string& header : headers)
        request += header + "\r\n";
    if (!contentType.empty())
        request += "Content-Type: " + contentType + "\r\n";
    if (!body.empty() || method == "POST")
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    request += "\r\n";
    request += body;
    if (!fChannel->Send(request)) {
        response.error = "the receiver closed the connection";
        return response;
    }
    fChannel->Receive(response, timeoutMs);
    // AMP_AIRPLAY_DEBUG=1: each request and how it went, on stderr
    static const bool debug = getenv("AMP_AIRPLAY_DEBUG") != nullptr;
    if (debug)
        fprintf(stderr, "airplay: %s %s -> %d %s (%zu bytes)\n", method.c_str(), uri.c_str(), response.status,
            response.error.c_str(), response.body.size());
    if (debug && response.body.compare(0, 6, "bplist") == 0) {
        plist::Value answer;
        if (plist::Read(response.body, answer)) {
            std::function<void(const plist::Value&, int)> dump = [&](const plist::Value& value, int depth) {
                for (const auto& entry : value.entries) {
                    fprintf(stderr, "%*s%s = %lld %s\n", depth * 2 + 2, "", entry.first.c_str(),
                        (long long)entry.second.integer, entry.second.type == plist::Value::kString
                            ? entry.second.bytes.c_str() : "");
                    dump(entry.second, depth + 1);
                }
                for (const plist::Value& item : value.items)
                    dump(item, depth + 1);
            };
            dump(answer, 0);
        }
    }
    return response;
}

bool Session::PairTransient(std::string& error)
{
    std::vector<std::string> headers = {"X-Apple-HKP: 4"};
    std::string m1 = EncodeTlv({{kTlvMethod, std::string(1, '\0')}, {kTlvState, "\x01"}, {kTlvFlags, "\x10"}});
    RtspResponse response = Request("POST", "/pair-setup", headers, "application/octet-stream", m1);
    if (response.status == 403 || response.status == 470) {
        // its AirPlay access is limited to its Home's people, or to devices paired for good
        error = "the receiver only plays for devices it knows (see its AirPlay access setting)";
        return false;
    }
    if (response.status != 200) {
        error = response.status ? "the receiver refused to pair (" + std::to_string(response.status) + ")"
            : response.error;
        return false;
    }
    std::map<uint8_t, std::string> m2 = DecodeTlv(response.body);
    if (m2.count(kTlvError) || !m2.count(kTlvSalt) || !m2.count(kTlvPublicKey)) {
        // a receiver that wants a PIN (an Apple TV set to ask for one) or a password
        error = "the receiver asks for a code to pair, which Amp cannot give it";
        return false;
    }
    crypto::SrpClient srp("Pair-Setup", "3939");
    const std::string& salt = m2[kTlvSalt];
    const std::string& serverKey = m2[kTlvPublicKey];
    if (!srp.Compute(crypto::Bytes(salt.begin(), salt.end()), crypto::Bytes(serverKey.begin(), serverKey.end()))) {
        error = "pairing failed (the receiver's key is unusable)";
        return false;
    }
    crypto::Bytes publicKey = srp.PublicKey();
    std::string m3 = EncodeTlv({{kTlvState, "\x03"},
        {kTlvPublicKey, std::string(publicKey.begin(), publicKey.end())},
        {kTlvProof, std::string(srp.Proof().begin(), srp.Proof().end())}});
    response = Request("POST", "/pair-setup", headers, "application/octet-stream", m3);
    if (response.status != 200) {
        error = response.status ? "pairing failed (" + std::to_string(response.status) + ")" : response.error;
        return false;
    }
    std::map<uint8_t, std::string> m4 = DecodeTlv(response.body);
    const std::string& proof = m4[kTlvProof];
    if (m4.count(kTlvError) || !srp.Verify(crypto::Bytes(proof.begin(), proof.end()))) {
        error = "pairing failed (the receiver did not accept the code)";
        return false;
    }
    crypto::Bytes key = srp.SessionKey();
    fPairKey = key;
    fChannel->Encrypt(crypto::HkdfSha512(key, "Control-Salt", "Control-Write-Encryption-Key", 32),
        crypto::HkdfSha512(key, "Control-Salt", "Control-Read-Encryption-Key", 32));
    return true;
}

bool Session::Connect(std::string& error)
{
    if (!fChannel->Connect(fDevice.host, fDevice.port, 4000, error))
        return false;
    fLocalAddress = sonos::LocalAddressFor(fDevice.host);
    if (fLocalAddress.empty()) {
        error = "no network route to the receiver";
        return false;
    }
    fUri = "rtsp://" + fLocalAddress + "/" + std::to_string(fSessionId);
    if (!PairTransient(error))
        return false;

    int timingPort = 0, controlPort = 0, dataPort = 0;
    fTimingSocket = UdpSocket(timingPort);
    fControlSocket = UdpSocket(controlPort);
    fDataSocket = UdpSocket(dataPort);
    if (fTimingSocket < 0 || fControlSocket < 0 || fDataSocket < 0) {
        error = "cannot open the stream's ports";
        return false;
    }
    // the timing questions start as soon as the session is set up
    fQuit = false;
    fMediaThread = std::thread([this] { RunMedia(); });

    std::string mac = Hex(fStreamKey, 6, true);
    plist::Value session = plist::Value::Dict();
    session.Set("deviceID", plist::Value::String(mac))
        .Set("sessionUUID", plist::Value::String(fSessionUuid))
        .Set("timingPort", plist::Value::Int(timingPort))
        .Set("timingProtocol", plist::Value::String("NTP"))
        .Set("isMultiSelectAirPlay", plist::Value::Bool(true))
        .Set("groupContainsGroupLeader", plist::Value::Bool(false))
        .Set("macAddress", plist::Value::String(mac))
        .Set("model", plist::Value::String("Amp"))
        .Set("name", plist::Value::String("Amp"))
        .Set("osName", plist::Value::String("Haiku"))
        .Set("senderSupportsRelay", plist::Value::Bool(false))
        .Set("sourceVersion", plist::Value::String("366.0"))
        .Set("statsCollectionEnabled", plist::Value::Bool(false));
    RtspResponse response = Request("SETUP", fUri, {}, "application/x-apple-binary-plist", plist::Write(session));
    if (response.status != 200) {
        error = response.status ? "the receiver refused the session (" + std::to_string(response.status) + ")"
            : response.error;
        return false;
    }
    // The event channel: the receiver sends its own requests over it (sealed with keys of
    // its own) and some receivers (Sonos) do not start until it is open. Optional for the rest.
    plist::Value sessionAnswer;
    int eventPort = plist::Read(response.body, sessionAnswer) ? (int)sessionAnswer.IntAt("eventPort") : 0;
    if (eventPort > 0) {
        std::string eventError;
        if (fEvents->Connect(fDevice.host, eventPort, 3000, eventError))
            fEvents->Encrypt(crypto::HkdfSha512(fPairKey, "Events-Salt", "Events-Read-Encryption-Key", 32),
                crypto::HkdfSha512(fPairKey, "Events-Salt", "Events-Write-Encryption-Key", 32));
        else if (getenv("AMP_AIRPLAY_DEBUG"))
            fprintf(stderr, "airplay: event channel: %s\n", eventError.c_str());
    }

    plist::Value stream = plist::Value::Dict();
    stream.Set("audioFormat", plist::Value::Int(fUseAlac ? 0x40000 : 0x400))
        .Set("audioMode", plist::Value::String("default"))
        .Set("controlPort", plist::Value::Int(controlPort))
        .Set("ct", plist::Value::Int(fUseAlac ? 2 : 1))
        .Set("isMedia", plist::Value::Bool(true))
        .Set("latencyMax", plist::Value::Int(88200))
        .Set("latencyMin", plist::Value::Int(11025))
        .Set("shk", plist::Value::Data(fStreamKey, 32))
        .Set("spf", plist::Value::Int(kFramesPerPacket))
        .Set("sr", plist::Value::Int(kSampleRate))
        .Set("type", plist::Value::Int(kPayloadType))
        .Set("supportsDynamicStreamID", plist::Value::Bool(false))
        .Set("streamConnectionID", plist::Value::Int(fSessionId));
    plist::Value setup = plist::Value::Dict();
    setup.Set("streams", plist::Value::Array().Add(stream));
    response = Request("SETUP", fUri, {}, "application/x-apple-binary-plist", plist::Write(setup));
    plist::Value answer;
    if (response.status != 200 || !plist::Read(response.body, answer)) {
        error = response.status ? "the receiver refused the stream (" + std::to_string(response.status) + ")"
            : response.error;
        return false;
    }
    const plist::Value* streams = answer.Get("streams");
    if (!streams || streams->items.empty()) {
        error = "the receiver did not describe the stream";
        return false;
    }
    fRemoteDataPort = (int)streams->items[0].IntAt("dataPort");
    fRemoteControlPort = (int)streams->items[0].IntAt("controlPort");
    if (fRemoteDataPort <= 0) {
        error = "the receiver gave no port for the audio";
        return false;
    }
    char rtpInfo[80];
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        snprintf(rtpInfo, sizeof(rtpInfo), "RTP-Info: seq=%u;rtptime=%u", fMedia->seqNext,
            (uint32_t)fMedia->rtpNext);
    }
    response = Request("RECORD", fUri, {"Range: npt=0-", rtpInfo, "X-Apple-ProtocolVersion: 1"});
    if (response.status != 200) {
        error = response.status ? "the receiver refused to play (" + std::to_string(response.status) + ")"
            : response.error;
        return false;
    }
    fConnected = true;
    return true;
}

bool Session::SetVolume(float volume, std::string& error)
{
    char body[48];
    snprintf(body, sizeof(body), "volume: %.6f\r\n", VolumeToDb(volume));
    RtspResponse response = Request("SET_PARAMETER", fUri, {}, "text/parameters", body);
    if (response.status == 200)
        return true;
    error = response.status ? "the receiver refused the volume" : response.error;
    return false;
}

bool Session::GetVolume(float& volume)
{
    RtspResponse response = Request("GET_PARAMETER", fUri, {}, "text/parameters", "volume\r\n", 3000);
    size_t at = response.body.find("volume:");
    if (response.status != 200 || at == std::string::npos)
        return false;
    volume = DbToVolume(atof(response.body.c_str() + at + 7));
    return true;
}

void Session::SetMetadata(const std::string& title, const std::string& artist, const std::string& album)
{
    char rtpInfo[48];
    snprintf(rtpInfo, sizeof(rtpInfo), "RTP-Info: rtptime=%u", (uint32_t)fMedia->rtpNext);
    Request("SET_PARAMETER", fUri, {rtpInfo}, "application/x-dmap-tagged", DmapItem(title, artist, album), 3000);
}

void Session::SetArtwork(const std::string& bytes, const std::string& mimeType)
{
    if (bytes.empty())
        return;
    char rtpInfo[48];
    snprintf(rtpInfo, sizeof(rtpInfo), "RTP-Info: rtptime=%u", (uint32_t)fMedia->rtpNext);
    Request("SET_PARAMETER", fUri, {rtpInfo}, mimeType, bytes, 5000);
}

void Session::SetProgress(int64_t positionMs, int64_t durationMs)
{
    uint64_t now, start;
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        now = fMedia->sending ? fMedia->RtpNow(Seconds()) - fLatency : fMedia->rtpNext;
    }
    start = now - (uint64_t)(positionMs * kSampleRate / 1000);
    char body[96];
    snprintf(body, sizeof(body), "progress: %u/%u/%u\r\n", (uint32_t)start, (uint32_t)now,
        (uint32_t)(start + (uint64_t)(durationMs * kSampleRate / 1000)));
    Request("SET_PARAMETER", fUri, {}, "text/parameters", body, 3000);
}

bool Session::KeepAlive(std::string& error)
{
    RtspResponse response = Request("POST", "/feedback", {}, std::string(), std::string(), 4000);
    if (response.status != 0)
        return true;    // any answer: it is there
    error = response.error;
    return false;
}

bool Session::Flush()
{
    char rtpInfo[80];
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        snprintf(rtpInfo, sizeof(rtpInfo), "RTP-Info: seq=%u;rtptime=%u", fMedia->seqNext,
            (uint32_t)fMedia->rtpNext);
    }
    RtspResponse response = Request("FLUSH", fUri, {"Range: npt=0-", rtpInfo}, std::string(), std::string(), 4000);
    if (response.status != 0) {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        fMedia->dirty = false;
    }
    if (response.status == 0)
        fLastError = response.error;
    return response.status != 0;
}

bool Session::Play(std::shared_ptr<PcmSource> source, std::string& error)
{
    bool flush;
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        flush = fMedia->dirty;
        fMedia->sending = false;
    }
    if (flush && !Flush()) {
        error = fLastError;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        Media& m = *fMedia;
        m.current = source;
        m.next.reset();
        m.ended = m.notified = false;
        m.first = true;
        m.anchorTime = Seconds();
        m.rtpAnchor = m.rtpNext;
        m.segmentStart = m.rtpNext;
        m.segmentEnd = 0;
        m.lastSync = 0;
        m.sending = true;
    }
    fMedia->wake.notify_all();
    return true;
}

bool Session::Queue(std::shared_ptr<PcmSource> source)
{
    std::lock_guard<std::mutex> lock(fMedia->mutex);
    if (!fMedia->sending)
        return false;
    fMedia->next = source;
    return true;
}

void Session::Stop()
{
    bool flush;
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        flush = fMedia->dirty;
        if (fMedia->sending)
            fMedia->frozenHeard = HeardLocked();
        fMedia->sending = false;
        fMedia->current.reset();
        fMedia->next.reset();
    }
    if (flush)
        Flush();
}

bool Session::Sending() const
{
    std::lock_guard<std::mutex> lock(fMedia->mutex);
    return fMedia->sending;
}

int64_t Session::HeardFrames() const
{
    std::lock_guard<std::mutex> lock(fMedia->mutex);
    return HeardLocked();
}

int64_t Session::HeardLocked() const
{
    const Media& m = *fMedia;
    if (!m.sending)
        return m.frozenHeard;
    uint64_t now = m.RtpNow(Seconds());
    int64_t heard = (int64_t)now - fLatency - (int64_t)m.segmentStart;
    // never past what was sent
    int64_t limit = (int64_t)((m.ended && m.segmentEnd) ? m.segmentEnd : m.rtpNext) - (int64_t)m.segmentStart;
    return std::max<int64_t>(0, std::min(heard, limit));
}

bool Session::Drained() const
{
    std::lock_guard<std::mutex> lock(fMedia->mutex);
    const Media& m = *fMedia;
    return m.sending && m.ended && !m.next
        && (int64_t)m.RtpNow(Seconds()) - fLatency >= (int64_t)m.segmentEnd;
}

void Session::Close(bool teardown)
{
    {
        std::lock_guard<std::mutex> lock(fMedia->mutex);
        fMedia->sending = false;
    }
    if (teardown && fConnected)
        Request("TEARDOWN", fUri, {}, std::string(), std::string(), 2000);
    fConnected = false;
    fQuit = true;
    fMedia->wake.notify_all();
    if (fMediaThread.joinable())
        fMediaThread.join();
    fChannel->Close();
    fEvents->Close();
    for (int* sock : {&fTimingSocket, &fControlSocket, &fDataSocket}) {
        if (*sock >= 0)
            close(*sock);
        *sock = -1;
    }
}

// The receiver's requests on the event channel are only acknowledged.
void Session::AnswerEvents()
{
    static const bool debug = getenv("AMP_AIRPLAY_DEBUG") != nullptr;
    while (fEvents->Open()) {
        RtspResponse request;
        fEvents->Receive(request, 20);
        if (request.firstLine.empty())
            return;   // nothing (more) to read, or the receiver closed it
        if (debug)
            fprintf(stderr, "airplay: event %s (%zu bytes)\n", request.firstLine.c_str(), request.body.size());
        std::string answer = "RTSP/1.0 200 OK\r\nContent-Length: 0\r\nServer: AirTunes/366.0\r\n";
        if (request.headers.count("cseq"))
            answer += "CSeq: " + request.headers["cseq"] + "\r\n";
        fEvents->Send(answer + "\r\n");
    }
}

void Session::RunMedia()
{
    Media& m = *fMedia;
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    inet_pton(AF_INET, fDevice.host.c_str(), &remote.sin_addr);
    sockaddr_in data = remote, control = remote;
    std::vector<int16_t> pcm(kFramesPerPacket * 2);
    std::string packet;

    auto sendSync = [&](double now, bool first) {
        if (fRemoteControlPort <= 0)
            return;
        control.sin_port = htons((uint16_t)fRemoteControlPort);
        uint8_t sync[20];
        uint64_t rtpNow = m.RtpNow(now);
        sync[0] = first ? 0x90 : 0x80;
        sync[1] = 0xD4;
        Put16(sync + 2, 0x0007);
        Put32(sync + 4, (uint32_t)(rtpNow - (uint64_t)fLatency));
        Put64(sync + 8, m.clock.Ntp());
        Put32(sync + 16, (uint32_t)rtpNow);
        sendto(fControlSocket, sync, sizeof(sync), 0, (sockaddr*)&control, sizeof(control));
    };

    while (!fQuit) {
        // what is due: the next packet, or nothing (then the sockets are looked at now and then)
        int timeoutMs = 100;
        {
            std::lock_guard<std::mutex> lock(m.mutex);
            if (m.sending) {
                double due = m.anchorTime + (double)(m.rtpNext - m.rtpAnchor) / kSampleRate - 0.05;
                timeoutMs = std::max(0, std::min(100, (int)((due - Seconds()) * 1000)));
            }
        }
        pollfd fds[3] = {{fTimingSocket, POLLIN, 0}, {fControlSocket, POLLIN, 0}, {fEvents->Socket(), POLLIN, 0}};
        int ready = poll(fds, fEvents->Open() ? 3 : 2, timeoutMs);
        if (fQuit)
            break;
        if (ready > 0 && fEvents->Open() && (fds[2].revents & (POLLIN | POLLHUP | POLLERR)))
            AnswerEvents();
        if (ready > 0 && (fds[0].revents & POLLIN)) {
            // a timing question: answer with when it came and when the answer goes
            uint8_t question[128];
            sockaddr_in from{};
            socklen_t length = sizeof(from);
            ssize_t size = recvfrom(fTimingSocket, question, sizeof(question), 0, (sockaddr*)&from, &length);
            if (size >= 32 && (question[1] & 0x7F) == 0x52) {
                uint64_t received = m.clock.Ntp();
                uint8_t answer[32] = {0x80, 0xD3, 0x00, 0x07};
                memcpy(answer + 8, question + 24, 8);
                Put64(answer + 16, received);
                Put64(answer + 24, m.clock.Ntp());
                sendto(fTimingSocket, answer, sizeof(answer), 0, (sockaddr*)&from, length);
            }
        }
        if (ready > 0 && (fds[1].revents & POLLIN)) {
            // packets the receiver missed
            uint8_t request[64];
            ssize_t size = recv(fControlSocket, request, sizeof(request), 0);
            if (size >= 8 && (request[1] & 0x7F) == 0x55 && fRemoteControlPort > 0) {
                uint16_t firstSeq = Get16(request + 4);
                int count = std::min<int>(Get16(request + 6), 64);
                control.sin_port = htons((uint16_t)fRemoteControlPort);
                std::lock_guard<std::mutex> lock(m.mutex);
                for (int i = 0; i < count; i++) {
                    uint16_t seq = (uint16_t)(firstSeq + i);
                    const std::string& original = m.sent[seq % kResendBuffer];
                    if (original.size() < 12 || Get16(reinterpret_cast<const uint8_t*>(original.data()) + 2) != seq)
                        continue;
                    std::string resend("\x80\xD6\x00\x01", 4);
                    resend += original;
                    sendto(fControlSocket, resend.data(), resend.size(), 0, (sockaddr*)&control, sizeof(control));
                }
            }
        }

        // the audio that is due
        std::function<void()> ended;
        {
            std::lock_guard<std::mutex> lock(m.mutex);
            if (!m.sending)
                continue;
            double now = Seconds();
            if (m.first || now - m.lastSync >= 1.0) {
                sendSync(now, m.first);
                m.lastSync = now;
            }
            data.sin_port = htons((uint16_t)fRemoteDataPort);
            int burst = 0;
            while (m.rtpNext <= m.RtpNow(now) + (uint64_t)(kSampleRate / 20) && burst++ < 64) {
                size_t filled = 0;
                while (filled < (size_t)kFramesPerPacket && (m.current || m.next)) {
                    if (!m.current || m.ended) {
                        if (!m.next)
                            break;
                        // the next song starts right here, mid-packet
                        m.current = m.next;
                        m.next.reset();
                        m.ended = m.notified = false;
                        m.segmentStart = m.rtpNext + filled;
                        m.segmentEnd = 0;
                    }
                    size_t got = m.current->Read(pcm.data() + filled * 2, kFramesPerPacket - filled);
                    if (got == 0) {
                        m.ended = true;
                        m.endedAt = now;
                        m.segmentEnd = m.rtpNext + filled;
                        if (!m.next)
                            break;
                    }
                    filled += got;
                }
                if (m.ended && !m.notified) {
                    m.notified = true;
                    ended = onSourceEnded;
                }
                std::string payload;
                if (fUseAlac)
                    payload = AlacFrame(pcm.data(), filled, kFramesPerPacket);
                else {
                    payload.resize(kFramesPerPacket * 4);
                    for (size_t i = 0; i < (size_t)kFramesPerPacket * 2; i++) {
                        int16_t sample = i < filled * 2 ? pcm[i] : 0;
                        payload[i * 2] = (char)((uint16_t)sample >> 8);
                        payload[i * 2 + 1] = (char)sample;
                    }
                }
                uint8_t header[12];
                header[0] = 0x80;
                header[1] = m.first ? (0x80 | kPayloadType) : kPayloadType;
                Put16(header + 2, m.seqNext);
                Put32(header + 4, (uint32_t)m.rtpNext);
                Put32(header + 8, m.ssrc);
                uint8_t nonce[12] = {0};
                for (int i = 0; i < 2; i++)
                    nonce[4 + i] = (uint8_t)(m.seqNext >> (8 * i));
                packet.assign(reinterpret_cast<char*>(header), 12);
                packet.append(payload.size() + 16 + 8, '\0');
                uint8_t* out = reinterpret_cast<uint8_t*>(&packet[0]);
                crypto::Seal(fStreamKey, nonce, header + 4, 8, reinterpret_cast<const uint8_t*>(payload.data()),
                    payload.size(), out + 12, out + 12 + payload.size());
                memcpy(out + 12 + payload.size() + 16, nonce + 4, 8);
                sendto(fDataSocket, packet.data(), packet.size(), 0, (sockaddr*)&data, sizeof(data));
                m.sent[m.seqNext % kResendBuffer] = packet;
                m.first = false;
                m.dirty = true;
                m.seqNext++;
                m.rtpNext += kFramesPerPacket;
            }
            // a long silence after the end: stop sending (the receiver is told nothing; a
            // new song starts it again)
            if (m.ended && !m.next && now - m.endedAt > (double)fLatency / kSampleRate + 3.0) {
                m.frozenHeard = (int64_t)(m.segmentEnd - m.segmentStart);
                m.sending = false;
            }
        }
        if (ended)
            ended();
    }
}

} // namespace airplay
} // namespace amp
