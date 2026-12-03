#include "Mdns.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <unistd.h>

namespace amp {
namespace mdns {

namespace {

const int kTypeA = 1;
const int kTypePtr = 12;
const int kTypeTxt = 16;
const int kTypeSrv = 33;
const int kTypeAny = 255;

uint16_t Get16(const uint8_t* p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

// Reads the (possibly compressed) name at `offset`; `next` is where the record goes on.
bool ReadName(const uint8_t* data, size_t size, size_t offset, std::string& name, size_t& next)
{
    name.clear();
    bool jumped = false;
    int jumps = 0;
    size_t at = offset;
    while (true) {
        if (at >= size)
            return false;
        uint8_t length = data[at];
        if (length == 0) {
            if (!jumped)
                next = at + 1;
            return true;
        }
        if ((length & 0xC0) == 0xC0) {
            if (at + 1 >= size || ++jumps > 32)
                return false;
            if (!jumped)
                next = at + 2;
            jumped = true;
            at = (size_t)((length & 0x3F) << 8 | data[at + 1]);
            continue;
        }
        if ((length & 0xC0) != 0 || at + 1 + length > size)
            return false;
        if (!name.empty())
            name += '.';
        // a dot inside a label (an instance name may hold one) stays as it is
        name.append(reinterpret_cast<const char*>(data + at + 1), length);
        at += 1 + length;
        if (name.size() > 1024)
            return false;
    }
}

void PutName(std::vector<uint8_t>& out, const std::string& name)
{
    size_t start = 0;
    while (start < name.size()) {
        size_t dot = name.find('.', start);
        size_t end = dot == std::string::npos ? name.size() : dot;
        size_t length = std::min<size_t>(end - start, 63);
        if (length > 0) {
            out.push_back((uint8_t)length);
            out.insert(out.end(), name.begin() + start, name.begin() + start + length);
        }
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    out.push_back(0);
}

std::string FirstLabel(const std::string& instance, const std::string& type)
{
    // "Kitchen._airplay._tcp.local" less "._airplay._tcp.local" (the label may hold dots)
    std::string lower = Normalize(instance);
    std::string suffix = "." + Normalize(type);
    if (lower.size() > suffix.size() && lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0)
        return instance.substr(0, instance.size() - suffix.size());
    size_t dot = instance.find('.');
    return dot == std::string::npos ? instance : instance.substr(0, dot);
}

} // namespace

std::string Normalize(const std::string& name)
{
    std::string out = name;
    while (!out.empty() && out.back() == '.')
        out.pop_back();
    for (char& c : out)
        c = (char)tolower((unsigned char)c);
    return out;
}

std::vector<uint8_t> Query(const std::vector<std::pair<std::string, int>>& questions)
{
    std::vector<uint8_t> out = {0x00, 0x00, 0x00, 0x00, 0x00, (uint8_t)questions.size(), 0, 0, 0, 0, 0, 0};
    for (const auto& question : questions) {
        PutName(out, question.first);
        out.push_back((uint8_t)(question.second >> 8));
        out.push_back((uint8_t)question.second);
        out.push_back(0x00);
        out.push_back(0x01); // class IN
    }
    return out;
}

bool Parse(const uint8_t* data, size_t size, const std::string& sender, Records& records)
{
    if (size < 12)
        return false;
    uint16_t flags = Get16(data + 2);
    if (!(flags & 0x8000))
        return false; // a question, not an answer
    int questions = Get16(data + 4);
    int count = Get16(data + 6) + Get16(data + 8) + Get16(data + 10);
    size_t at = 12;
    std::string name;
    for (int i = 0; i < questions; i++) {
        if (!ReadName(data, size, at, name, at) || at + 4 > size)
            return false;
        at += 4;
    }
    for (int i = 0; i < count; i++) {
        if (!ReadName(data, size, at, name, at) || at + 10 > size)
            return false;
        int type = Get16(data + at);
        uint16_t length = Get16(data + at + 8);
        size_t start = at + 10;
        if (start + length > size)
            return false;
        at = start + length;
        std::string key = Normalize(name);
        switch (type) {
            case kTypePtr: {
                std::string target;
                size_t ignored;
                if (!ReadName(data, size, start, target, ignored))
                    break;
                std::vector<std::string>& list = records.pointers[key];
                if (std::find(list.begin(), list.end(), target) == list.end())
                    list.push_back(target);
                break;
            }
            case kTypeSrv: {
                if (length < 7)
                    break;
                Records::Srv srv;
                srv.port = Get16(data + start + 4);
                size_t ignored;
                if (ReadName(data, size, start + 6, srv.target, ignored)) {
                    records.services[key] = srv;
                    records.senders[key] = sender;
                }
                break;
            }
            case kTypeTxt: {
                std::map<std::string, std::string> text;
                size_t p = start;
                while (p < start + length) {
                    size_t entry = data[p];
                    if (p + 1 + entry > start + length)
                        break;
                    std::string item(reinterpret_cast<const char*>(data + p + 1), entry);
                    size_t equals = item.find('=');
                    std::string k = item.substr(0, equals);
                    for (char& c : k)
                        c = (char)tolower((unsigned char)c);
                    if (!k.empty() && !text.count(k))
                        text[k] = equals == std::string::npos ? std::string() : item.substr(equals + 1);
                    p += 1 + entry;
                }
                records.texts[key] = text;
                if (!records.senders.count(key))
                    records.senders[key] = sender;
                break;
            }
            case kTypeA: {
                if (length != 4)
                    break;
                char text[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, data + start, text, sizeof(text))) {
                    // a link-local address is a last resort: the speakers serve the LAN one too
                    auto existing = records.addresses.find(key);
                    bool linkLocal = strncmp(text, "169.254.", 8) == 0;
                    if (existing == records.addresses.end() || !linkLocal)
                        records.addresses[key] = text;
                }
                break;
            }
            default:
                break;
        }
    }
    return true;
}

std::vector<Service> Collect(const Records& records, const std::vector<std::string>& types)
{
    std::vector<Service> services;
    for (const std::string& type : types) {
        auto pointer = records.pointers.find(Normalize(type));
        if (pointer == records.pointers.end())
            continue;
        for (const std::string& instance : pointer->second) {
            std::string key = Normalize(instance);
            auto srv = records.services.find(key);
            if (srv == records.services.end() || srv->second.port <= 0)
                continue;
            Service service;
            service.instance = FirstLabel(instance, type);
            service.type = Normalize(type);
            service.target = srv->second.target;
            service.port = srv->second.port;
            auto address = records.addresses.find(Normalize(srv->second.target));
            if (address != records.addresses.end())
                service.address = address->second;
            else {
                // the answer came from the host itself
                auto sender = records.senders.find(key);
                if (sender != records.senders.end())
                    service.address = sender->second;
            }
            if (service.address.empty())
                continue;
            auto text = records.texts.find(key);
            if (text != records.texts.end())
                service.txt = text->second;
            services.push_back(service);
        }
    }
    return services;
}

std::vector<Service> Browse(const std::vector<std::string>& types, int waitMs, std::string* error)
{
    Records records;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        if (error)
            *error = strerror(errno);
        return {};
    }
    unsigned char ttl = 255;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_port = htons(5353);
    inet_pton(AF_INET, "224.0.0.251", &group.sin_addr);

    auto send = [&](const std::vector<std::pair<std::string, int>>& questions) {
        std::vector<uint8_t> packet = Query(questions);
        return sendto(sock, packet.data(), packet.size(), 0, (sockaddr*)&group, sizeof(group)) > 0;
    };
    auto receive = [&](int forMs) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(forMs);
        for (;;) {
            int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0)
                break;
            pollfd pfd{sock, POLLIN, 0};
            if (poll(&pfd, 1, left) <= 0)
                break;
            uint8_t buffer[9000];
            sockaddr_in from{};
            socklen_t fromLength = sizeof(from);
            ssize_t size = recvfrom(sock, buffer, sizeof(buffer), 0, (sockaddr*)&from, &fromLength);
            if (size <= 0)
                continue;
            char text[INET_ADDRSTRLEN] = "";
            inet_ntop(AF_INET, &from.sin_addr, text, sizeof(text));
            Parse(buffer, (size_t)size, text, records);
        }
    };

    std::vector<std::pair<std::string, int>> browse;
    for (const std::string& type : types)
        browse.push_back({type, kTypePtr});
    // UDP gets lost, and a busy responder may miss the first question: ask twice
    bool sent = send(browse);
    receive(250);
    sent = send(browse) || sent;
    if (!sent) {
        if (error)
            *error = std::string("cannot search the network: ") + strerror(errno);
        close(sock);
        return {};
    }
    receive(std::max(0, waitMs - 250 - 500));

    // whatever is still missing, asked for by name
    std::vector<std::pair<std::string, int>> missing;
    std::set<std::string> asked;
    for (const std::string& type : types) {
        auto pointer = records.pointers.find(Normalize(type));
        if (pointer == records.pointers.end())
            continue;
        for (const std::string& instance : pointer->second) {
            std::string key = Normalize(instance);
            auto srv = records.services.find(key);
            if (srv == records.services.end() || !records.texts.count(key)) {
                if (asked.insert(key).second)
                    missing.push_back({instance, kTypeAny});
            } else if (!records.addresses.count(Normalize(srv->second.target))
                && asked.insert(Normalize(srv->second.target)).second)
                missing.push_back({srv->second.target, kTypeA});
        }
    }
    for (size_t i = 0; i < missing.size(); i += 8) {
        std::vector<std::pair<std::string, int>> some(missing.begin() + i,
            missing.begin() + std::min(missing.size(), i + 8));
        send(some);
    }
    receive(missing.empty() ? 150 : 500);
    close(sock);
    return Collect(records, types);
}

} // namespace mdns
} // namespace amp
