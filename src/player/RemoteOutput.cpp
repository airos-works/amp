#include "RemoteOutput.h"
#include "AirPlayOutput.h"
#include "AmpOutput.h"
#include "core/AmpPeer.h"
#include "CastOutput.h"
#include "Messages.h"
#include "SonosOutput.h"
#include "core/Mdns.h"
#include "core/Sonos.h"
#include <cstdlib>
#include <thread>

namespace amp {

std::unique_ptr<RemoteOutput> RemoteOutput::Create(const RemoteDevice& device,
    const std::shared_ptr<MediaServer>& server, const BMessenger& control, int32 session)
{
    switch (device.kind) {
        case RemoteDevice::kAmp:
            return std::make_unique<AmpOutput>(device, server, control, session);
        case RemoteDevice::kAirPlay:
            return std::unique_ptr<RemoteOutput>(new AirPlayOutput(device, control, session));
        case RemoteDevice::kCast:
            return std::unique_ptr<RemoteOutput>(new CastOutput(device, server, control, session));
        case RemoteDevice::kSonos:
        default:
            return std::unique_ptr<RemoteOutput>(new SonosOutput(device, server, control, session));
    }
}

void RemoteOutput::AddDevice(BMessage& message, const RemoteDevice& device)
{
    message.AddInt32("kind", device.kind);
    message.AddString("uuid", device.uuid.c_str());
    message.AddString("name", device.name.c_str());
    message.AddString("host", device.host.c_str());
    message.AddInt32("port", device.port);
    message.AddString("coordinator_uuid", device.coordinatorUuid.c_str());
    message.AddString("coordinator_host", device.coordinatorHost.c_str());
    message.AddInt32("coordinator_port", device.coordinatorPort);
    message.AddString("model", device.model.c_str());
    message.AddString("device_id", device.deviceId.c_str());
    message.AddUInt64("features", device.features);
    message.AddBool("sonos_made", device.sonosMade);
}

std::vector<RemoteDevice> RemoteOutput::Devices(const BMessage& message)
{
    std::vector<RemoteDevice> devices;
    const char* uuid;
    for (int32 i = 0; message.FindString("uuid", i, &uuid) == B_OK; i++) {
        RemoteDevice device;
        device.kind = (RemoteDevice::Kind)message.GetInt32("kind", i, RemoteDevice::kSonos);
        device.uuid = uuid;
        device.name = message.GetString("name", i, "");
        device.host = message.GetString("host", i, "");
        device.port = message.GetInt32("port", i, 1400);
        device.coordinatorUuid = message.GetString("coordinator_uuid", i, "");
        device.coordinatorHost = message.GetString("coordinator_host", i, "");
        device.coordinatorPort = message.GetInt32("coordinator_port", i, 1400);
        device.model = message.GetString("model", i, "");
        device.deviceId = message.GetString("device_id", i, "");
        device.features = message.GetUInt64("features", i, 0);
        device.sonosMade = message.GetBool("sonos_made", i, false);
        devices.push_back(device);
    }
    return devices;
}

namespace {

// "Name=host;Name=host", or for other kinds "airplay:Name=host:port;cast:Name=host:port":
// speakers the search does not find (a test without speakers, or tools/fake-*.py)
void AddExtra(const char* variable, RemoteDevice::Kind only, std::vector<RemoteDevice>& devices)
{
    const char* extra = getenv(variable);
    if (!extra)
        return;
    std::string list = extra;
    size_t start = 0;
    while (start < list.size()) {
        size_t end = list.find(';', start);
        std::string entry = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
        RemoteDevice device;
        device.kind = RemoteDevice::kSonos;
        if (entry.compare(0, 8, "airplay:") == 0) {
            device.kind = RemoteDevice::kAirPlay;
            entry.erase(0, 8);
        } else if (entry.compare(0, 5, "cast:") == 0) {
            device.kind = RemoteDevice::kCast;
            entry.erase(0, 5);
        } else if (entry.compare(0, 6, "sonos:") == 0)
            entry.erase(0, 6);
        size_t equals = entry.find('=');
        if (equals != std::string::npos && device.kind == only) {
            device.name = entry.substr(0, equals);
            std::string address = entry.substr(equals + 1);
            size_t colon = address.find(':');
            device.host = address.substr(0, colon);
            switch (device.kind) {
                case RemoteDevice::kSonos:
                    device.coordinatorHost = device.host;
                    device.uuid = device.coordinatorUuid = "AMP_TEST_" + device.host;
                    break;
                case RemoteDevice::kAirPlay:
                    device.port = colon == std::string::npos ? 7000 : atoi(address.c_str() + colon + 1);
                    device.deviceId = address;
                    device.uuid = "AIRPLAY_TEST_" + address;
                    device.model = "AirPlay (test)";
                    break;
                case RemoteDevice::kAmp:
                    return; // Amp receivers require a live discovery announcement.
                case RemoteDevice::kCast:
                    device.port = colon == std::string::npos ? 8009 : atoi(address.c_str() + colon + 1);
                    device.deviceId = address;
                    device.uuid = "CAST_TEST_" + address;
                    device.model = "Cast (test)";
                    break;
            }
            devices.push_back(device);
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
}

void Post(const BMessenger& target, int32 source, const std::vector<RemoteDevice>& devices, std::string error)
{
    if (!devices.empty())
        error.clear();
    BMessage message(kMsgSpeakersFound);
    message.AddInt32("source", source);
    for (const RemoteDevice& device : devices)
        RemoteOutput::AddDevice(message, device);
    if (!error.empty())
        message.AddString("error", error.c_str());
    target.SendMessage(&message);
}

} // namespace

void RemoteOutput::StartDiscovery(const BMessenger& target)
{
    std::thread([target] { Post(target, kSourceAmp, peer::Discover(900), {}); }).detach();
    std::thread([target] {
        std::string error;
        std::vector<RemoteDevice> devices = sonos::Discover(1500, &error);
        AddExtra("AMP_SONOS_EXTRA", RemoteDevice::kSonos, devices);
        Post(target, kSourceSonos, devices, error);
    }).detach();
    std::thread([target] {
        std::string error;
        std::vector<mdns::Service> services = mdns::Browse({"_airplay._tcp.local", "_googlecast._tcp.local"},
            1800, &error);
        std::vector<RemoteDevice> devices;
        for (const mdns::Service& service : services) {
            RemoteDevice device;
            if (service.type == "_airplay._tcp.local" ? speakers::FromAirPlayService(service, device)
                    : speakers::FromCastService(service, device))
                devices.push_back(device);
        }
        AddExtra("AMP_SPEAKERS_EXTRA", RemoteDevice::kAirPlay, devices);
        AddExtra("AMP_SPEAKERS_EXTRA", RemoteDevice::kCast, devices);
        Post(target, kSourceNetwork, devices, error);
    }).detach();
}

} // namespace amp
