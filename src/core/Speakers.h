// The speakers Amp can play on besides this computer: other Amp players, Sonos rooms, AirPlay and
// Google Cast devices. One list for the picker, built from what each search found, with a
// device that answers to more than one protocol listed once. Portable C++.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace amp {

namespace mdns {
struct Service;
}

struct RemoteDevice {
    enum Kind { kSonos = 0, kAirPlay = 1, kCast = 2, kAmp = 3 };
    Kind kind = kSonos;
    // Unique across kinds: RINCON_... (Sonos), AIRPLAY_<device id>, CAST_<id>, AMP_<instance>.
    std::string uuid;
    std::string name;              // the room or the device's own name
    std::string host;              // its address; for Sonos the room's own player (its volume)
    int port = 1400;
    // Sonos: a room grouped with others plays what its group's coordinator plays, so the
    // transport goes to the coordinator.
    std::string coordinatorUuid;
    std::string coordinatorHost;
    int coordinatorPort = 1400;
    // Amp, AirPlay and Cast
    std::string model;             // what it is, as people call it ("HomePod mini"), or empty
    std::string deviceId;          // AirPlay: the device ID (a MAC address); Cast: its id
    uint64_t features = 0;         // AirPlay: the features bit field
    bool sonosMade = false;        // AirPlay: a Sonos speaker (manufacturer=Sonos)
};

namespace speakers {

// What the picker shows next to a name: "Sonos", the model, or the protocol.
std::string KindLabel(const RemoteDevice& device);
// The protocol, for messages ("Sonos", "AirPlay", "Google Cast").
std::string ProtocolName(RemoteDevice::Kind kind);

// An AirPlay receiver or a Cast device from what mDNS found. False when the service is not
// one Amp can play audio on (an AirPlay receiver without audio or that wants to be paired
// with a code or for good, a Cast device without audio output) or lacks what is needed to
// reach it.
bool FromAirPlayService(const mdns::Service& service, RemoteDevice& device);
bool FromCastService(const mdns::Service& service, RemoteDevice& device);

// "AudioAccessory5,1" -> "HomePod mini"; empty when there is nothing friendlier to say.
std::string AppleModelName(const std::string& model);

// The picker's list: the Sonos rooms, then the AirPlay and Cast devices that are not one of
// them. A Sonos speaker also offers AirPlay: its room is listed, through Sonos, and its
// AirPlay receiver is not (matched on its address or its MAC address, which a Sonos UID
// carries). A device offering both AirPlay and Cast is listed through Cast (it fetches the
// songs itself, as a Sonos room does). One machine answering on two addresses is listed
// once. Sorted by name, case ignored.
std::vector<RemoteDevice> Merge(const std::vector<RemoteDevice>& sonos, const std::vector<RemoteDevice>& network);

} // namespace speakers
} // namespace amp
