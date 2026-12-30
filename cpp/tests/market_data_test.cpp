#include "exchange/market_data.hpp"

#include "exchange/tcp.hpp"

#include <gtest/gtest.h>

#include <random>
#include <thread>
#include <vector>

namespace exchange {
namespace {

using feed::BookBuilder;
using feed::Message;
using feed::MessageType;
using feed::PacketWriter;
using feed::UpdateBuilder;

Event limit(OrderId id, Side side, Price price, Quantity qty) {
    return {EventType::AddLimit, Order{id, side, price, qty}};
}
Event market(OrderId id, Side side, Quantity qty) {
    return {EventType::AddMarket, Order{id, side, 0, qty}};
}
Event cancel(OrderId id) { return {EventType::Cancel, Order{id, Side::Buy, 0, 0}}; }

// Runs one request through the engine and returns the feed messages it made.
std::vector<Message> run(MatchingEngine& engine, UpdateBuilder& updates, const Event& event) {
    std::vector<Trade> trades;
    handle_request(engine, event, trades, &updates);
    return updates.messages();
}

Message level(Side side, Price price, Quantity qty) { return {MessageType::Level, side, price, qty}; }
Message trade(Side aggressor, Price price, Quantity qty) { return {MessageType::Trade, aggressor, price, qty}; }

TEST(MarketData, MessagesForEachKindOfRequest) {
    MatchingEngine engine;
    UpdateBuilder updates;

    EXPECT_EQ(run(engine, updates, limit(1, Side::Sell, 101, 5)),
              (std::vector{level(Side::Sell, 101, 5)}));
    EXPECT_EQ(run(engine, updates, limit(2, Side::Sell, 101, 3)),
              (std::vector{level(Side::Sell, 101, 8)}));
    EXPECT_EQ(run(engine, updates, limit(3, Side::Sell, 102, 4)),
              (std::vector{level(Side::Sell, 102, 4)}));

    // Buy 10 up to 102: takes all 8 at 101, 2 of the 4 at 102. Nothing rests.
    EXPECT_EQ(run(engine, updates, limit(4, Side::Buy, 102, 10)),
              (std::vector{trade(Side::Buy, 101, 5), trade(Side::Buy, 101, 3),
                           trade(Side::Buy, 102, 2), level(Side::Sell, 101, 0),
                           level(Side::Sell, 102, 2)}));

    // Buy 5 at 102: fills the last 2, the other 3 rest as a new bid.
    EXPECT_EQ(run(engine, updates, limit(5, Side::Buy, 102, 5)),
              (std::vector{trade(Side::Buy, 102, 2), level(Side::Sell, 102, 0),
                           level(Side::Buy, 102, 3)}));

    // Market sell 1 against the bid.
    EXPECT_EQ(run(engine, updates, market(6, Side::Sell, 1)),
              (std::vector{trade(Side::Sell, 102, 1), level(Side::Buy, 102, 2)}));

    // Cancel: the level drops by what was left.
    EXPECT_EQ(run(engine, updates, cancel(5)), (std::vector{level(Side::Buy, 102, 0)}));
}

TEST(MarketData, RequestsThatChangeNothingSendNothing) {
    MatchingEngine engine;
    UpdateBuilder updates;
    run(engine, updates, limit(1, Side::Buy, 100, 5));
    EXPECT_TRUE(run(engine, updates, limit(1, Side::Buy, 99, 5)).empty());  // duplicate id
    EXPECT_TRUE(run(engine, updates, limit(2, Side::Buy, 99, 0)).empty());  // zero quantity
    EXPECT_TRUE(run(engine, updates, cancel(42)).empty());                  // unknown id
    EXPECT_TRUE(run(engine, updates, market(3, Side::Buy, 5)).empty());     // no asks
    Event garbage = limit(4, Side::Buy, 100, 5);
    garbage.type = static_cast<EventType>(77);
    EXPECT_TRUE(run(engine, updates, garbage).empty());
}

TEST(MarketData, PacketsSplitAndSequenceNumbersCount) {
    PacketWriter writer;
    std::vector<Message> messages;
    for (int i = 0; i < 250; ++i) messages.push_back(level(Side::Buy, 1000 + i, 1 + i));

    std::vector<std::vector<std::uint8_t>> packets;
    auto keep = [&](const std::uint8_t* data, std::size_t size) { packets.emplace_back(data, data + size); };
    writer.write(messages, keep);
    writer.write({}, keep);  // nothing to say: no packet
    ASSERT_EQ(packets.size(), 3u);  // 99 + 99 + 52
    EXPECT_EQ(packets[0].size(), feed::kHeaderSize + 99 * feed::kMessageSize);
    EXPECT_LE(packets[0].size(), feed::kMaxPacketSize);
    EXPECT_EQ(writer.next_sequence(), 251u);

    BookBuilder book;
    for (const auto& packet : packets) EXPECT_TRUE(book.apply(packet.data(), packet.size()));
    EXPECT_EQ(book.messages(), 250u);
    EXPECT_FALSE(book.stale());
    auto bids = book.depth(Side::Buy, 2);
    ASSERT_EQ(bids.size(), 2u);
    EXPECT_EQ(bids[0], (std::pair<Price, Quantity>{1249, 250}));

    EXPECT_TRUE(book.apply(packets[1].data(), packets[1].size()));  // duplicate: ignored
    EXPECT_EQ(book.messages(), 250u);
    EXPECT_FALSE(book.apply(packets[0].data(), 5));  // too short
}

TEST(MarketData, LostPacketIsDetected) {
    MatchingEngine engine;
    UpdateBuilder updates;
    PacketWriter writer;
    BookBuilder book;
    int packet_number = 0;
    auto deliver_except_second = [&](const std::uint8_t* data, std::size_t size) {
        if (++packet_number != 2) book.apply(data, size);
    };
    for (OrderId id = 1; id <= 4; ++id) {
        writer.write(run(engine, updates, limit(id, Side::Sell, 100 + id, 1)), deliver_except_second);
    }
    EXPECT_EQ(book.gaps(), 1u);
    EXPECT_EQ(book.missed_messages(), 1u);
    EXPECT_TRUE(book.stale());
    EXPECT_EQ(book.depth(Side::Sell, 10).size(), 3u);  // the level at 102 never arrived

    // Levels carry totals, so the missed level heals the next time it changes.
    writer.write(run(engine, updates, limit(5, Side::Sell, 102, 1)), deliver_except_second);
    EXPECT_EQ(book.depth(Side::Sell, 10), engine.book().depth(Side::Sell, 10));
}

// The main check: a random stream of limits, markets and cancels. After
// every request, the book rebuilt from the feed alone must equal the
// engine's book, level by level.
TEST(MarketData, RebuiltBookMatchesEngineOnRandomSession) {
    for (std::uint32_t seed : {1u, 2u, 3u}) {
        std::mt19937 rng(seed);
        std::uniform_int_distribution<int> percent(0, 99);
        std::uniform_int_distribution<Price> price(90, 110);
        std::uniform_int_distribution<Quantity> qty(1, 30);
        MatchingEngine engine;
        UpdateBuilder updates;
        PacketWriter writer;
        BookBuilder book;
        auto deliver = [&](const std::uint8_t* data, std::size_t size) { ASSERT_TRUE(book.apply(data, size)); };

        OrderId next_id = 1;
        for (int step = 0; step < 20000; ++step) {
            int roll = percent(rng);
            Side side = percent(rng) < 50 ? Side::Buy : Side::Sell;
            Event event;
            if (roll < 30 && next_id > 1) {
                event = cancel(std::uniform_int_distribution<OrderId>(1, next_id - 1)(rng));
            } else if (roll < 35) {
                event = market(next_id++, side, qty(rng) * 3);
            } else if (roll < 37 && next_id > 1) {
                event = limit(next_id - 1, side, price(rng), qty(rng));  // often a duplicate id
            } else {
                event = limit(next_id++, side, price(rng), qty(rng));
            }
            writer.write(run(engine, updates, event), deliver);
            ASSERT_EQ(book.depth(Side::Buy, 100), engine.book().depth(Side::Buy, 100))
                << "seed " << seed << " step " << step;
            ASSERT_EQ(book.depth(Side::Sell, 100), engine.book().depth(Side::Sell, 100))
                << "seed " << seed << " step " << step;
        }
        EXPECT_FALSE(book.stale());
        EXPECT_GT(book.trades(), 1000u);
    }
}

// add() holds messages back until a packet is full; flush() sends the rest.
TEST(MarketData, PublisherBatchesUntilFlush) {
    feed::FeedReceiver receiver(0);
    feed::FeedPublisher publisher(receiver.port());
    BookBuilder book;
    std::uint8_t packet[2048];
    auto drain = [&] {
        int packets = 0;
        while (std::size_t size = receiver.try_receive(packet, sizeof(packet))) {
            EXPECT_TRUE(book.apply(packet, size));
            ++packets;
        }
        return packets;
    };

    publisher.add({level(Side::Buy, 100, 1)});
    publisher.add({level(Side::Buy, 101, 1), level(Side::Buy, 102, 1)});
    EXPECT_EQ(drain(), 0);
    publisher.flush();
    EXPECT_EQ(drain(), 1);
    EXPECT_EQ(book.messages(), 3u);

    std::vector<Message> many;
    for (int i = 0; i < 250; ++i) many.push_back(level(Side::Sell, 200 + i, 1));
    publisher.add(many);
    EXPECT_EQ(drain(), 2);  // two full packets of 99 went out by themselves
    publisher.flush();
    EXPECT_EQ(drain(), 1);  // the last 52
    publisher.flush();      // nothing queued: nothing sent
    EXPECT_EQ(drain(), 0);
    EXPECT_EQ(book.messages(), 253u);
    EXPECT_FALSE(book.stale());
    EXPECT_EQ(publisher.packets_sent(), 4u);
}

// Over real sockets: orders over TCP, feed over UDP, in both server modes.
class FeedOverSockets : public ::testing::TestWithParam<bool> {};

TEST_P(FeedOverSockets, ListenerRebuildsTheServersBook) {
    feed::FeedReceiver receiver(0, 4 << 20);
    MatchingEngine engine;
    ServerOptions options;
    options.busy_poll = true;
    options.engine_thread = GetParam();
    options.feed_port = receiver.port();
    TcpServer server(0, options);
    std::thread server_thread([&] { server.serve_one_client(engine); });

    BookBuilder book;
    std::uint8_t packet[2048];
    auto drain = [&] {
        while (std::size_t size = receiver.try_receive(packet, sizeof(packet))) book.apply(packet, size);
    };
    {
        TcpClient client("127.0.0.1", server.port(), true);
        for (OrderId id = 1; id <= 2000; ++id) {
            Side side = id % 2 == 0 ? Side::Buy : Side::Sell;
            Price price = 100 + static_cast<Price>(id % 7) - 3;
            Event request = id % 5 == 0 ? cancel(id - 3) : limit(id, side, price, 1 + id % 4);
            client.send(request);
            // On loopback, sendto() puts the packet in our socket buffer
            // before the server writes the response, so it is here already.
            drain();
        }
    }
    server_thread.join();
    drain();

    EXPECT_EQ(server.feed()->packets_dropped(), 0u);
    EXPECT_EQ(book.packets(), server.feed()->packets_sent());
    EXPECT_FALSE(book.stale());
    EXPECT_GT(book.trades(), 0u);
    EXPECT_EQ(book.depth(Side::Buy, 100), engine.book().depth(Side::Buy, 100));
    EXPECT_EQ(book.depth(Side::Sell, 100), engine.book().depth(Side::Sell, 100));
}

INSTANTIATE_TEST_SUITE_P(Feed, FeedOverSockets, ::testing::Values(false, true));

}  // namespace
}  // namespace exchange
