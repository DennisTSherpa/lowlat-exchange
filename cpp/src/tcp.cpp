#include "exchange/tcp.hpp"

#include "exchange/cpu.hpp"
#include "exchange/spsc_queue.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <atomic>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>

namespace exchange {

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

// TCP is a byte stream: one read() can return part of a message, or the end
// of one message and the start of the next. These helpers loop until exactly
// `size` bytes have been read or written.
// read_exact returns false if the other side closed the connection cleanly
// before the message started.
//
// The same loops serve both modes. On a blocking socket, read() sleeps until
// data arrives. On a non-blocking (busy-poll) socket, read() returns at once
// with EAGAIN when there is nothing yet, and we simply try again: that retry
// loop is the busy-poll.
bool read_exact(int fd, std::uint8_t* data, std::size_t size) {
    std::size_t done = 0;
    while (done < size) {
        ssize_t n = ::read(fd, data + done, size - done);
        if (n == 0) {
            if (done == 0) return false;
            throw std::runtime_error("connection closed in the middle of a message");
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            fail("read");
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

void write_exact(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t done = 0;
    while (done < size) {
        ssize_t n = ::write(fd, data + done, size - done);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            fail("write");
        }
        done += static_cast<std::size_t>(n);
    }
}

void set_no_delay(int fd) {
    int on = 1;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0) fail("setsockopt");
}

// After this, read() and write() never sleep: they return -1 with errno set
// to EAGAIN when they can't make progress right now.
void set_non_blocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) fail("fcntl");
}

}  // namespace

wire::Response handle_request(MatchingEngine& engine, const Event& request,
                              std::vector<Trade>& trades, feed::UpdateBuilder* updates) {
    const OrderId id = request.order.id;
    if (updates != nullptr) updates->begin(engine.book(), request);

    // Bytes from the network can hold anything. Reject unknown message
    // types or sides before they reach the engine.
    bool known_type = request.type == EventType::AddLimit || request.type == EventType::AddMarket ||
                      request.type == EventType::Cancel;
    bool known_side = request.order.side == Side::Buy || request.order.side == Side::Sell;
    if (!known_type || !known_side) {
        return wire::Response{wire::Status::Rejected, id, 0, 0};
    }

    bool valid = request.type == EventType::Cancel
                     ? engine.book().has_order(id)
                     : request.order.quantity > 0 && !engine.book().has_order(id);

    wire::Response response{valid ? wire::Status::Accepted : wire::Status::Rejected, id, 0, 0};
    // Every request goes to the engine (and its log), even rejected ones, so
    // a replay sees exactly what the server saw. Invalid requests change nothing.
    trades.clear();  // keeps its memory, so no allocation after warm-up
    engine.process(request, trades);
    if (updates != nullptr) updates->finish(engine.book(), request, trades);
    for (const Trade& trade : trades) {
        response.filled_quantity += trade.quantity;
        response.trade_count += 1;
    }
    return response;
}

TcpServer::TcpServer(std::uint16_t port, const ServerOptions& options) : options_(options) {
    // One feed for the server's whole life, so sequence numbers keep counting
    // up across clients.
    if (options.feed_port != 0) feed_ = std::make_unique<feed::FeedPublisher>(options.feed_port);
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) fail("socket");

    int on = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(listen_fd_);
        fail("bind");
    }
    if (::listen(listen_fd_, 1) < 0) {
        ::close(listen_fd_);
        fail("listen");
    }

    // Find out which port we actually got (matters when port was 0).
    socklen_t length = sizeof(address);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length);
    port_ = ntohs(address.sin_port);
}

TcpServer::~TcpServer() {
    if (listen_fd_ >= 0) ::close(listen_fd_);
}

std::size_t TcpServer::serve_one_client(MatchingEngine& engine) {
    int client = ::accept(listen_fd_, nullptr, nullptr);
    if (client < 0) fail("accept");
    // Waiting for a client to connect still blocks; only the message loop spins.
    std::size_t handled = 0;
    try {
        set_no_delay(client);
        if (options_.busy_poll || options_.engine_thread) set_non_blocking(client);
        if (!pin_this_thread(options_.network_core)) throw std::runtime_error("could not pin network thread");
        handled = options_.engine_thread ? serve_with_engine_thread(client, engine)
                                         : serve_on_this_thread(client, engine);
    } catch (...) {
        ::close(client);
        throw;
    }
    ::close(client);
    return handled;
}

// One thread does everything: read a request, match it, write the response.
std::size_t TcpServer::serve_on_this_thread(int client, MatchingEngine& engine) {
    std::size_t handled = 0;
    wire::RequestBytes request{};
    std::vector<Trade> trades;
    trades.reserve(64);
    feed::UpdateBuilder updates;
    while (read_exact(client, request.data(), request.size())) {
        wire::Response response = handle_request(engine, wire::decode_request(request), trades,
                                                 feed_ ? &updates : nullptr);
        if (feed_) feed_->publish(updates.messages());
        wire::ResponseBytes reply = wire::encode(response);
        write_exact(client, reply.data(), reply.size());
        ++handled;
    }
    return handled;
}

// Two threads, two queues (see ServerOptions in tcp.hpp).
std::size_t TcpServer::serve_with_engine_thread(int client, MatchingEngine& engine) {
    // On the heap because each queue holds 1,024 slots; created once per client.
    constexpr std::size_t kSlots = 1024;
    auto requests = std::make_unique<SpscQueue<Event, kSlots>>();
    auto responses = std::make_unique<SpscQueue<wire::Response, kSlots>>();
    std::atomic<bool> stop{false};
    std::exception_ptr engine_error;

    std::thread engine_thread([&] {
        try {
            if (!pin_this_thread(options_.engine_core)) throw std::runtime_error("could not pin engine thread");
            std::vector<Trade> trades;
            trades.reserve(64);
            feed::UpdateBuilder updates;
            Event request{};
            while (!stop.load(std::memory_order_relaxed)) {
                if (!requests->try_pop(request)) {
                    // Out of requests: send the feed messages collected so far.
                    if (feed_) feed_->flush();
                    continue;  // spin until a request arrives
                }
                wire::Response response = handle_request(engine, request, trades,
                                                         feed_ ? &updates : nullptr);
                if (feed_) feed_->add(updates.messages());
                while (!responses->try_push(response)) {}   // spin if the network thread is behind
            }
            if (feed_) feed_->flush();
        } catch (...) {
            engine_error = std::current_exception();
            stop.store(true);
        }
    });

    // Network thread (this one). The socket is non-blocking, so read()
    // returns whatever bytes have arrived (none, part of a message, or many
    // messages) without waiting. Reading up to 4 KB per call means one system
    // call can bring in many pipelined requests. Bytes of an unfinished
    // request stay at the front of `in` until the rest arrives.
    // Responses popped in one pass are likewise sent with one write().
    constexpr std::size_t kBatch = 4096 / wire::kRequestSize;  // requests per read
    std::vector<std::uint8_t> in(kBatch * wire::kRequestSize);
    std::vector<std::uint8_t> out(kBatch * wire::kResponseSize);
    std::size_t have = 0;       // bytes waiting in `in`
    std::size_t handled = 0;
    std::size_t in_flight = 0;  // requests queued whose responses are not sent yet
    bool client_done = false;   // the client closed its side
    try {
        while (!stop.load(std::memory_order_relaxed)) {
            // Only read when there is room for the responses of what we read.
            if (!client_done && in_flight < kSlots - kBatch) {
                ssize_t n = ::read(client, in.data() + have, in.size() - have);
                if (n > 0) {
                    have += static_cast<std::size_t>(n);
                    std::size_t used = 0;
                    while (have - used >= wire::kRequestSize) {
                        wire::RequestBytes bytes;
                        std::memcpy(bytes.data(), in.data() + used, bytes.size());
                        Event request = wire::decode_request(bytes);
                        while (!requests->try_push(request) && !stop.load()) {}
                        ++in_flight;
                        used += wire::kRequestSize;
                    }
                    std::memmove(in.data(), in.data() + used, have - used);  // keep the partial one
                    have -= used;
                } else if (n == 0) {
                    if (have != 0) throw std::runtime_error("connection closed in the middle of a message");
                    client_done = true;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    fail("read");
                }
            }
            std::size_t ready = 0;
            wire::Response response;
            while (ready < kBatch && responses->try_pop(response)) {
                wire::ResponseBytes reply = wire::encode(response);
                std::memcpy(out.data() + ready * wire::kResponseSize, reply.data(), reply.size());
                ++ready;
            }
            if (ready > 0) {
                write_exact(client, out.data(), ready * wire::kResponseSize);
                in_flight -= ready;
                handled += ready;
            }
            if (client_done && in_flight == 0) break;
        }
    } catch (...) {
        stop.store(true);
        engine_thread.join();
        throw;
    }
    stop.store(true);
    engine_thread.join();
    if (engine_error) std::rethrow_exception(engine_error);
    return handled;
}

TcpClient::TcpClient(const std::string& host, std::uint16_t port, bool busy_poll) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) fail("socket");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        ::close(fd_);
        throw std::runtime_error("not an IPv4 address: " + host);
    }
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(fd_);
        fail("connect");
    }
    try {
        set_no_delay(fd_);
        if (busy_poll) set_non_blocking(fd_);
    } catch (...) {
        ::close(fd_);
        throw;
    }
}

TcpClient::~TcpClient() {
    if (fd_ >= 0) ::close(fd_);
}

wire::Response TcpClient::send(const Event& request) {
    send_only(request);
    return receive();
}

void TcpClient::send_only(const Event& request) {
    wire::RequestBytes bytes = wire::encode(request);
    write_exact(fd_, bytes.data(), bytes.size());
}

wire::Response TcpClient::receive() {
    wire::ResponseBytes reply{};
    if (!read_exact(fd_, reply.data(), reply.size())) {
        throw std::runtime_error("server closed the connection");
    }
    return wire::decode_response(reply);
}

void TcpClient::send_batch(const Event* requests, std::size_t n) {
    batch_.resize(n * wire::kRequestSize);
    for (std::size_t i = 0; i < n; ++i) {
        wire::RequestBytes bytes = wire::encode(requests[i]);
        std::memcpy(batch_.data() + i * wire::kRequestSize, bytes.data(), bytes.size());
    }
    write_exact(fd_, batch_.data(), batch_.size());
}

void TcpClient::receive_batch(wire::Response* responses, std::size_t n) {
    batch_.resize(n * wire::kResponseSize);
    if (n > 0 && !read_exact(fd_, batch_.data(), batch_.size())) {
        throw std::runtime_error("server closed the connection");
    }
    for (std::size_t i = 0; i < n; ++i) {
        wire::ResponseBytes bytes;
        std::memcpy(bytes.data(), batch_.data() + i * wire::kResponseSize, bytes.size());
        responses[i] = wire::decode_response(bytes);
    }
}

}  // namespace exchange
