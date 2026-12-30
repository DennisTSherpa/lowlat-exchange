#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "exchange/event_log.hpp"
#include "exchange/order_book.hpp"
#include "exchange/types.hpp"

namespace exchange::feed {

// A market-data feed: after every request, the exchange tells everyone
// watching what changed in the book, so they can keep their own copy of it.
//
// Order entry (tcp.hpp) is private to one client. The feed is public and
// one-way, so it goes out over UDP: one packet can reach any number of
// listeners, nothing waits for acknowledgements, and a slow listener cannot
// slow the exchange down. The price is that UDP packets can be lost. Every
// message therefore carries a sequence number, so a listener knows when it
// missed something.
//
// Two kinds of message, 14 bytes each:
//   type (1) | side (1) | price (8) | quantity (4)
//
//   'L' level update: the total quantity now resting at this price on this
//       side. 0 means the level is gone. Sending the new total (not "+5" or
//       "-3") means a listener that missed a packet heals that level the
//       next time it changes.
//   'T' trade: `quantity` traded at `price`; `side` is the side of the
//       incoming (aggressive) order.
//
// Packet = header + messages:
//   sequence number of the first message (8) | message count (2) | messages
// Messages are numbered 1, 2, 3, ... across the whole session. A request that
// changes nothing sends no packet. Numbers use native byte order, as in wire.hpp.

enum class MessageType : std::uint8_t { Level = 'L', Trade = 'T' };

struct Message {
    MessageType type;
    Side side;
    Price price;
    Quantity quantity;

    bool operator==(const Message&) const = default;
};

constexpr std::size_t kMessageSize = 14;
constexpr std::size_t kHeaderSize = 10;
// Keep packets under a typical network MTU (1,500 bytes) so they are never split.
constexpr std::size_t kMaxPacketSize = 1400;
constexpr std::size_t kMaxMessagesPerPacket = (kMaxPacketSize - kHeaderSize) / kMessageSize;  // 99

// Works out which messages one request produces. Call begin() just before
// the engine processes the request and finish() just after:
//   - trades: one 'T' message per trade,
//   - the opposite side: one 'L' message per price that traded,
//   - the order's own side: one 'L' message if the order rested, or if a
//     cancel removed it.
// begin() is needed because after a cancel the order is gone from the book,
// so its side and price must be looked up first.
class UpdateBuilder {
public:
    void begin(const OrderBook& book, const Event& event);
    void finish(const OrderBook& book, const Event& event, const std::vector<Trade>& trades);

    // The messages from the last finish(). The vector is reused, so after
    // warm-up building messages does not allocate.
    const std::vector<Message>& messages() const { return messages_; }

private:
    std::vector<Message> messages_;
    std::optional<Order> cancelled_;  // what a cancel will remove
    bool was_resting_ = false;        // the order's id was already in the book
};

// Numbers messages and cuts them into packets. `send` is called once per
// packet with its bytes (a socket send in FeedPublisher, a plain function in
// tests).
class PacketWriter {
public:
    template <typename Send>
    void write(const std::vector<Message>& messages, Send&& send) {
        std::size_t first = 0;
        while (first < messages.size()) {
            std::size_t count = std::min(kMaxMessagesPerPacket, messages.size() - first);
            std::size_t size = encode_packet(&messages[first], count);
            send(packet_, size);
            first += count;
        }
    }
    std::uint64_t next_sequence() const { return next_sequence_; }

private:
    // Writes header + `count` messages into packet_ and returns its size.
    std::size_t encode_packet(const Message* messages, std::size_t count);

    std::uint64_t next_sequence_ = 1;
    std::uint8_t packet_[kMaxPacketSize] = {};
};

// The listener's side: applies packets to its own copy of the book.
class BookBuilder {
public:
    // Applies one packet. A packet that starts past the next expected
    // sequence number means packets were lost: the missing messages are
    // counted and the book is marked stale (a real system would now ask for
    // a snapshot). Packets older than expected (duplicates) are ignored.
    // Returns false for a packet that is too short or malformed.
    bool apply(const std::uint8_t* data, std::size_t size);

    // Same shape as OrderBook::depth: best first, (price, quantity).
    std::vector<std::pair<Price, Quantity>> depth(Side side, std::size_t levels) const;

    std::uint64_t next_sequence() const { return next_sequence_; }
    std::uint64_t packets() const { return packets_; }
    std::uint64_t messages() const { return messages_; }
    std::uint64_t missed_messages() const { return missed_messages_; }
    std::uint64_t gaps() const { return gaps_; }
    std::uint64_t trades() const { return trades_; }
    std::uint64_t traded_quantity() const { return traded_quantity_; }
    bool stale() const { return missed_messages_ > 0; }

private:
    // The listener is not on the exchange's hot path, so plain std::map is fine.
    std::map<Price, Quantity, std::greater<Price>> bids_;  // highest first
    std::map<Price, Quantity> asks_;                       // lowest first
    std::uint64_t next_sequence_ = 1;
    std::uint64_t packets_ = 0;
    std::uint64_t messages_ = 0;
    std::uint64_t missed_messages_ = 0;
    std::uint64_t gaps_ = 0;
    std::uint64_t trades_ = 0;
    std::uint64_t traded_quantity_ = 0;
};

// Sends feed packets as UDP datagrams to 127.0.0.1:port. Fire and forget:
// if the listener's receive buffer is full, the packet is dropped and
// counted, and the exchange carries on.
//
// Every packet costs one system call (sendto, ~1-2 us), much more than
// matching an order (~0.05 us). So messages are collected with add() and
// sent with flush(): the server flushes after each request when requests
// come one at a time, and only when it runs out of requests (or a packet is
// full) when they come in bursts. Under load that packs up to 99 messages
// into one packet instead of sending one packet per request.
class FeedPublisher {
public:
    explicit FeedPublisher(std::uint16_t port);
    ~FeedPublisher();
    FeedPublisher(const FeedPublisher&) = delete;
    FeedPublisher& operator=(const FeedPublisher&) = delete;

    // Queues messages; sends a packet whenever a full one is ready.
    void add(const std::vector<Message>& messages);
    // Sends whatever is queued (nothing if empty).
    void flush();
    void publish(const std::vector<Message>& messages) {
        add(messages);
        flush();
    }

    std::uint64_t packets_sent() const { return sent_; }
    std::uint64_t packets_dropped() const { return dropped_; }

private:
    void send(const std::uint8_t* data, std::size_t size);

    int fd_ = -1;
    std::uint16_t port_;
    PacketWriter writer_;
    std::vector<Message> pending_;  // reserved once, never grows past one packet
    std::uint64_t sent_ = 0;
    std::uint64_t dropped_ = 0;
};

// Listens for feed packets on 127.0.0.1:port (0: let the OS pick).
class FeedReceiver {
public:
    explicit FeedReceiver(std::uint16_t port, int receive_buffer_bytes = 0);
    ~FeedReceiver();
    FeedReceiver(const FeedReceiver&) = delete;
    FeedReceiver& operator=(const FeedReceiver&) = delete;

    std::uint16_t port() const { return port_; }

    // Non-blocking: copies one waiting packet into `buffer` and returns its
    // size, or returns 0 if nothing is waiting.
    std::size_t try_receive(std::uint8_t* buffer, std::size_t capacity);

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

}  // namespace exchange::feed
