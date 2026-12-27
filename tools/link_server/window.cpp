#include "window.h"
#include "app/hub_link.h"

#include <SDL3/SDL.h>
#include "imgui.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <system_error>
#include <thread>

namespace {

void report_startup_error(bool launcher, const std::string &error) {
    if (launcher) std::fprintf(stdout, "ERROR %s\n", error.c_str());
    std::fprintf(stderr, "link server: %s\n", error.c_str());
}

class Window {
public:
    ~Window() {
        if (renderer_backend_) ImGui_ImplSDLRenderer3_Shutdown();
        if (platform_backend_) ImGui_ImplSDL3_Shutdown();
        if (context_) ImGui::DestroyContext();
        if (renderer_) SDL_DestroyRenderer(renderer_);
        if (window_) SDL_DestroyWindow(window_);
        if (sdl_) SDL_Quit();
    }

    bool open() {
        if (!SDL_Init(SDL_INIT_VIDEO)) return false;
        sdl_ = true;
        window_ = SDL_CreateWindow("Daytona Link Server", 680, 360, SDL_WINDOW_RESIZABLE);
        if (!window_) return false;
        renderer_ = SDL_CreateRenderer(window_, nullptr);
        if (!renderer_) return false;
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        context_ = true;
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::StyleColorsDark();
        ImGui::GetStyle().ScaleAllSizes(SDL_GetWindowDisplayScale(window_));
        if (!ImGui_ImplSDL3_InitForSDLRenderer(window_, renderer_)) return false;
        platform_backend_ = true;
        if (!ImGui_ImplSDLRenderer3_Init(renderer_)) return false;
        renderer_backend_ = true;
        return true;
    }

    bool draw(uint16_t port, int expected, bool started, const std::vector<app::HubServer::Player> &players) {
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("Server status", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Text("Listening on port %u  |  Players: %d / %d", unsigned(port), int(players.size()), expected);
        ImGui::TextUnformatted(started ? "Session in progress" : "Waiting for players");
        ImGui::TextDisabled("Players are identified by their network address, not a username.");
        ImGui::Separator();
        if (ImGui::BeginTable("players", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                            ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Address");
            ImGui::TableSetupColumn("Cabinet");
            ImGui::TableSetupColumn("Car");
            ImGui::TableSetupColumn("Status");
            ImGui::TableHeadersRow();
            for (const auto &player : players) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(player.address.c_str());
                ImGui::TableNextColumn();
                const char *role = "Pending";
                if (player.role == app::HubServer::Player::Role::Master) role = "Master";
                else if (player.role == app::HubServer::Player::Role::Slave) role = "Slave";
                if (player.cabinet) ImGui::Text("%s #%d", role, player.cabinet);
                else ImGui::TextUnformatted(role);
                ImGui::TableNextColumn();
                if (player.car) ImGui::Text("%d", player.car);
                else ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (started) ImGui::TextUnformatted("Playing");
                else if (player.ready) ImGui::TextUnformatted("Ready");
                else ImGui::TextUnformatted("Waiting");
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        ImGui::TextWrapped("Closing this window stops the server and disconnects all players.");
        ImGui::End();
        ImGui::Render();
        if (!SDL_SetRenderDrawColor(renderer_, 24, 24, 24, 255) || !SDL_RenderClear(renderer_)) return false;
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer_);
        return SDL_RenderPresent(renderer_);
    }

private:
    SDL_Window *window_ = nullptr;
    SDL_Renderer *renderer_ = nullptr;
    bool sdl_ = false, context_ = false, platform_backend_ = false, renderer_backend_ = false;
};

} // namespace

int run_server_window(app::HubServer &server, int expected, bool launcher) {
    Window window;
    if (!window.open()) {
        report_startup_error(launcher, std::string("Cannot open server window: ") + SDL_GetError());
        return 1;
    }
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::thread network;
    try {
        network = std::thread([&] {
            while (!stopping.load()) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    server.poll();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    } catch (const std::system_error &e) {
        report_startup_error(launcher, std::string("Cannot start server thread: ") + e.what());
        return 1;
    }
    if (launcher) {
        std::fprintf(stdout, "READY\n");
        std::fclose(stdout);
    }
    std::string error;
    bool done = false;
    Uint64 next_frame = 0;
    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) done = true;
        }
        const Uint64 now = SDL_GetTicks();
        if (now >= next_frame && !done) {
            std::vector<app::HubServer::Player> players;
            bool started;
            {
                std::lock_guard<std::mutex> lock(mutex);
                players = server.players();
                started = server.started();
                error = server.error();
            }
            if (!error.empty()) break;
            if (!window.draw(server.port(), expected, started, players)) {
                error = std::string("Cannot draw server window: ") + SDL_GetError();
                break;
            }
            next_frame = now + 33;
        }
        SDL_Delay(1);
    }
    stopping.store(true);
    network.join();
    if (!error.empty()) {
        std::fprintf(stderr, "link server: %s\n", error.c_str());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Daytona Link Server", error.c_str(), nullptr);
        return 1;
    }
    return 0;
}
