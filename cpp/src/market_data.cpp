#include "exchange/market_data.hpp"

#include "exchange/wire.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace exchange::feed {

using wire::detail::get;
using wire::detail::put;

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

}  // namespace

// ---- Which messages a request produces --------------------------------------

void UpdateBuilder::begin(const OrderBook& book, const Event& event) {
    messages_.clear();  // keeps its memory
    cancelled_.reset();
    was_resting_ = book.has_order(event.order.id);
    if (event.type == EventType::Cancel) cancelled_ = book.find_order(event.order.id);
}

void UpdateBuilder::finish(const OrderBook& book, const Event& event,
                           const std::vector<Trade>& trades) {
    if (event.type == EventType::Cancel) {
        if (cancelled_ && !book.has_order(event.order.id)) {
            const Order& gone = *cancelled_;
            messages_.push_back({MessageType::Level, gone.side, gone.price,
                                 book.volume_at(gone.side, gone.price)});
        }
        return;
    }
    if (event.type != EventType::AddLimit && event.type != EventType::AddMarket) return;
    if (event.type == EventType::AddLimit && was_resting_) return;  // duplicate id: ignored

    const Side aggressor = event.order.side;
    const Side opposite = aggressor == Side::Buy ? Side::Sell : Side::Buy;
    for (const Trade& trade : trades) {
        messages_.push_back({MessageType::Trade, aggressor, trade.price, trade.quantity});
    }
    // Trades walk the opposite side price by price, so equal prices are next
    // to each other: one level update per run of equal prices.
    for (std::size_t i = 0; i < trades.size(); ++i) {
        if (i > 0 && trades[i].price == trades[i - 1].price) continue;
        messages_.push_back({MessageType::Level, opposite, trades[i].price,
                             book.volume_at(opposite, trades[i].price)});
    }
    if (event.type == EventType::AddLimit && book.has_order(event.order.id)) {
        messages_.push_back({MessageType::Level, aggressor, event.order.price,
                             book.volume_at(aggressor, event.order.price)});
    }
}

// ---- Packets ----------------------------------------------------------------

std::size_t PacketWriter::encode_packet(const Message* messages, std::size_t count) {
    std::uint8_t* out = packet_;
    put(out, next_sequence_);
    put(out, static_cast<std::uint16_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        put(out, messages[i].type);
        put(out, messages[i].side);
        put(out, messages[i].price);
        put(out, messages[i].quantity);
    }
    next_sequence_ += count;
    return static_cast<std::size_t>(out - packet_);
}

bool BookBuilder::apply(const std::uint8_t* data, std::size_t size) {
    if (size < kHeaderSize) return false;
    const std::uint8_t* in = data;
    std::uint64_t sequence = 0;
    std::uint16_t count = 0;
    get(in, sequence);
    get(in, count);
    if (size != kHeaderSize + count * kMessageSize) return false;

    ++packets_;
    if (sequence + count <= next_sequence_) return true;  // old or duplicate packet
    if (sequence < next_sequence_) return false;          // overlaps what we have: not from our writer
    if (sequence > next_sequence_) {
        ++gaps_;
        missed_messages_ += sequence - next_sequence_;
    }
    for (std::uint16_t i = 0; i < count; ++i) {
        Message m{};
        get(in, m.type);
        get(in, m.side);
        get(in, m.price);
        get(in, m.quantity);
        ++messages_;
        if (m.type == MessageType::Trade) {
            ++trades_;
            traded_quantity_ += m.quantity;
        } else if (m.side == Side::Buy) {
            if (m.quantity == 0) bids_.erase(m.price);
            else bids_[m.price] = m.quantity;
        } else {
            if (m.quantity == 0) asks_.erase(m.price);
            else asks_[m.price] = m.quantity;
        }
    }
    next_sequence_ = sequence + count;
    return true;
}

std::vector<std::pair<Price, Quantity>> BookBuilder::depth(Side side, std::size_t levels) const {
    std::vector<std::pair<Price, Quantity>> result;
    auto copy = [&](const auto& levels_map) {
        for (const auto& [price, quantity] : levels_map) {
            if (result.size() == levels) break;
            result.emplace_back(price, quantity);
        }
    };
    if (side == Side::Buy) copy(bids_);
    else copy(asks_);
    return result;
}

// ---- UDP sockets ------------------------------------------------------------

FeedPublisher::FeedPublisher(std::uint16_t port) : port_(port) {
    pending_.reserve(kMaxMessagesPerPacket);
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) fail("socket");
    // Non-blocking: if the kernel can't take the packet right now, drop it
    // rather than make the exchange wait.
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(fd_);
        fail("fcntl");
    }
}

FeedPublisher::~FeedPublisher() {
    if (fd_ >= 0) ::close(fd_);
}

void FeedPublisher::add(const std::vector<Message>& messages) {
    for (const Message& message : messages) {
        pending_.push_back(message);
        if (pending_.size() == kMaxMessagesPerPacket) flush();
    }
}

void FeedPublisher::flush() {
    if (pending_.empty()) return;
    writer_.write(pending_, [this](const std::uint8_t* data, std::size_t size) { send(data, size); });
    pending_.clear();
}

void FeedPublisher::send(const std::uint8_t* data, std::size_t size) {
    const sockaddr_in address = loopback(port_);
    ssize_t n = ::sendto(fd_, data, size, 0, reinterpret_cast<const sockaddr*>(&address),
                         sizeof(address));
    if (n == static_cast<ssize_t>(size)) ++sent_;
    else ++dropped_;  // its sequence numbers were still used, so listeners see the gap
}

FeedReceiver::FeedReceiver(std::uint16_t port, int receive_buffer_bytes) {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) fail("socket");
    if (receive_buffer_bytes > 0) {
        // The kernel caps this at net.core.rmem_max.
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer_bytes, sizeof(receive_buffer_bytes));
    }
    sockaddr_in address = loopback(port);
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(fd_);
        fail("bind");
    }
    socklen_t length = sizeof(address);
    ::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length);
    port_ = ntohs(address.sin_port);
}

FeedReceiver::~FeedReceiver() {
    if (fd_ >= 0) ::close(fd_);
}

std::size_t FeedReceiver::try_receive(std::uint8_t* buffer, std::size_t capacity) {
    ssize_t n = ::recv(fd_, buffer, capacity, MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        fail("recv");
    }
    return static_cast<std::size_t>(n);
}

}  // namespace exchange::feed
