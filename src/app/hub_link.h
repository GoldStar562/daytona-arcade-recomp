#pragma once

#include "runtime/comm_board.h"

#include <cstdint>
#include <memory>
#include <string>

namespace app {

// A single connection to the state-ordering server. Socket I/O is nonblocking.
class HubLink final : public rt::HubTransport {
public:
    explicit HubLink(const std::string &address);
    ~HubLink() override;
    HubLink(const HubLink &) = delete;
    HubLink &operator=(const HubLink &) = delete;

    void poll(bool master) override;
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
    HubServer(uint16_t port, int players);
    ~HubServer();
    HubServer(const HubServer &) = delete;
    HubServer &operator=(const HubServer &) = delete;
    void poll();
    const std::string &error() const;
    uint16_t port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app
