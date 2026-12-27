#include "app/server_process.h"

namespace app {

ServerProcess::~ServerProcess() {
    detach();
}

void ServerProcess::detach() {
    if (process_) SDL_DestroyProcess(process_);
    process_ = nullptr;
    ready_ = stopping_ = false;
    pid_ = 0;
}

bool ServerProcess::start(const std::string &executable, uint16_t port, int players, const std::string &log) {
    if (process_) {
        status_ = "A server started by this launcher is already running.";
        return false;
    }
    if (!port || players < 2 || players > 8) {
        status_ = "Server needs a valid port and 2 to 8 players.";
        return false;
    }
    SDL_IOStream *log_file = SDL_IOFromFile(log.c_str(), "ab");
    if (!log_file) {
        status_ = std::string("Cannot open server log: ") + SDL_GetError();
        return false;
    }
    const std::string port_arg = std::to_string(port), players_arg = std::to_string(players);
    const char *args[] = {executable.c_str(), port_arg.c_str(), players_arg.c_str(), "--launcher", nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props ||
        !SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args) ||
        !SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP) ||
        !SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_REDIRECT) ||
        !SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_POINTER, log_file)
#ifdef _WIN32
        || !SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true)
#endif
    ) {
        status_ = std::string("Cannot configure server process: ") + SDL_GetError();
        if (props) SDL_DestroyProperties(props);
        SDL_CloseIO(log_file);
        return false;
    }
    process_ = SDL_CreateProcessWithProperties(props);
    if (!process_) status_ = std::string("Cannot start server: ") + SDL_GetError();
    SDL_DestroyProperties(props);
    SDL_CloseIO(log_file);
    if (!process_) return false;
    pid_ = SDL_GetNumberProperty(SDL_GetProcessProperties(process_), SDL_PROP_PROCESS_PID_NUMBER, 0);
    output_.clear();
    ready_ = stopping_ = false;
    status_ = "Starting server...";
    return true;
}

bool ServerProcess::stop() {
    if (!process_ || stopping_) return false;
    if (!SDL_KillProcess(process_, true)) {
        status_ = std::string("Cannot stop server: ") + SDL_GetError();
        return false;
    }
    stopping_ = true;
    ready_ = false;
    status_ = "Stopping server...";
    return true;
}

void ServerProcess::poll() {
    if (!process_) return;
    auto read_startup = [&] {
        SDL_IOStream *out = SDL_GetProcessOutput(process_);
        if (!out) {
            status_ = std::string("Cannot read server startup status: ") + SDL_GetError();
        } else {
            char buffer[256];
            const size_t n = SDL_ReadIO(out, buffer, sizeof buffer);
            output_.append(buffer, n);
            const auto end = output_.find('\n');
            if (end != std::string::npos) {
                std::string line = output_.substr(0, end);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line == "READY") {
                    ready_ = true;
                    status_ = "Server listening";
                } else {
                    status_ = line.rfind("ERROR ", 0) == 0 ? line.substr(6) : "Invalid server startup response.";
                }
            } else if (output_.size() > 1024) {
                status_ = "Invalid server startup response.";
            } else if (!n && SDL_GetIOStatus(out) == SDL_IO_STATUS_ERROR) {
                status_ = std::string("Cannot read server startup status: ") + SDL_GetError();
            } else if (!n && SDL_GetIOStatus(out) == SDL_IO_STATUS_EOF) {
                status_ = "Server closed its startup channel; see the server log.";
            }
        }
    };
    if (!ready_ && !stopping_) read_startup();
    int exit_code = 0;
    if (SDL_WaitProcess(process_, false, &exit_code)) {
        if (!ready_ && !stopping_) read_startup();
        if (stopping_) status_ = "Server stopped";
        else if (ready_) status_ = "Server stopped or exited; see the server log if unexpected.";
        else if (status_ == "Starting server...") status_ = "Server exited before reporting startup; see the server log.";
        SDL_DestroyProcess(process_);
        process_ = nullptr;
        ready_ = stopping_ = false;
        pid_ = 0;
    }
}

} // namespace app
