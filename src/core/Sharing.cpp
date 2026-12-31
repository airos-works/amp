#include "Sharing.h"
#include "Json.h"
#include "Library.h"
#include "RemotePage.h"
#include "Sonos.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <openssl/rand.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace amp {
namespace {

std::string Response(const char* status, const std::string& body = "", const char* type = "application/json")
{
    return std::string("HTTP/1.1 ") + status + "\r\nConnection: close\r\nCache-Control: no-store\r\n"
        "Content-Security-Policy: default-src 'none'; connect-src 'self'; style-src 'unsafe-inline'; "
        "script-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none'; form-action 'none'\r\n"
        "X-Content-Type-Options: nosniff\r\nContent-Type: " + type
        + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

std::string Result(const Json& data)
{
    return Response("200 OK", data.dump(-1, ' ', false, Json::error_handler_t::replace));
}

Json Metadata(const Track* t)
{
    if (!t)
        return nullptr;
    return {{"id", t->id}, {"artist", t->artist}, {"album", t->album}, {"title", t->title},
        {"durationMs", t->durationMs}, {"number", t->trackNumber}, {"disc", t->discNumber}};
}

bool Number(const std::string& text, int64_t& value)
{
    if (text.empty() || text.front() == '-')
        return false;
    const char* end = text.data() + text.size();
    auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

bool Decode(const std::string& text, std::string& out)
{
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%') {
            if (i + 2 >= text.size())
                return false;
            const char* start = text.data() + i + 1;
            unsigned byte = 0;
            if (std::from_chars(start, start + 2, byte, 16).ptr != start + 2 || !byte)
                return false;
            out += (char)byte;
            i += 2;
        } else
            out += text[i] == '+' ? ' ' : text[i];
    }
    return out.size() <= 256;
}

bool NonBlocking(int socket)
{
    return fcntl(socket, F_SETFL, fcntl(socket, F_GETFL) | O_NONBLOCK) == 0;
}

} // namespace

Sharing::Sharing(Library& library, std::function<Playback()> status, Control control)
    : fLibrary(library), fStatus(std::move(status)), fControl(std::move(control))
{
}

Sharing::~Sharing()
{
    Stop();
}

bool Sharing::Start(std::string& error, int port)
{
    if (Running())
        return true;
    unsigned char random[12];
    if (RAND_bytes(random, sizeof(random)) != 1) {
        error = "Could not generate an access code";
        return false;
    }
    fCode.clear();
    for (unsigned char b : random)
        fCode += "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[b & 31];

    signal(SIGPIPE, SIG_IGN);
    fSocket = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    if (fSocket >= 0)
        setsockopt(fSocket, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    socklen_t length = sizeof(addr);
    if (fSocket < 0 || !NonBlocking(fSocket) || bind(fSocket, (sockaddr*)&addr, length) != 0
        || listen(fSocket, 12) != 0 || getsockname(fSocket, (sockaddr*)&addr, &length) != 0) {
        error = strerror(errno);
        Stop();
        return false;
    }
    fPort = ntohs(addr.sin_port);
    fRunning = true;
    fThread = std::thread([this] { Run(); });
    return true;
}

void Sharing::Stop()
{
    fRunning = false;
    if (fThread.joinable())
        fThread.join();
    if (fSocket >= 0)
        close(fSocket);
    fSocket = -1;
    fCode.clear();
}

std::string Sharing::Address() const
{
    // Ask the routing table for the LAN interface. No packet is sent.
    std::string ip = sonos::LocalAddressFor("224.0.0.251");
    return ip.empty() || ip == "0.0.0.0" ? "No network address" : "http://" + ip + ":" + std::to_string(fPort);
}

void Sharing::Run()
{
    // Discovery is optional. A blocked UDP port must not prevent direct connections.
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(fPort);
    if (udp >= 0 && (!NonBlocking(udp) || bind(udp, (sockaddr*)&addr, sizeof(addr)) != 0)) {
        close(udp);
        udp = -1;
    }
    char host[256] = {};
    gethostname(host, sizeof(host) - 1);
    std::string announcement = Json({{"service", "amp"}, {"version", 1}, {"port", fPort},
        {"name", host}}).dump(-1, ' ', false, Json::error_handler_t::replace);

    // One poll loop bounds connections and memory even when browsers open idle sockets.
    using Clock = std::chrono::steady_clock;
    struct Client {
        std::string input, output;
        size_t sent = 0;
        Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);
    };
    std::vector<pollfd> sockets{{fSocket, POLLIN, 0}, {udp, POLLIN, 0}};
    std::vector<Client> clients(2);
    while (Running()) {
        if (poll(sockets.data(), sockets.size(), 100) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        char buffer[4096];
        if (sockets[1].revents & POLLIN) {
            socklen_t len = sizeof(addr);
            ssize_t n = recvfrom(udp, buffer, sizeof(buffer), 0, (sockaddr*)&addr, &len);
            if (n > 0 && std::string(buffer, n) == "AMP/1 DISCOVER")
                sendto(udp, announcement.data(), announcement.size(), 0, (sockaddr*)&addr, len);
        }
        for (size_t i = sockets.size(); i-- > 2;) {
            Client& c = clients[i];
            pollfd& s = sockets[i];
            bool done = Clock::now() >= c.deadline || (s.revents & (POLLERR | POLLHUP | POLLNVAL));
            if (!done && (s.revents & POLLIN)) {
                ssize_t n = recv(s.fd, buffer, sizeof(buffer), 0);
                if (n > 0) {
                    c.input.append(buffer, n);
                    if (c.input.size() > 8192)
                        done = true;
                    else if (c.input.find("\r\n\r\n") != std::string::npos) {
                        c.output = Respond(c.input);
                        s.events = POLLOUT;
                    }
                } else
                    done = !n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
            } else if (!done && (s.revents & POLLOUT)) {
                ssize_t n = send(s.fd, c.output.data() + c.sent, c.output.size() - c.sent, 0);
                if (n > 0) {
                    c.sent += n;
                    done = c.sent == c.output.size();
                } else
                    done = !n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
            }
            if (done) {
                close(s.fd);
                sockets.erase(sockets.begin() + i);
                clients.erase(clients.begin() + i);
            }
        }
        if (sockets[0].revents & POLLIN) {
            int fd = accept(fSocket, nullptr, nullptr);
            if (fd >= 0) {
                if (sockets.size() >= 18 || !NonBlocking(fd))
                    close(fd);
                else {
                    sockets.push_back({fd, POLLIN, 0});
                    clients.emplace_back();
                }
            }
        }
    }
    for (size_t i = 1; i < sockets.size(); i++)
        if (sockets[i].fd >= 0)
            close(sockets[i].fd);
}

std::string Sharing::Respond(const std::string& request)
{
    size_t end = request.find("\r\n");
    std::string line = request.substr(0, end);
    size_t first = line.find(' '), last = line.rfind(' ');
    if (first >= last || line.substr(last, 8) != " HTTP/1.")
        return Response("400 Bad Request");
    std::string method = line.substr(0, first);
    std::string path = line.substr(first + 1, last - first - 1);
    if (method == "GET" && path == "/")
        return Response("200 OK", kRemotePage, "text/html; charset=utf-8");

    bool authorized = false;
    for (size_t at = end + 2; (end = request.find("\r\n", at)) != at; at = end + 2) {
        std::string header = request.substr(at, end - at);
        if (ToLower(header.substr(0, 14)) == "authorization:")
            authorized = header.substr(14) == " Bearer " + fCode;
    }
    if (!authorized)
        return Response("401 Unauthorized");

    if (method == "GET" && path == "/v1/state") {
        Playback state = fStatus();
        Library::Locker lock(fLibrary);
        return Result({{"state", state.state}, {"track", Metadata(fLibrary.TrackById(state.track))},
            {"positionMs", state.position}, {"durationMs", state.duration},
            {"volume", state.volume}, {"count", fLibrary.IndexedTrackCount()}});
    }
    if (method == "GET" && path.substr(0, path.find('?')) == "/v1/tracks") {
        int64_t offset = 0;
        std::string query;
        for (size_t pos = path.find('?'); pos != std::string::npos;) {
            size_t next = path.find('&', pos + 1);
            std::string part = path.substr(pos + 1, next - pos - 1);
            if (!(part.find("offset=") == 0 && Number(part.substr(7), offset))
                && !(part.find("q=") == 0 && Decode(part.substr(2), query)))
                return Response("400 Bad Request");
            pos = next;
        }
        auto ids = fLibrary.SearchTracks(query);
        Json tracks = Json::array();
        {
            Library::Locker lock(fLibrary);
            for (size_t i = (size_t)offset; i < ids.size() && tracks.size() < 100; ++i)
                if (const Track* t = fLibrary.TrackById(ids[i]))
                    tracks.push_back(Metadata(t));
        }
        return Result({{"total", ids.size()}, {"offset", offset}, {"tracks", std::move(tracks)}});
    }
    if (method != "POST")
        return Response("404 Not Found");

    static const std::pair<const char*, Action> commands[] = {
        {"/v1/play", Play}, {"/v1/pause", Pause}, {"/v1/previous", Previous},
        {"/v1/next", Next}, {"/v1/stop", StopPlayback}, {"/v1/seek/", Seek},
        {"/v1/volume/", Volume}, {"/v1/play/", PlayTrack}, {"/v1/queue/", QueueTrack}
    };
    for (auto [route, action] : commands) {
        int64_t value = 0;
        size_t size = strlen(route);
        if (route[size - 1] == '/') {
            if (path.compare(0, size, route))
                continue;
            if (!Number(path.substr(size), value) || (action == Volume && value > 100)
                || (action == Seek && value > fStatus().duration))
                return Response("400 Bad Request");
            if (action == PlayTrack || action == QueueTrack) {
                Library::Locker lock(fLibrary);
                if (!fLibrary.TrackById(value))
                    return Response("404 Not Found");
            }
        } else if (path != route)
            continue;
        return Response(fControl(action, value) ? "202 Accepted" : "503 Service Unavailable");
    }
    return Response("404 Not Found");
}

} // namespace amp
