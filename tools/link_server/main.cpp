#include "app/hub_link.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef M2_SERVER_GUI
#include "window.h"
#endif

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {
bool number(const char *text, long min, long max, long &value) {
    char *end = nullptr;
    value = std::strtol(text, &end, 10);
    return text[0] && end && !*end && value >= min && value <= max;
}
}

int main(int argc, char **argv) {
    const bool launcher = argc == 4 && std::strcmp(argv[3], "--launcher") == 0;
    const bool gui = argc == 4 && std::strcmp(argv[3], "--gui") == 0;
    long port, players;
    if ((!launcher && !gui && argc != 3) || !number(argv[1], 1, 65535, port) || !number(argv[2], 2, 8, players)) {
        std::fprintf(stderr, "usage: daytona_link_server PORT PLAYERS (2-8) [--gui]\n");
        return 2;
    }
#ifndef _WIN32
    if (launcher) {
        std::signal(SIGPIPE, SIG_IGN);
        if (setsid() == -1) {
            std::fprintf(stdout, "ERROR Could not detach server from terminal.\n");
            std::fprintf(stderr, "link server: could not detach from terminal\n");
            return 1;
        }
    }
#endif
    app::HubServer server{uint16_t(port), int(players)};
    if (!server.error().empty()) {
        if (launcher) std::fprintf(stdout, "ERROR %s\n", server.error().c_str());
        std::fprintf(stderr, "link server: %s\n", server.error().c_str());
        return 1;
    }
#ifdef M2_SERVER_GUI
    if (launcher || gui) return run_server_window(server, int(players), launcher);
#else
    if (gui) {
        std::fprintf(stderr, "link server: GUI support is not built\n");
        return 1;
    }
#endif
    if (launcher) {
        std::fprintf(stdout, "READY\n");
        std::fclose(stdout);
    } else {
        std::printf("Link server listening on port %u for %ld cabinets\n", unsigned(server.port()), players);
        std::fflush(stdout);
    }
    while (server.error().empty()) {
        server.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::fprintf(stderr, "link server: %s\n", server.error().c_str());
    return 1;
}
