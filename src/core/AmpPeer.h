// Amp-to-Amp discovery and the small control messages exchanged with a receiver.
#pragma once
#include "Model.h"
#include "Speakers.h"
#include <string>
#include <vector>

namespace amp {
namespace peer {

constexpr int kPort = 8790;
constexpr const char* kQuery = "AMP/1 DISCOVER";
constexpr const char* kHeader = "X-Amp-Remote: 1";

std::string NewId();
const std::string& Instance();
std::string Name();
std::string Announcement(int port);
bool LocalAddress(const std::string& host);
std::vector<RemoteDevice> Discover(int waitMs);

// The sender publishes exactly one track at a time on its MediaServer.
// The receiver supplies the host from the connection, never from the message.
struct Stream {
    std::string id, host, audio, art;
    int port = 0;
    int64_t start = 0;
    bool play = true;
    Track track;

    std::string Encode() const;
    bool Decode(const std::string& text, const std::string& sender);
    std::string Base() const;
};

} // namespace peer
} // namespace amp
