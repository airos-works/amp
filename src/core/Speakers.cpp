#include "Speakers.h"
#include "Mdns.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>
#include <strings.h>

namespace amp {
namespace speakers {

namespace {

// "F0:F6:C1:9E:24:16" -> "F0F6C19E2416"
std::string MacDigits(const std::string& id)
{
    std::string digits;
    for (char c : id)
        if (isxdigit((unsigned char)c))
            digits.push_back((char)toupper((unsigned char)c));
    return digits.size() == 12 ? digits : std::string();
}

uint64_t ParseFeatures(const std::string& text)
{
    // "0x445F8A00,0x801C340": the low 32 bits, then the high ones
    size_t comma = text.find(',');
    uint64_t low = strtoull(text.c_str(), nullptr, 0);
    uint64_t high = comma == std::string::npos ? 0 : strtoull(text.c_str() + comma + 1, nullptr, 0);
    return (high << 32) | (low & 0xFFFFFFFFull);
}

std::string Get(const std::map<std::string, std::string>& txt, const char* key)
{
    auto found = txt.find(key);
    return found == txt.end() ? std::string() : found->second;
}

} // namespace

std::string ProtocolName(RemoteDevice::Kind kind)
{
    switch (kind) {
        case RemoteDevice::kSonos: return "Sonos";
        case RemoteDevice::kAirPlay: return "AirPlay";
        case RemoteDevice::kCast: return "Google Cast";
        case RemoteDevice::kAmp: return "Amp";
    }
    return std::string();
}

std::string KindLabel(const RemoteDevice& device)
{
    if (device.kind == RemoteDevice::kSonos || device.model.empty())
        return ProtocolName(device.kind);
    return device.model;
}

std::string AppleModelName(const std::string& model)
{
    if (model.compare(0, 15, "AudioAccessory5") == 0)
        return "HomePod mini";
    if (model.compare(0, 14, "AudioAccessory") == 0)
        return "HomePod";
    if (model.compare(0, 7, "AppleTV") == 0)
        return "Apple TV";
    if (model.compare(0, 7, "AirPort") == 0)
        return "AirPort Express";
    if (model.compare(0, 4, "iMac") == 0 || model.compare(0, 7, "MacBook") == 0
        || model.compare(0, 6, "Macmini") == 0 || model.compare(0, 6, "MacPro") == 0
        || model.compare(0, 3, "Mac") == 0)
        return "Mac";
    if (model.compare(0, 4, "iPad") == 0)
        return "iPad";
    if (model.compare(0, 6, "iPhone") == 0)
        return "iPhone";
    return std::string();
}

bool FromAirPlayService(const mdns::Service& service, RemoteDevice& device)
{
    device = RemoteDevice();
    device.kind = RemoteDevice::kAirPlay;
    device.name = service.instance;
    device.host = service.address;
    device.port = service.port;
    device.deviceId = Get(service.txt, "deviceid");
    std::string features = Get(service.txt, "features");
    if (features.empty())
        features = Get(service.txt, "ft");
    device.features = ParseFeatures(features);
    // bit 9: audio; a receiver for video or pictures only cannot play songs
    if (!(device.features & (1ull << 9)) || device.deviceId.empty() || device.name.empty())
        return false;
    // Status flags: a receiver that wants a PIN (bit 3), a password (bit 7) or to be paired
    // for good first (bit 9: an Apple TV or a Mac that lets only its Home's people play) turns
    // away the transient pairing Amp does, so it is not offered.
    unsigned long flags = strtoul(Get(service.txt, "flags").c_str(), nullptr, 16);
    if (flags & (0x8 | 0x80 | 0x200))
        return false;
    device.uuid = "AIRPLAY_" + device.deviceId;
    std::string manufacturer = Get(service.txt, "manufacturer");
    std::string model = Get(service.txt, "model");
    device.sonosMade = strcasecmp(manufacturer.c_str(), "Sonos") == 0;
    std::string friendly = AppleModelName(model);
    if (!friendly.empty())
        device.model = friendly;
    else if (!manufacturer.empty())
        device.model = manufacturer + (model.empty() ? std::string() : " " + model);
    return true;
}

bool FromCastService(const mdns::Service& service, RemoteDevice& device)
{
    device = RemoteDevice();
    device.kind = RemoteDevice::kCast;
    device.deviceId = Get(service.txt, "id");
    device.name = Get(service.txt, "fn");
    if (device.name.empty())
        device.name = service.instance;
    device.host = service.address;
    device.port = service.port;
    device.model = Get(service.txt, "md");
    // "ca": capabilities, bit 2 audio out
    std::string capabilities = Get(service.txt, "ca");
    if (!capabilities.empty() && !(strtoull(capabilities.c_str(), nullptr, 10) & 4))
        return false;
    if (device.deviceId.empty() || device.name.empty())
        return false;
    device.uuid = "CAST_" + device.deviceId;
    return true;
}

std::vector<RemoteDevice> Merge(const std::vector<RemoteDevice>& sonos, const std::vector<RemoteDevice>& network)
{
    std::vector<RemoteDevice> merged = sonos;
    std::set<std::string> sonosHosts, sonosMacs, castHosts, seen;
    for (const RemoteDevice& room : sonos) {
        sonosHosts.insert(room.host);
        // RINCON_F0F6C19E241601400: the player's MAC address, then the port
        if (room.uuid.compare(0, 7, "RINCON_") == 0 && room.uuid.size() >= 19)
            sonosMacs.insert(MacDigits(room.uuid.substr(7, 12)));
        seen.insert(room.uuid);
    }
    for (const RemoteDevice& device : network)
        if (device.kind == RemoteDevice::kCast && device.port == 8009)
            castHosts.insert(device.host);
    for (const RemoteDevice& device : network) {
        if (device.kind == RemoteDevice::kAirPlay) {
            std::string mac = MacDigits(device.deviceId);
            if (sonosHosts.count(device.host) || (!mac.empty() && sonosMacs.count(mac)))
                continue;   // a Sonos room: played through Sonos
            if (castHosts.count(device.host))
                continue;   // offers Cast as well
        }
        if (!seen.insert(device.uuid).second)
            continue;       // the same device on another address
        merged.push_back(device);
    }
    std::stable_sort(merged.begin(), merged.end(), [](const RemoteDevice& a, const RemoteDevice& b) {
        int order = strcasecmp(a.name.c_str(), b.name.c_str());
        if (order != 0)
            return order < 0;
        return a.kind < b.kind;
    });
    return merged;
}

} // namespace speakers
} // namespace amp
