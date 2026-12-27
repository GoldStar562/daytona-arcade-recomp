#pragma once

#include "runtime/comm_board.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace app {

// A single connection to the state-ordering server. Socket I/O is nonblocking.
class HubLink final : public rt::HubTransport {
public:
    explicit HubLink(const std::string &address, int car_number = 0);
    ~HubLink() override;
    HubLink(const HubLink &) = delete;
    HubLink &operator=(const HubLink &) = delete;

    void poll(bool master) override;
    void poll_lobby();
    bool assigned() const;
    void reset() override;
    bool ready() const override;
    bool failed() const override;
    int id() const override;
    int count() const override;
    bool send_state(const uint8_t *state) override;
    int read_state(int &id, uint8_t *state) override;
    const std::string &status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// One fixed-size lobby; when a player leaves, all cabinets lose that session.
class HubServer {
public:
    struct Player {
        enum class Role { Pending, Master, Slave };
        std::string address;
        int cabinet = 0;
        int car = 0;
        Role role = Role::Pending;
        bool ready = false;
    };

    HubServer(uint16_t port, int players);
    ~HubServer();
    HubServer(const HubServer &) = delete;
    HubServer &operator=(const HubServer &) = delete;
    void poll();
    const std::string &error() const;
    uint16_t port() const;
    std::vector<Player> players() const;
    bool started() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app
