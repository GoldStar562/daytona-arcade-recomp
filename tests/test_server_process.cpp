#include "app/hub_link.h"
#include "app/server_process.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

int main(int argc, char **argv) {
    if (argc != 2 || !SDL_Init(0)) return 1;
    if (!SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "SDL_VIDEODRIVER", "dummy", true)) return 1;
    int failures = 0;
    auto check = [&](bool ok, const char *message) {
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message); }
    };
    const auto log = std::filesystem::temp_directory_path() /
                     ("daytona-server-test-" + std::to_string(SDL_GetTicksNS()) + ".log");
    app::ServerProcess process;
    auto wait = [&](bool ready) {
        for (int i = 0; i < 1000 && (ready ? !process.ready() && process.active() : process.active()); ++i) {
            process.poll();
            SDL_Delay(5);
        }
    };
    uint16_t port = 0;
    {
        app::HubServer occupied(0, 2);
        check(occupied.error().empty(), "reserve a port for conflict test");
        port = occupied.port();
        if (port) {
            check(process.start(argv[1], port, 2, log.string()), "spawn server on occupied port");
            wait(false);
            check(!process.active() && process.status().find("cannot listen") != std::string::npos,
                  "report listening failure");
        }
    }
    if (port) {
        check(process.start(argv[1], port, 2, log.string()), "spawn server");
        wait(true);
        if (!process.ready()) std::fprintf(stderr, "server status: %s\n", process.status().c_str());
        check(process.ready() && process.pid() > 0, "server confirms it is listening");
        if (process.ready()) {
            app::HubLink client("127.0.0.1:" + std::to_string(port), 1);
            for (int i = 0; i < 1000 && !client.assigned() && !client.failed(); ++i) {
                client.poll_lobby();
                SDL_Delay(5);
            }
            check(client.assigned(), "connect to spawned server");
        }
        check(process.stop(), "stop spawned server");
        wait(false);
        check(!process.active(), "server stops");
    }
    {
        app::HubServer probe(0, 2);
        port = probe.port();
        check(port != 0, "find port for independent server");
    }
    if (port) {
        check(process.start(argv[1], port, 2, log.string()), "spawn independent server");
        wait(true);
        check(process.ready(), "independent server starts");
        if (process.ready()) {
            const auto pid = process.pid();
#ifdef _WIN32
            HANDLE server = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, DWORD(pid));
            check(server != nullptr, "open owned server process");
            if (server) {
#endif
                process.detach();
                app::HubLink client("127.0.0.1:" + std::to_string(port), 1);
                for (int i = 0; i < 1000 && !client.assigned() && !client.failed(); ++i) {
                    client.poll_lobby();
                    SDL_Delay(5);
                }
                check(client.assigned(), "server remains available after launcher detaches");
#ifdef _WIN32
                check(TerminateProcess(server, 0) != 0, "terminate detached test server");
                WaitForSingleObject(server, 5000);
                CloseHandle(server);
            } else {
                process.stop();
                wait(false);
            }
#else
            check(kill(pid_t(pid), SIGTERM) == 0, "terminate detached test server");
            int status = 0;
            waitpid(pid_t(pid), &status, 0);
#endif
        } else if (process.active()) {
            process.stop();
            wait(false);
        }
    }
    check(!process.start("missing-daytona-server-executable", 15114, 2, log.string()),
          "report missing server executable");
    std::error_code ec;
    std::filesystem::remove(log, ec);
    SDL_Quit();
    return failures ? 1 : 0;
}
