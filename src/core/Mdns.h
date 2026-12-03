// Multicast DNS service discovery (RFC 6762/6763), as far as finding speakers needs it:
// one-shot "legacy unicast" queries from an ordinary port, so it works beside any responder
// the system runs and needs no privileges. Portable C++ over POSIX sockets.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace amp {
namespace mdns {

struct Service {
    std::string instance;          // "Kitchen" (the instance name's first label)
    std::string type;              // "_airplay._tcp.local"
    std::string target;            // its host name, "Sonos-F0F6C19E2416.local"
    std::string address;           // IPv4, dotted
    int port = 0;
    std::map<std::string, std::string> txt;   // keys in lower case
};

// Asks for the services of each type ("_airplay._tcp.local") and returns those that answered
// with an address and a port within about `waitMs`. `error` is set when the question could
// not be sent at all.
std::vector<Service> Browse(const std::vector<std::string>& types, int waitMs, std::string* error = nullptr);

// What answers carry, gathered over every packet of a search (public for the tests).
struct Records {
    std::map<std::string, std::vector<std::string>> pointers;   // service type -> instance names
    struct Srv {
        std::string target;
        int port = 0;
    };
    std::map<std::string, Srv> services;                        // instance name -> SRV
    std::map<std::string, std::map<std::string, std::string>> texts;  // instance name -> TXT
    std::map<std::string, std::string> addresses;               // host name -> IPv4
    std::map<std::string, std::string> senders;                 // instance name -> who answered
};

// Adds what one packet says to `records`; `sender` is the address it came from. False when
// the packet is not a well-formed response.
bool Parse(const uint8_t* data, size_t size, const std::string& sender, Records& records);
// A query packet asking for `names`, each with its record type (12 PTR, 33 SRV, 16 TXT, 1 A).
std::vector<uint8_t> Query(const std::vector<std::pair<std::string, int>>& questions);
// The services of the given types `records` describes completely.
std::vector<Service> Collect(const Records& records, const std::vector<std::string>& types);

// Names compare without regard to case, and without a trailing dot.
std::string Normalize(const std::string& name);

} // namespace mdns
} // namespace amp
