#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <string>

namespace app {

class ServerProcess {
public:
    ~ServerProcess();
    ServerProcess(const ServerProcess &) = delete;
    ServerProcess &operator=(const ServerProcess &) = delete;
    ServerProcess() = default;

    bool start(const std::string &executable, uint16_t port, int players, const std::string &log);
    bool stop();
    void poll();
    void detach();

    bool active() const { return process_ != nullptr; }
    bool ready() const { return ready_; }
    const std::string &status() const { return status_; }
    Sint64 pid() const { return pid_; }

private:
    SDL_Process *process_ = nullptr;
    bool ready_ = false, stopping_ = false;
    Sint64 pid_ = 0;
    std::string output_, status_ = "Not running";
};

} // namespace app
