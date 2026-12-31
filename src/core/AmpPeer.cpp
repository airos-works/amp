#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "AmpPeer.h"
#include "Json.h"
#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <openssl/rand.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <unistd.h>

namespace amp {
namespace peer {

std::string NewId()
{
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1)
        return {};
    std::string id;
    for (unsigned char b : bytes) {
        id += "0123456789abcdef"[b >> 4];
        id += "0123456789abcdef"[b & 15];
    }
    return id;
}

const std::string& Instance()
{
    static const std::string id = NewId();
    return id;
}

std::string Name()
{
    char host[256] = {};
    gethostname(host, sizeof(host) - 1);
    return *host ? host : "Amp";
}

std::string Announcement(int port)
{
    return Json({{"service", "amp"}, {"version", 1}, {"port", port}, {"name", Name()},
        {"instance", Instance()}, {"stream", 1}}).dump(-1, ' ', false, Json::error_handler_t::replace);
}

// Use the active interface prefixes. A private address alone doesn't imply
// that the other machine is on our LAN.
bool LocalAddress(const std::string& host)
{
    in_addr peer{};
    if (inet_pton(AF_INET, host.c_str(), &peer) != 1 || !peer.s_addr)
        return false;
    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0)
        return false;
    bool local = false;
    for (ifaddrs* i = interfaces; i; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET
            || i->ifa_netmask->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)
            || (i->ifa_flags & IFF_POINTOPOINT))
            continue;
        auto address = reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr;
        auto mask = reinterpret_cast<sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr;
        if (address && mask && ((address ^ peer.s_addr) & mask) == 0) {
            local = true;
            break;
        }
    }
    freeifaddrs(interfaces);
    return local;
}

std::vector<RemoteDevice> Discover(int waitMs)
{
    std::vector<RemoteDevice> found;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return found;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(kPort);
    target.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    std::set<std::string> seen;
    using namespace std::chrono;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (sendto(fd, kQuery, strlen(kQuery), 0, (sockaddr*)&target, sizeof(target)) < 0)
            break;
        auto end = steady_clock::now() + milliseconds(waitMs / 2);
        for (;;) {
            auto left = duration_cast<milliseconds>(end - steady_clock::now()).count();
            pollfd ready{fd, POLLIN, 0};
            if (left <= 0 || poll(&ready, 1, left) <= 0 || !(ready.revents & POLLIN))
                break;
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            char host[INET_ADDRSTRLEN], packet[1024];
            ssize_t n = recvfrom(fd, packet, sizeof(packet), 0, (sockaddr*)&from, &size);
            if (n <= 0 || !inet_ntop(AF_INET, &from.sin_addr, host, sizeof(host)))
                continue;
            Json data = Json::parse(packet, packet + n, nullptr, false);
            if (!data.is_object() || data["service"] != "amp" || data["version"] != 1
                || data["stream"] != 1 || data["port"] != kPort || !data["instance"].is_string()
                || !data["name"].is_string() || !LocalAddress(host))
                continue;
            RemoteDevice device;
            device.kind = RemoteDevice::kAmp;
            device.deviceId = data["instance"].get<std::string>();
            if (device.deviceId.size() != 32 || device.deviceId == Instance()
                || !seen.insert(device.deviceId).second)
                continue;
            device.host = host;
            device.port = kPort;
            device.uuid = "AMP_" + device.deviceId;
            device.name = data["name"].get<std::string>();
            if (device.name.empty())
                device.name = host;
            device.model = "Amp · " + device.host;
            found.push_back(device);
        }
    }
    close(fd);
    return found;
}

std::string Stream::Encode() const
{
    // ASCII, including escaped UTF-8 metadata, fits in one HTTP header.
    return Json({{"id", id}, {"audio", audio}, {"art", art}, {"port", port},
        {"play", play}, {"start", start}, {"size", track.sizeBytes}, {"duration", track.durationMs},
        {"title", track.title}, {"artist", track.artist}, {"album", track.album}})
        .dump(-1, ' ', true, Json::error_handler_t::replace);
}

static bool PublishedPath(const std::string& path)
{
    // /amp/<16 hex digits>/<number>[.<extension>]
    if (path.size() < 23 || path.compare(0, 5, "/amp/") || path[21] != '/'
        || path.find_first_not_of("0123456789abcdef", 5) != 21)
        return false;
    size_t end = path.find_first_not_of("0123456789", 22);
    return end == std::string::npos || (end > 22 && path[end] == '.' && end + 1 < path.size()
        && path.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789", end + 1) == std::string::npos);
}

bool Stream::Decode(const std::string& text, const std::string& sender)
{
    Json data = Json::parse(text, nullptr, false);
    if (!data.is_object())
        return false;
    for (auto key : {"id", "audio", "art", "title", "artist", "album"})
        if (!data[key].is_string())
            return false;
    for (auto key : {"size", "duration", "start", "port"})
        if (!data[key].is_number_unsigned())
            return false;
    if (!data["play"].is_boolean() || data["port"] < 1024 || data["port"] > 65535
        || data["size"] == 0 || data["size"] > (1LL << 40)
        || data["duration"] > 604800000 || data["start"] > 604800000)
        return false;
    host = sender;
    id = data["id"];
    audio = data["audio"];
    art = data["art"];
    port = data["port"];
    play = data["play"];
    start = data["start"];
    track.sizeBytes = data["size"];
    track.durationMs = data["duration"];
    track.title = data["title"];
    track.artist = data["artist"];
    track.album = data["album"];
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos
        && PublishedPath(audio) && (art.empty() || PublishedPath(art));
}

std::string Stream::Base() const
{
    return "http://" + host + ":" + std::to_string(port);
}

} // namespace peer
} // namespace amp
