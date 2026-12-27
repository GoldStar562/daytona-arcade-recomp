#include "app/hub_link.h"
#include "runtime/comm_board.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <deque>
#include <memory>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

class QueuedHub : public rt::HubTransport {
public:
    void poll(bool) override {}
    void reset() override {}
    bool ready() const override { return true; }
    bool failed() const override { return false; }
    int id() const override { return 1; }
    int count() const override { return 2; }
    bool send_state(const uint8_t *) override { return true; }
    int read_state(int &source, uint8_t *state) override {
        if (updates.empty()) return 0;
        source = updates.front();
        updates.pop_front();
        std::fill_n(state, kStateSize, uint8_t(source));
        return 1;
    }
    std::deque<int> updates;
};

void flag_timing() {
    std::vector<uint8_t> ram(0x4000);
    QueuedHub hub;
    rt::CommBoard board(ram.data());
    board.set_hub_transport(&hub);
    board.fg_w(1);
    board.cn_w(1);
    board.vblank();
    board.fg_r(); board.fg_r();
    const uint8_t initial = board.fg_r() & 0x80;
    hub.updates = {1, 2, 1, 2};
    board.vblank();
    board.fg_r(); board.fg_r();
    const uint8_t updated = board.fg_r() & 0x80;
    check(initial != updated, "multiple updates produce one frame flag transition");
    hub.updates = {1, 2};
    check((board.fg_r() & 0x80) == updated, "mid-frame updates do not toggle the frame flag");
    board.vblank();
    board.fg_r(); board.fg_r();
    check((board.fg_r() & 0x80) == initial, "the next frame exposes pending updates");
}

struct SimulatedNetwork {
    struct Update {
        int due, source;
        std::array<uint8_t, rt::HubTransport::kStateSize> data;
    };
    int now = 0, delay;
    std::vector<std::deque<Update>> incoming;
    SimulatedNetwork(int count, int one_way) : delay(one_way), incoming(size_t(count)) {}
};

class DelayedHub : public rt::HubTransport {
public:
    DelayedHub(SimulatedNetwork &network, int id) : network_(network), id_(id) {}
    void poll(bool) override {}
    void reset() override {}
    bool ready() const override { return true; }
    bool failed() const override { return false; }
    int id() const override { return id_; }
    int count() const override { return int(network_.incoming.size()); }
    bool send_state(const uint8_t *state) override {
        SimulatedNetwork::Update update{};
        update.due = network_.now + 2 * network_.delay;
        update.source = id_;
        std::copy_n(state, kStateSize, update.data.begin());
        for (auto &queue : network_.incoming) queue.push_back(update);
        return true;
    }
    int read_state(int &source, uint8_t *state) override {
        auto &queue = network_.incoming[size_t(id_ - 1)];
        if (queue.empty() || queue.front().due > network_.now) return 0;
        source = queue.front().source;
        std::copy(queue.front().data.begin(), queue.front().data.end(), state);
        queue.pop_front();
        return 1;
    }
private:
    SimulatedNetwork &network_;
    int id_;
};

void simulated_latency(int count, int one_way) {
    SimulatedNetwork network(count, one_way);
    std::vector<std::vector<uint8_t>> ram(size_t(count), std::vector<uint8_t>(0x4000));
    std::vector<std::unique_ptr<DelayedHub>> links;
    std::vector<std::unique_ptr<rt::CommBoard>> boards;
    for (int i = 0; i < count; ++i) {
        links.push_back(std::make_unique<DelayedHub>(network, i + 1));
        boards.push_back(std::make_unique<rt::CommBoard>(ram[size_t(i)].data()));
        boards.back()->set_hub_transport(links.back().get());
        boards.back()->fg_w(i == 0 ? 1 : 0);
        boards.back()->cn_w(1);
    }
    for (int frame = 1; frame <= 200; ++frame) {
        network.now = frame * 17;
        for (int i = 0; i < count; ++i) {
            auto &r = ram[size_t(i)];
            r[0x2000] = uint8_t(frame);
            r[0x2001] = uint8_t(frame >> 8);
            r[0x2002] = uint8_t(i + 1);
            boards[size_t(i)]->vblank();
        }
    }
    int worst = 0;
    for (int i = 0; i < count; ++i) for (int slot = 0; slot < count - 1; ++slot) {
        const auto &r = ram[size_t(i)];
        const size_t offset = size_t(0x21c0 + slot * rt::HubTransport::kStateSize);
        const int frame = r[offset] | (int(r[offset + 1]) << 8);
        const int expected_id = (i + 1 + slot) % count + 1;
        const int age = network.now - frame * 17;
        check(r[offset + 2] == expected_id, "delayed updates reach the correct ring slot");
        check(age >= 2 * one_way && age <= 2 * one_way + 34, "server update age stays within two links and two frames");
        worst = std::max(worst, age);
    }
    if (count == 8) std::printf("simulated 8 cabinets, %d ms per link: worst update age %d ms\n", one_way, worst);
}

void session(int count) {
    app::HubServer server(0, count);
    check(server.error().empty() && server.port() != 0, "server binds an available port");
    if (!server.error().empty()) return;

    std::vector<std::vector<uint8_t>> ram(size_t(count), std::vector<uint8_t>(0x4000));
    std::vector<std::unique_ptr<app::HubLink>> links;
    std::vector<std::unique_ptr<rt::CommBoard>> boards;
    const std::string address = "127.0.0.1:" + std::to_string(server.port());
    for (int i = 0; i < count; ++i) {
        links.push_back(std::make_unique<app::HubLink>(address));
        boards.push_back(std::make_unique<rt::CommBoard>(ram[size_t(i)].data()));
        boards.back()->set_hub_transport(links.back().get());
        boards.back()->fg_w(0);
        boards.back()->cn_w(1);
    }

    auto step = [&] {
        server.poll();
        for (auto &board : boards) {
            board->vblank();
            board->fg_r(); board->fg_r(); board->fg_r();
        }
        server.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    for (int i = 0; i < 30; ++i) step();
    check(std::none_of(boards.begin(), boards.end(), [](const auto &b) { return b->link() == rt::CommBoard::Link::Up; }),
          "server waits for exactly one master");
    boards.back()->fg_w(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           std::any_of(boards.begin(), boards.end(), [](const auto &b) { return b->link() != rt::CommBoard::Link::Up; }))
        step();
    const bool ready = std::all_of(boards.begin(), boards.end(), [count](const auto &b) {
        return b->link() == rt::CommBoard::Link::Up && b->id() >= 1 && b->id() <= count && b->count() == count;
    });
    check(ready, "server numbers every cabinet");
    if (!ready) {
        for (const auto &link : links) std::fprintf(stderr, "  client: %s\n", link->status().c_str());
        return;
    }
    check(boards.back()->id() == 1, "master receives id 1");
    for (int id = 1; id <= count; ++id)
        check(std::count_if(boards.begin(), boards.end(), [id](const auto &b) { return b->id() == id; }) == 1,
              "server assigns each cabinet a unique id");
    for (int i = 0; i < count; ++i) {
        for (int j = 0; j < rt::HubTransport::kStateSize; ++j)
            ram[size_t(i)][size_t(0x2000 + j)] = uint8_t(i * 31 + j);
    }
    for (int i = 0; i < 80; ++i) step();
    for (int i = 0; i < count; ++i) {
        for (int slot = 0; slot < 8; ++slot) {
            const int source_id = (boards[size_t(i)]->id() + slot) % count + 1;
            auto source = std::find_if(boards.begin(), boards.end(), [source_id](const auto &b) { return b->id() == source_id; });
            check(source != boards.end(), "every server id is assigned");
            if (source == boards.end()) continue;
            const size_t source_index = size_t(source - boards.begin());
            const int offset = 0x21c0 + slot * rt::HubTransport::kStateSize;
            bool matches = true;
            for (int j = 0; j < rt::HubTransport::kStateSize; ++j)
                matches &= ram[size_t(i)][size_t(offset + j)] == uint8_t(source_index * 31 + j);
            check(matches, "server orders complete cabinet states in ring order");
        }
    }
    if (count != 2) boards[0]->cn_w(0);
    const auto lost_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < lost_deadline &&
           std::any_of(boards.begin() + 1, boards.end(), [](const auto &b) { return b->link() != rt::CommBoard::Link::Lost; })) {
        if (count != 2) step();
        else {
            server.poll();
            boards[1]->vblank();
            server.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    check(std::all_of(boards.begin() + 1, boards.end(), [](const auto &b) { return b->link() == rt::CommBoard::Link::Lost; }),
          count == 2 ? "server closes a session when a cabinet stops sending" :
                       "all remaining cabinets lose a disconnected session");
    if (count == 4) {
        for (auto &board : boards) board->cn_w(0);
        for (size_t i = 0; i < boards.size(); ++i) {
            boards[i]->fg_w(i + 1 == boards.size() ? 1 : 0);
            boards[i]->cn_w(1);
        }
        const auto restart_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < restart_deadline &&
               std::any_of(boards.begin(), boards.end(), [](const auto &b) { return b->link() != rt::CommBoard::Link::Up; }))
            step();
        check(std::all_of(boards.begin(), boards.end(), [](const auto &b) { return b->link() == rt::CommBoard::Link::Up; }),
              "server accepts a fresh session after reset");
        server.poll();
        const auto stall_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3300);
        while (std::chrono::steady_clock::now() < stall_deadline) {
            server.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (auto &board : boards) board->vblank();
        check(std::all_of(boards.begin(), boards.end(), [](const auto &b) { return b->link() == rt::CommBoard::Link::Lost; }),
              "server expires a session when every cabinet stops sending");
    }
}
}

int main() {
    app::HubLink invalid("not-an-address");
    check(invalid.failed(), "invalid server address is rejected");
    app::HubServer bad(0, 9);
    check(!bad.error().empty(), "invalid cabinet count is rejected");
    flag_timing();
    for (int n : {2, 4, 8}) for (int delay : {10, 25, 50}) simulated_latency(n, delay);
    for (int n : {2, 4, 8}) session(n);
    if (failures) return 1;
    std::puts("server link sessions passed");
    return 0;
}
