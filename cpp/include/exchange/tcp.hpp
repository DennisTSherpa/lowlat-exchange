#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "exchange/matching_engine.hpp"
#include "exchange/wire.hpp"

namespace exchange {

// A deliberately simple order-entry server built on plain blocking POSIX
// sockets:
//   - one client at a time,
//   - for each 22-byte request: apply it to the engine, send one 17-byte
//     response, then read the next request.
// TCP_NODELAY is set so small responses go out immediately instead of
// being held back to be combined with later data (Nagle's algorithm).
//
// Busy-poll mode (busy_poll = true): the connected socket is made
// non-blocking, and instead of sleeping inside read() until data arrives,
// the thread asks the socket again and again in a tight loop. This skips
// the cost of the kernel putting the thread to sleep and waking it up
// for every message, at the price of keeping one CPU core 100% busy.
class TcpServer {
public:
    // Listens on 127.0.0.1:port. Pass port 0 to let the OS pick a free port.
    explicit TcpServer(std::uint16_t port, bool busy_poll = false);
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    std::uint16_t port() const { return port_; }

    // Waits for one client and serves its requests until it disconnects.
    // Returns the number of requests handled.
    std::size_t serve_one_client(MatchingEngine& engine);

private:
    int listen_fd_ = -1;
    std::uint16_t port_ = 0;
    bool busy_poll_ = false;
};

// Applies one request to the engine and builds the response. Kept separate
// from the socket code so it can be tested without a network.
// `trades` is scratch space for the engine's trades: the server passes the
// same vector for every request so it is allocated once, not per request.
wire::Response handle_request(MatchingEngine& engine, const Event& request,
                              std::vector<Trade>& trades);

// Convenience version with its own scratch vector (used by tests).
inline wire::Response handle_request(MatchingEngine& engine, const Event& request) {
    std::vector<Trade> trades;
    return handle_request(engine, request, trades);
}

class TcpClient {
public:
    // busy_poll: spin on a non-blocking socket while waiting for the
    // response, instead of sleeping in read(). See TcpServer.
    TcpClient(const std::string& host, std::uint16_t port, bool busy_poll = false);
    ~TcpClient();

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;

    // Sends one request and waits for its response.
    wire::Response send(const Event& request);

private:
    int fd_ = -1;
};

}  // namespace exchange
