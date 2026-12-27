#include "app/hub_link.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
bool number(const char *text, long min, long max, long &value) {
    char *end = nullptr;
    value = std::strtol(text, &end, 10);
    return text[0] && end && !*end && value >= min && value <= max;
}
}

int main(int argc, char **argv) {
    long port, players;
    if (argc != 3 || !number(argv[1], 1, 65535, port) || !number(argv[2], 2, 8, players)) {
        std::fprintf(stderr, "usage: daytona_link_server PORT PLAYERS (2-8)\n");
        return 2;
    }
    app::HubServer server{uint16_t(port), int(players)};
    if (!server.error().empty()) {
        std::fprintf(stderr, "link server: %s\n", server.error().c_str());
        return 1;
    }
    std::printf("Link server listening on port %u for %ld cabinets\n", unsigned(server.port()), players);
    std::fflush(stdout);
    while (server.error().empty()) {
        server.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::fprintf(stderr, "link server: %s\n", server.error().c_str());
    return 1;
}
