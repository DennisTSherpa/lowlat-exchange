#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "exchange/market_data.hpp"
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
//
// Engine-thread mode (engine_thread = true): the work is split over two
// threads joined by two lock-free SPSC queues (spsc_queue.hpp):
//
//   network thread: socket -> request queue -> ... -> response queue -> socket
//   engine thread:            request queue -> engine -> response queue
//
// The engine thread never makes a system call, so its core's caches hold only
// the order book, not kernel networking code and data. The network thread
// busy-polls both the socket and the response queue, so this mode always
// uses a non-blocking socket. Requests may be pipelined: the client can send
// more requests before reading the earlier responses.
//
// Market-data feed (feed_port != 0): after each request, the book changes it
// caused are sent as UDP packets to 127.0.0.1:feed_port (see market_data.hpp).
// They are sent by whichever thread runs the engine, so in engine-thread mode
// the engine thread does make system calls: it sends what it has collected
// whenever it runs out of requests (see FeedPublisher).
struct ServerOptions {
    bool busy_poll = false;
    bool engine_thread = false;
    int network_core = -1;  // pin the thread that serves the socket (-1: don't pin)
    int engine_core = -1;   // pin the engine thread (engine-thread mode only)
    std::uint16_t feed_port = 0;  // publish market data to this UDP port (0: no feed)
};

class TcpServer {
public:
    // Listens on 127.0.0.1:port. Pass port 0 to let the OS pick a free port.
    TcpServer(std::uint16_t port, const ServerOptions& options);
    explicit TcpServer(std::uint16_t port, bool busy_poll = false)
        : TcpServer(port, ServerOptions{busy_poll}) {}
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    std::uint16_t port() const { return port_; }

    // The market-data feed, or nullptr if feed_port was 0.
    const feed::FeedPublisher* feed() const { return feed_.get(); }

    // Waits for one client and serves its requests until it disconnects.
    // Returns the number of requests handled.
    std::size_t serve_one_client(MatchingEngine& engine);

private:
    std::size_t serve_on_this_thread(int client, MatchingEngine& engine);
    std::size_t serve_with_engine_thread(int client, MatchingEngine& engine);

    int listen_fd_ = -1;
    std::uint16_t port_ = 0;
    ServerOptions options_;
    std::unique_ptr<feed::FeedPublisher> feed_;
};

// Applies one request to the engine and builds the response. Kept separate
// from the socket code so it can be tested without a network.
// `trades` is scratch space for the engine's trades: the server passes the
// same vector for every request so it is allocated once, not per request.
// If `updates` is given, it is filled with the feed messages this request
// produced (empty if it changed nothing).
wire::Response handle_request(MatchingEngine& engine, const Event& request,
                              std::vector<Trade>& trades,
                              feed::UpdateBuilder* updates = nullptr);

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

    // The two halves of send(), for pipelining: send several requests, then
    // read their responses (they come back in the same order).
    void send_only(const Event& request);
    wire::Response receive();

    // Batch versions: n requests in one write(), n responses read together.
    void send_batch(const Event* requests, std::size_t n);
    void receive_batch(wire::Response* responses, std::size_t n);

private:
    int fd_ = -1;
    std::vector<std::uint8_t> batch_;  // scratch bytes for the batch calls
};

}  // namespace exchange
