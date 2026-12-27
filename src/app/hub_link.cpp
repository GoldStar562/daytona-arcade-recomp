#include "app/hub_link.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using NativeSocket = SOCKET;
namespace {
int socket_error() { return WSAGetLastError(); }
bool pending(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY; }
void close_socket(NativeSocket s) { closesocket(s); }
bool nonblocking(NativeSocket s) { u_long one = 1; return ioctlsocket(s, FIONBIO, &one) == 0; }
struct NetworkInit {
    bool ok;
    NetworkInit() { WSADATA d; ok = WSAStartup(MAKEWORD(2, 2), &d) == 0; }
    ~NetworkInit() { if (ok) WSACleanup(); }
};
bool net_init() { static NetworkInit init; return init.ok; }
constexpr int kSendFlags = 0;
}
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using NativeSocket = int;
namespace {
int socket_error() { return errno; }
bool pending(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS || e == EALREADY; }
void close_socket(NativeSocket s) { ::close(s); }
bool nonblocking(NativeSocket s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool net_init() { return true; }
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
}
#endif

namespace app {
namespace {

constexpr NativeSocket kInvalid = NativeSocket(-1);
constexpr int kHeader = 4;
constexpr int kStateSize = rt::HubTransport::kStateSize;
constexpr int kStateMessage = kHeader + kStateSize;
constexpr size_t kMaxQueue = 64 * 1024;
constexpr uint8_t kHello = 1, kStart = 2, kState = 3, kAssigned = 4, kReady = 5, kReject = 6;
constexpr uint8_t kVersion = 1;
using Clock = std::chrono::steady_clock;

bool configure_socket(NativeSocket s) {
    int one = 1;
    if (setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof one) != 0) return false;
#ifdef SO_NOSIGPIPE
    if (setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) return false;
#endif
    return true;
}

bool parse_address(const std::string &address, std::string &host, std::string &port) {
    const auto colon = address.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == address.size()) return false;
    host = address.substr(0, colon);
    if (host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (host.empty()) return false;
    const std::string text = address.substr(colon + 1);
    if (text.empty() || !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    char *end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (!end || *end || value < 1 || value > 65535) return false;
    port = text;
    return true;
}

struct Connection {
    NativeSocket socket = kInvalid;
    std::vector<uint8_t> in, out;
    size_t sent = 0;
    Clock::time_point progress = Clock::now();

    void close() {
        if (socket != kInvalid) close_socket(socket);
        socket = kInvalid;
        in.clear();
        out.clear();
        sent = 0;
    }
    bool queue(const uint8_t *data, size_t size) {
        if (size > kMaxQueue - (out.size() - sent)) return false;
        if (sent && out.size() + size > kMaxQueue) {
            out.erase(out.begin(), out.begin() + sent);
            sent = 0;
        }
        if (out.size() == sent) progress = Clock::now();
        out.insert(out.end(), data, data + size);
        return true;
    }
    bool flush() {
        while (sent < out.size()) {
            const int n = int(::send(socket, reinterpret_cast<const char *>(out.data() + sent),
                                     int(out.size() - sent), kSendFlags));
            if (n > 0) {
                sent += size_t(n);
                progress = Clock::now();
            } else if (n < 0 && pending(socket_error())) {
                return Clock::now() - progress < std::chrono::seconds(2);
            } else return false;
        }
        out.clear();
        sent = 0;
        return true;
    }
    bool receive() {
        uint8_t chunk[4096];
        for (int i = 0; i < 64; ++i) {
            const int n = int(::recv(socket, reinterpret_cast<char *>(chunk), sizeof chunk, 0));
            if (n > 0) {
                if (size_t(n) > kMaxQueue - in.size()) return false;
                in.insert(in.end(), chunk, chunk + n);
            } else if (n < 0 && pending(socket_error())) return true;
            else return false;
        }
        return true;
    }
    // Unknown message types are rejected even if a partial message is present.
    int message_size() const {
        if (in.empty()) return 0;
        if (in[0] < kHello || in[0] > kReject) return -1;
        const int size = in[0] == kState ? kStateMessage : kHeader;
        return in.size() >= size_t(size) ? size : 0;
    }
    void consume(int size) { in.erase(in.begin(), in.begin() + size); }
};

} // namespace

struct HubLink::Impl {
    Connection connection;
    std::string host, port, status = "waiting for server";
    bool valid = false, connecting = false, connected = false, started = false, dead = false;
    int cabinet_id = 0, cabinets = 0, role_sent = 0, car_number = 0;
    bool assigned = false, game_ready_sent = false;
    struct Endpoint { sockaddr_storage address{}; socklen_t length = 0; int family = 0, type = 0, protocol = 0; };
    std::vector<Endpoint> endpoints;
    size_t address_attempt = 0;
    Clock::time_point retry = Clock::now(), connect_deadline, last_update;
    struct State { int id; std::array<uint8_t, kStateSize> data; };
    std::deque<State> states;

    explicit Impl(const std::string &address, int car) : car_number(car) {
        if (car < 0 || car > 8) {
            dead = true;
            status = "car number must be between 1 and 8";
            return;
        }
        valid = net_init() && parse_address(address, host, port);
        if (!valid) {
            dead = true;
            status = "invalid server address or network initialization failed";
            return;
        }
        addrinfo hints{}, *addresses = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &addresses) != 0) {
            valid = false;
            dead = true;
            status = "server address could not be resolved";
            return;
        }
        for (addrinfo *a = addresses; a; a = a->ai_next) {
            if (a->ai_addrlen > sizeof(sockaddr_storage)) continue;
            Endpoint endpoint;
            std::memcpy(&endpoint.address, a->ai_addr, a->ai_addrlen);
            endpoint.length = socklen_t(a->ai_addrlen);
            endpoint.family = a->ai_family;
            endpoint.type = a->ai_socktype;
            endpoint.protocol = a->ai_protocol;
            endpoints.push_back(endpoint);
        }
        freeaddrinfo(addresses);
        if (endpoints.empty()) {
            valid = false;
            dead = true;
            status = "server address has no usable endpoints";
        }
    }
    ~Impl() { connection.close(); }
    void fail(const char *reason) {
        connection.close();
        connecting = connected = false;
        dead = true;
        status = reason;
    }
    void retry_later(const char *reason) {
        connection.close();
        connecting = connected = false;
        role_sent = 0;
        retry = Clock::now() + std::chrono::milliseconds(500);
        status = reason;
    }
    void connect() {
        const size_t first = address_attempt++ % endpoints.size();
        for (size_t i = 0; i < endpoints.size(); ++i) {
            const auto &endpoint = endpoints[(first + i) % endpoints.size()];
            NativeSocket s = ::socket(endpoint.family, endpoint.type, endpoint.protocol);
            if (s == kInvalid) continue;
            if (!nonblocking(s)) { close_socket(s); continue; }
            if (!configure_socket(s)) {
                std::fprintf(stderr, "link client: cannot configure TCP socket\n");
                close_socket(s);
                continue;
            }
            const int r = ::connect(s, reinterpret_cast<const sockaddr *>(&endpoint.address), endpoint.length);
            if (r == 0 || pending(socket_error())) {
                connection.socket = s;
                connected = r == 0;
                connecting = !connected;
                connect_deadline = Clock::now() + std::chrono::seconds(3);
                break;
            }
            close_socket(s);
        }
        if (connection.socket == kInvalid) retry_later("waiting for server");
    }
    void poll(bool master, bool game_ready) {
        if (dead) return;
        if (connection.socket == kInvalid && Clock::now() >= retry) connect();
        if (connecting) {
            fd_set writable, errors;
            FD_ZERO(&writable); FD_ZERO(&errors);
            FD_SET(connection.socket, &writable); FD_SET(connection.socket, &errors);
            timeval zero{0, 0};
            const int r = select(int(connection.socket + 1), nullptr, &writable, &errors, &zero);
            if (r < 0 || (r > 0 && FD_ISSET(connection.socket, &errors))) {
                retry_later("waiting for server");
            } else if (r > 0 && FD_ISSET(connection.socket, &writable)) {
                int error = 0;
                socklen_t len = sizeof error;
                if (getsockopt(connection.socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &len) != 0 || error)
                    retry_later("waiting for server");
                else { connecting = false; connected = true; }
            } else if (Clock::now() >= connect_deadline) retry_later("server connection timed out");
        }
        if (!connected) return;
        const int role = car_number ? 3 : (master ? 1 : 2);
        if (role != role_sent) {
            const uint8_t hello[kHeader] = {kHello, uint8_t(role), kVersion, uint8_t(car_number)};
            if (!connection.queue(hello, sizeof hello)) { fail("server send queue full"); return; }
            role_sent = role;
        }
        if (car_number && assigned && game_ready && !game_ready_sent) {
            const uint8_t ready[kHeader] = {kReady, 0, 0, 0};
            if (!connection.queue(ready, sizeof ready)) { fail("server send queue full"); return; }
            game_ready_sent = true;
        }
        if (!connection.flush() || !connection.receive()) {
            if (started || assigned) fail("server disconnected or stopped receiving data");
            else retry_later("waiting for server");
            return;
        }
        for (;;) {
            const int size = connection.message_size();
            if (size < 0) { fail("invalid message from server"); return; }
            if (!size) break;
            const uint8_t *p = connection.in.data();
            if (p[0] == kAssigned && car_number && !assigned && p[1] >= 1 && p[1] <= p[2] &&
                p[2] >= 2 && p[2] <= 8 && p[3] == car_number) {
                cabinet_id = p[1];
                cabinets = p[2];
                assigned = true;
                status = "cabinet assigned; starting game";
            } else if (p[0] == kReject && car_number && p[2] == 0 && p[3] == 0) {
                fail(p[1] == 1 ? "car number is already in use" : "incompatible lobby mode");
                return;
            } else if (p[0] == kStart && !started && p[1] >= 1 && p[1] <= p[2] &&
                       p[2] >= 2 && p[2] <= 8 && p[3] == 0 &&
                       (!car_number || (assigned && p[1] == cabinet_id && p[2] == cabinets))) {
                cabinet_id = p[1];
                cabinets = p[2];
                started = true;
                last_update = Clock::now();
                status = "connected";
            } else if (p[0] == kState && started && p[1] >= 1 && p[1] <= cabinets && p[2] == 0 && p[3] == 0) {
                if (states.size() >= 1024) { fail("too many pending server updates"); return; }
                State state{};
                state.id = p[1];
                std::copy_n(p + kHeader, kStateSize, state.data.begin());
                states.push_back(state);
                last_update = Clock::now();
            } else { fail("unexpected message from server"); return; }
            connection.consume(size);
        }
        if (started && Clock::now() - last_update > std::chrono::seconds(3)) {
            fail("server stopped delivering cabinet updates");
            return;
        }
        if (!started && !assigned) status = "connected; waiting for cabinets and one master";
    }
};

HubLink::HubLink(const std::string &address, int car_number) : impl_(std::make_unique<Impl>(address, car_number)) {}
HubLink::~HubLink() = default;
void HubLink::poll(bool master) { impl_->poll(master, true); }
void HubLink::poll_lobby() { impl_->poll(false, false); }
bool HubLink::assigned() const { return impl_->assigned && !impl_->dead; }
void HubLink::reset() {
    if (impl_->car_number && impl_->assigned && !impl_->started && !impl_->dead) return;
    impl_->connection.close();
    impl_->connecting = impl_->connected = impl_->started = false;
    impl_->dead = !impl_->valid;
    impl_->cabinet_id = impl_->cabinets = impl_->role_sent = 0;
    impl_->assigned = impl_->game_ready_sent = false;
    impl_->states.clear();
    impl_->retry = Clock::now();
    impl_->status = impl_->valid ? "waiting for server" : "invalid server address or network initialization failed";
}
bool HubLink::ready() const { return impl_->started && !impl_->dead; }
bool HubLink::failed() const { return impl_->dead; }
int HubLink::id() const { return impl_->cabinet_id; }
int HubLink::count() const { return impl_->cabinets; }
const std::string &HubLink::status() const { return impl_->status; }
bool HubLink::send_state(const uint8_t *state) {
    if (!ready()) return false;
    std::array<uint8_t, kStateMessage> msg{};
    msg[0] = kState;
    std::copy_n(state, kStateSize, msg.begin() + kHeader);
    if (!impl_->connection.queue(msg.data(), msg.size()) || !impl_->connection.flush()) {
        impl_->fail("server send queue stalled or filled");
        return false;
    }
    return true;
}
int HubLink::read_state(int &id, uint8_t *state) {
    if (impl_->dead) return -1;
    if (impl_->states.empty()) return 0;
    const auto &s = impl_->states.front();
    id = s.id;
    std::copy(s.data.begin(), s.data.end(), state);
    impl_->states.pop_front();
    return 1;
}

struct HubServer::Impl {
    struct Peer {
        Connection connection;
        std::string address;
        int role = 0, id = 0, car = 0;
        bool game_ready = false, rejected = false;
        uint64_t updates = 0;
        Clock::time_point last_state;
    };
    NativeSocket listener = kInvalid;
    std::vector<Peer> peers;
    int expected;
    uint16_t listen_port = 0;
    bool started = false;
    std::string error;

    Impl(uint16_t port, int players) : expected(players) {
        if (players < 2 || players > 8) { error = "players must be between 2 and 8"; return; }
        if (!net_init()) { error = "network initialization failed"; return; }
        listener = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        bool v6 = listener != kInvalid;
        if (!v6) listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == kInvalid) { error = "cannot create server socket"; return; }
        int one = 1, zero = 0, bound;
#ifdef _WIN32
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one), sizeof one);
#else
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof one);
#endif
        if (v6) {
            if (setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&zero), sizeof zero) != 0) {
                close_socket(listener);
                listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                v6 = false;
                if (listener == kInvalid) { error = "cannot create IPv4 server socket"; return; }
#ifdef _WIN32
                setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one), sizeof one);
#else
                setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof one);
#endif
            }
        }
        if (v6) {
            sockaddr_in6 addr{};
            addr.sin6_family = AF_INET6; addr.sin6_addr = in6addr_any; addr.sin6_port = htons(port);
            bound = ::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
        } else {
            sockaddr_in addr{};
            addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_ANY); addr.sin_port = htons(port);
            bound = ::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
        }
        if (bound != 0 || ::listen(listener, 8) != 0 || !nonblocking(listener)) {
            error = "cannot listen on server port";
            close_socket(listener); listener = kInvalid;
            return;
        }
        sockaddr_storage addr{};
        socklen_t len = sizeof addr;
        if (getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
            error = "cannot determine server port";
            close_socket(listener); listener = kInvalid;
            return;
        }
        listen_port = addr.ss_family == AF_INET6 ? ntohs(reinterpret_cast<sockaddr_in6 *>(&addr)->sin6_port)
                                                 : ntohs(reinterpret_cast<sockaddr_in *>(&addr)->sin_port);
    }
    ~Impl() {
        for (auto &p : peers) p.connection.close();
        if (listener != kInvalid) close_socket(listener);
    }
    void end_session(const char *reason) {
        std::fprintf(stderr, "link server: %s\n", reason);
        if (started) for (const auto &p : peers)
            std::fprintf(stderr, "link server: cabinet %d sent %llu updates\n", p.id, static_cast<unsigned long long>(p.updates));
        for (auto &p : peers) p.connection.close();
        peers.clear();
        started = false;
    }
    void accept_peers() {
        for (;;) {
            sockaddr_storage remote{};
            socklen_t remote_len = sizeof remote;
            NativeSocket s = ::accept(listener, reinterpret_cast<sockaddr *>(&remote), &remote_len);
            if (s == kInvalid) {
                if (!pending(socket_error())) error = "server accept failed";
                return;
            }
            if (started || int(peers.size()) >= expected || !nonblocking(s)) {
                close_socket(s);
                continue;
            }
            if (!configure_socket(s)) {
                std::fprintf(stderr, "link server: cannot configure cabinet socket\n");
                close_socket(s);
                continue;
            }
            Peer peer;
            peer.connection.socket = s;
            char address[NI_MAXHOST];
            if (getnameinfo(reinterpret_cast<const sockaddr *>(&remote), remote_len, address, sizeof address,
                            nullptr, 0, NI_NUMERICHOST) == 0) {
                peer.address = address;
                if (peer.address.compare(0, 7, "::ffff:") == 0) peer.address.erase(0, 7);
            } else {
                peer.address = "(address unavailable)";
                std::fprintf(stderr, "link server: cannot read cabinet address\n");
            }
            peers.push_back(std::move(peer));
        }
    }
    bool start_if_ready() {
        if (started || int(peers.size()) != expected) return true;
        int masters = 0, automatic = 0;
        for (const auto &p : peers) {
            if (!p.role) return true;
            if (p.role == 1) ++masters;
            if (p.role == 3) {
                ++automatic;
                if (!p.game_ready) return true;
            }
        }
        if (automatic != expected && masters != 1) return true;
        int next = 2;
        for (auto &p : peers) {
            if (!automatic) p.id = p.role == 1 ? 1 : next++;
            p.last_state = Clock::now();
        }
        for (auto &p : peers) {
            const uint8_t msg[kHeader] = {kStart, uint8_t(p.id), uint8_t(expected), 0};
            if (!p.connection.queue(msg, sizeof msg)) return false;
        }
        started = true;
        std::fprintf(stderr, "link server: session started with %d cabinets\n", expected);
        return true;
    }
    void poll() {
        if (listener == kInvalid || !error.empty()) return;
        accept_peers();
        if (!error.empty()) return;
        for (auto &p : peers) {
            if (p.rejected) {
                if (!p.connection.flush() || !p.connection.receive() ||
                    Clock::now() - p.connection.progress > std::chrono::seconds(2))
                    p.connection.close();
                continue;
            }
            if (!p.connection.flush() || !p.connection.receive()) {
                end_session("cabinet disconnected or stalled"); return;
            }
            for (;;) {
                const int size = p.connection.message_size();
                if (size < 0) { end_session("invalid cabinet message"); return; }
                if (!size) break;
                const uint8_t *msg = p.connection.in.data();
                if (msg[0] == kHello && msg[1] >= 1 && msg[1] <= 3 && msg[2] == kVersion &&
                    ((msg[1] == 3 && msg[3] >= 1 && msg[3] <= 8) || (msg[1] != 3 && msg[3] == 0))) {
                    if (started && p.role != msg[1]) { end_session("cabinet changed role during session"); return; }
                    if (p.role == 3 && (msg[1] != 3 || p.car != msg[3])) {
                        end_session("cabinet changed lobby settings"); return;
                    }
                    bool mixed = false, duplicate = false;
                    for (const auto &other : peers) {
                        if (&other == &p || !other.role || other.rejected) continue;
                        mixed |= (other.role == 3) != (msg[1] == 3);
                        duplicate |= msg[1] == 3 && other.car == msg[3];
                    }
                    if (mixed || duplicate) {
                        const uint8_t reject[kHeader] = {kReject, uint8_t(duplicate ? 1 : 2), 0, 0};
                        if (!p.connection.queue(reject, sizeof reject)) { p.connection.close(); }
                        p.rejected = true;
                    } else if (!p.role && msg[1] == 3) {
                        p.role = 3;
                        p.car = msg[3];
                        for (int id = 1; id <= expected; ++id) {
                            const bool taken = std::any_of(peers.begin(), peers.end(),
                                [id](const Peer &other) { return !other.rejected && other.id == id; });
                            if (!taken) { p.id = id; break; }
                        }
                        const uint8_t assignment[kHeader] = {kAssigned, uint8_t(p.id), uint8_t(expected), uint8_t(p.car)};
                        if (!p.connection.queue(assignment, sizeof assignment)) { end_session("cannot queue assignment"); return; }
                    } else p.role = msg[1];
                } else if (msg[0] == kReady && !started && p.role == 3 && msg[1] == 0 && msg[2] == 0 && msg[3] == 0) {
                    p.game_ready = true;
                } else if (msg[0] == kState && started && msg[1] == 0 && msg[2] == 0 && msg[3] == 0) {
                    p.last_state = Clock::now();
                    ++p.updates;
                    std::array<uint8_t, kStateMessage> update{};
                    update[0] = kState;
                    update[1] = uint8_t(p.id);
                    std::copy_n(msg + kHeader, kStateSize, update.begin() + kHeader);
                    for (auto &dst : peers) {
                        if (!dst.connection.queue(update.data(), update.size())) {
                            end_session("cabinet send queue full"); return;
                        }
                    }
                } else { end_session("unexpected cabinet message"); return; }
                p.connection.consume(size);
                if (p.rejected) break;
            }
        }
        peers.erase(std::remove_if(peers.begin(), peers.end(), [](const Peer &p) {
            return p.rejected && p.connection.socket == kInvalid;
        }), peers.end());
        if (started) {
            for (const auto &p : peers) {
                if (Clock::now() - p.last_state > std::chrono::seconds(3)) {
                    std::fprintf(stderr, "link server: cabinet %d timed out\n", p.id);
                    end_session("cabinet stopped sending updates"); return;
                }
            }
        }
        if (!start_if_ready()) { end_session("cannot queue session start"); return; }
        for (auto &p : peers) if (!p.connection.flush()) { end_session("cabinet send queue stalled"); return; }
    }
};

HubServer::HubServer(uint16_t port, int players) : impl_(std::make_unique<Impl>(port, players)) {}
HubServer::~HubServer() = default;
void HubServer::poll() { impl_->poll(); }
const std::string &HubServer::error() const { return impl_->error; }
uint16_t HubServer::port() const { return impl_->listen_port; }
std::vector<HubServer::Player> HubServer::players() const {
    std::vector<Player> result;
    for (const auto &p : impl_->peers) {
        if (p.rejected) continue;
        Player player;
        player.address = p.address;
        player.cabinet = p.id;
        player.car = p.car;
        if (p.role == 1 || (p.role == 3 && p.id == 1)) player.role = Player::Role::Master;
        else if (p.role == 2 || (p.role == 3 && p.id > 1)) player.role = Player::Role::Slave;
        player.ready = impl_->started || p.game_ready;
        result.push_back(std::move(player));
    }
    return result;
}
bool HubServer::started() const { return impl_->started; }

} // namespace app
