#include "exchange/tcp.hpp"

#include "exchange/cpu.hpp"

#include <gtest/gtest.h>

#include <thread>
#include <utility>
#include <vector>

namespace exchange {
namespace {

Event limit(OrderId id, Side side, Price price, Quantity qty) {
    return {EventType::AddLimit, Order{id, side, price, qty}};
}
Event cancel(OrderId id) { return {EventType::Cancel, Order{id, Side::Buy, 0, 0}}; }

TEST(Wire, RequestRoundTrip) {
    Event event = limit(123456789, Side::Sell, -42, 7);
    EXPECT_EQ(wire::decode_request(wire::encode(event)), event);
}

TEST(Wire, ResponseRoundTrip) {
    wire::Response response{wire::Status::Rejected, 99, 1000, 3};
    EXPECT_EQ(wire::decode_response(wire::encode(response)), response);
}

TEST(HandleRequest, ReportsFillsAndRejections) {
    MatchingEngine engine;
    auto r1 = handle_request(engine, limit(1, Side::Sell, 100, 5));
    EXPECT_EQ(r1, (wire::Response{wire::Status::Accepted, 1, 0, 0}));

    auto r2 = handle_request(engine, limit(2, Side::Buy, 100, 8));
    EXPECT_EQ(r2, (wire::Response{wire::Status::Accepted, 2, 5, 1}));

    // Order 2 has 3 left resting; a second order with the same id is rejected.
    auto r3 = handle_request(engine, limit(2, Side::Buy, 99, 1));
    EXPECT_EQ(r3.status, wire::Status::Rejected);

    EXPECT_EQ(handle_request(engine, cancel(2)).status, wire::Status::Accepted);
    EXPECT_EQ(handle_request(engine, cancel(2)).status, wire::Status::Rejected);
    EXPECT_EQ(handle_request(engine, limit(3, Side::Buy, 99, 0)).status, wire::Status::Rejected);
}

TEST(HandleRequest, RejectsGarbageWithoutTouchingTheBook) {
    MatchingEngine engine;
    Event bad = limit(1, Side::Buy, 100, 5);
    bad.type = static_cast<EventType>(77);
    EXPECT_EQ(handle_request(engine, bad).status, wire::Status::Rejected);

    bad = limit(2, Side::Buy, 100, 5);
    bad.order.side = static_cast<Side>(9);
    EXPECT_EQ(handle_request(engine, bad).status, wire::Status::Rejected);
    EXPECT_EQ(engine.book().order_count(), 0u);
}

// A real server on a real socket (localhost, port chosen by the OS).
// Runs once per mode: (server busy-polls?, client busy-polls?).
class TcpModes : public ::testing::TestWithParam<std::pair<bool, bool>> {};

TEST_P(TcpModes, ClientAndServerTalkOverLoopback) {
    auto [server_busy_poll, client_busy_poll] = GetParam();
    MatchingEngine engine;
    TcpServer server(0, server_busy_poll);
    std::thread server_thread([&] { server.serve_one_client(engine); });

    {
        TcpClient client("127.0.0.1", server.port(), client_busy_poll);
        EXPECT_EQ(client.send(limit(1, Side::Sell, 100, 5)).status, wire::Status::Accepted);
        EXPECT_EQ(client.send(limit(2, Side::Sell, 101, 5)).status, wire::Status::Accepted);
        auto fill = client.send(limit(3, Side::Buy, 101, 7));
        EXPECT_EQ(fill, (wire::Response{wire::Status::Accepted, 3, 7, 2}));
        EXPECT_EQ(client.send(cancel(42)).status, wire::Status::Rejected);
    }  // client disconnects here, so serve_one_client returns

    server_thread.join();
    EXPECT_EQ(engine.book().best_ask(), 101);
    EXPECT_EQ(engine.book().volume_at(Side::Sell, 101), 3u);
}

INSTANTIATE_TEST_SUITE_P(Tcp, TcpModes,
                         ::testing::Values(std::pair{false, false}, std::pair{true, true},
                                           std::pair{true, false}, std::pair{false, true}));

// Many requests in a row with both sides busy-polling: every response must
// match what the engine gives when called directly, with no network.
TEST(Tcp, BusyPollMatchesDirectCalls) {
    MatchingEngine served;
    MatchingEngine direct;
    TcpServer server(0, true);
    std::size_t handled = 0;
    std::thread server_thread([&] { handled = server.serve_one_client(served); });

    {
        TcpClient client("127.0.0.1", server.port(), true);
        for (OrderId id = 1; id <= 2000; ++id) {
            Side side = id % 2 == 0 ? Side::Buy : Side::Sell;
            Price price = 100 + static_cast<Price>(id % 7) - 3;
            Event request = id % 5 == 0 ? cancel(id - 3) : limit(id, side, price, 1 + id % 4);
            ASSERT_EQ(client.send(request), handle_request(direct, request)) << "request " << id;
        }
    }

    server_thread.join();
    EXPECT_EQ(handled, 2000u);
    EXPECT_EQ(served.book().order_count(), direct.book().order_count());
}

// Engine on its own thread, fed through the lock-free queues: same answers
// as calling the engine directly, one request at a time.
TEST(Tcp, EngineThreadMatchesDirectCalls) {
    MatchingEngine served;
    MatchingEngine direct;
    ServerOptions options;
    options.engine_thread = true;
    TcpServer server(0, options);
    std::size_t handled = 0;
    std::thread server_thread([&] { handled = server.serve_one_client(served); });

    {
        TcpClient client("127.0.0.1", server.port(), true);
        for (OrderId id = 1; id <= 2000; ++id) {
            Side side = id % 2 == 0 ? Side::Buy : Side::Sell;
            Price price = 100 + static_cast<Price>(id % 7) - 3;
            Event request = id % 5 == 0 ? cancel(id - 3) : limit(id, side, price, 1 + id % 4);
            ASSERT_EQ(client.send(request), handle_request(direct, request)) << "request " << id;
        }
    }

    server_thread.join();
    EXPECT_EQ(handled, 2000u);
    EXPECT_EQ(served.book().order_count(), direct.book().order_count());
    EXPECT_EQ(served.book().best_bid(), direct.book().best_bid());
    EXPECT_EQ(served.book().best_ask(), direct.book().best_ask());
}

// Pipelined: the client sends batches of requests (more than the queue holds,
// so the queues fill up and wrap around) before reading any responses. They
// must come back complete and in order. Also serves two clients in a row.
TEST(Tcp, EngineThreadPipelinedBatches) {
    MatchingEngine served;
    MatchingEngine direct;
    ServerOptions options;
    options.engine_thread = true;
    TcpServer server(0, options);
    std::size_t handled_first = 0, handled_second = 0;
    std::thread server_thread([&] {
        handled_first = server.serve_one_client(served);
        handled_second = server.serve_one_client(served);
    });

    OrderId next_id = 1;
    for (int connection = 0; connection < 2; ++connection) {
        TcpClient client("127.0.0.1", server.port(), true);
        for (int batch = 0; batch < 5; ++batch) {
            std::vector<Event> sent;
            std::vector<wire::Response> expected;
            for (int i = 0; i < 1500; ++i, ++next_id) {
                OrderId id = next_id;
                Side side = id % 2 == 0 ? Side::Buy : Side::Sell;
                Price price = 100 + static_cast<Price>(id % 9) - 4;
                Event request = id % 4 == 0 ? cancel(id - 2) : limit(id, side, price, 1 + id % 3);
                expected.push_back(handle_request(direct, request));
                sent.push_back(request);
            }
            // First connection: one write per request. Second: one write per batch.
            std::vector<wire::Response> got(sent.size());
            if (connection == 0) {
                for (const Event& request : sent) client.send_only(request);
                for (auto& response : got) response = client.receive();
            } else {
                client.send_batch(sent.data(), sent.size());
                client.receive_batch(got.data(), got.size());
            }
            for (std::size_t i = 0; i < expected.size(); ++i) {
                ASSERT_EQ(got[i], expected[i]) << "batch " << batch << " response " << i;
            }
        }
    }

    server_thread.join();
    EXPECT_EQ(handled_first, 7500u);
    EXPECT_EQ(handled_second, 7500u);
    EXPECT_EQ(served.book().order_count(), direct.book().order_count());
}

// Runs on its own thread: a pinned thread stays pinned, and threads it
// starts inherit the pin, so pinning the test runner's main thread would
// squeeze every later test onto one core.
TEST(Cpu, PinThisThread) {
    std::thread([] {
        EXPECT_TRUE(pin_this_thread(-1));  // "don't pin" always works
        EXPECT_TRUE(pin_this_thread(0));   // every machine has core 0
        EXPECT_FALSE(pin_this_thread(100000));
    }).join();
}

}  // namespace
}  // namespace exchange
