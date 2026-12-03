// Sending audio to an AirPlay 2 receiver (a HomePod, an Apple TV, a Mac, a speaker with
// AirPlay 2 inside). Portable C++ over POSIX sockets and libcrypto.
//
// The receiver is paired with for the session only ("transient" pair-setup: SRP with the
// fixed PIN 3939, as iOS does for speakers that let everyone on the network play); the
// RTSP connection is encrypted with keys from that from then on. The audio goes as RTP over
// UDP in real time: 352 frames of 44.1 kHz 16-bit stereo per packet, as uncompressed ALAC,
// each packet sealed with ChaCha20-Poly1305 under a key sent in the stream's SETUP. The
// receiver plays a packet a fixed latency after it was due to be sent; it learns this
// computer's clock by asking it (NTP-style timing requests) and the stream's position from
// sync packets sent every second.
#pragma once
#include "Crypto.h"
#include "Speakers.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace amp {
namespace airplay {

const int kSampleRate = 44100;
const int kFramesPerPacket = 352;

// The songs' audio: 44.1 kHz, 16-bit, stereo, interleaved, host byte order.
class PcmSource {
public:
    virtual ~PcmSource() {}
    // Fills up to `count` frames and returns how many; 0 at the end.
    virtual size_t Read(int16_t* frames, size_t count) = 0;
};

// TLV8 as pair-setup uses it: type, length (at most 255, longer values in pieces), value.
std::string EncodeTlv(const std::vector<std::pair<uint8_t, std::string>>& items);
std::map<uint8_t, std::string> DecodeTlv(const std::string& data);

// An uncompressed ALAC frame for `count` stereo frames, padded with silence to `frames`.
std::string AlacFrame(const int16_t* samples, size_t count, size_t frames);

// AirPlay's volume, -30 dB (quietest) to 0 dB, -144 for silence, from 0..1 and back.
double VolumeToDb(float volume);
float DbToVolume(double db);

// The DMAP item AirPlay receivers take as a song's description.
std::string DmapItem(const std::string& title, const std::string& artist, const std::string& album);

struct RtspResponse {
    int status = 0;                 // 0: no answer (`error` says why)
    std::map<std::string, std::string> headers;   // names in lower case
    std::string body;
    std::string error;
    std::string firstLine;          // "RTSP/1.0 200 OK", or a request's "POST /command RTSP/1.0"
};

class Session {
public:
    explicit Session(const RemoteDevice& device);
    ~Session();

    // Connects, pairs, and sets the stream up. Takes a few seconds at most.
    bool Connect(std::string& error);
    bool Connected() const { return fConnected; }

    // 0..1. Get answers false when the receiver does not say.
    bool SetVolume(float volume, std::string& error);
    bool GetVolume(float& volume);
    // What the receiver shows (failures are of no consequence and not reported).
    void SetMetadata(const std::string& title, const std::string& artist, const std::string& album);
    void SetArtwork(const std::string& bytes, const std::string& mimeType);
    void SetProgress(int64_t positionMs, int64_t durationMs);
    // Tells the receiver we are still here (every two seconds). False when it has gone.
    bool KeepAlive(std::string& error);

    // The audio. Play: `source` from now on, after the latency, dropping what the receiver
    // holds. Queue: `source` straight after the one playing ends (no gap). Stop: no more
    // audio, and the receiver drops what it holds (a pause). Queue is false when nothing is
    // being sent (stopped, or silent too long after the last song): Play then.
    bool Play(std::shared_ptr<PcmSource> source, std::string& error);
    bool Queue(std::shared_ptr<PcmSource> source);
    void Stop();
    bool Sending() const;
    // Frames of the current source heard so far (the latency taken into account).
    int64_t HeardFrames() const;
    // The current source has been sent to its end, and nothing is queued after it.
    bool Drained() const;
    int LatencyMs() const { return (int)(fLatency * 1000 / kSampleRate); }

    // Called on the media thread when a source has been read to its end: the moment to
    // Queue the next one.
    std::function<void()> onSourceEnded;

    // Ends the session: TEARDOWN when `teardown`, then the connection closes.
    void Close(bool teardown);

    const std::string& LastError() const { return fLastError; }

private:
    struct Media;
    class Channel;

    RtspResponse Request(const std::string& method, const std::string& uri,
        const std::vector<std::string>& headers = {}, const std::string& contentType = std::string(),
        const std::string& body = std::string(), int timeoutMs = 5000);
    bool PairTransient(std::string& error);
    bool Flush();
    int64_t HeardLocked() const;
    void RunMedia();

    RemoteDevice fDevice;
    std::unique_ptr<Channel> fChannel;
    std::unique_ptr<Channel> fEvents;   // the receiver's event channel (Sonos waits for it)
    crypto::Bytes fPairKey;             // what transient pairing agreed on
    std::mutex fRtspLock;
    int fCSeq = 0;
    std::string fLocalAddress;
    std::string fUri;
    std::string fDacpId, fActiveRemote, fSessionUuid;
    uint32_t fSessionId = 0;
    bool fConnected = false;
    bool fUseAlac = true;
    std::string fLastError;

    // the stream
    int fTimingSocket = -1, fControlSocket = -1, fDataSocket = -1;
    int fRemoteDataPort = 0, fRemoteControlPort = 0;
    void AnswerEvents();
    uint8_t fStreamKey[32];
    int64_t fLatency = kSampleRate;   // frames between sending and hearing
    std::unique_ptr<Media> fMedia;
    std::thread fMediaThread;
    std::atomic<bool> fQuit{false};
};

} // namespace airplay
} // namespace amp
