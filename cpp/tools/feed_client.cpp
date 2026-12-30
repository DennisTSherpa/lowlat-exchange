// Listens to the exchange's market-data feed and rebuilds the order book
// from it (see market_data.hpp).
//
//   ./feed_client [--buffer BYTES] [--idle-ms MS] [port]
//
// Start it before the load client:
//   ./exchange_server --busy-poll --feed 9100 9000
//   ./feed_client 9100                 (another terminal)
//   ./load_client --busy-poll 9000 100000
//
// It busy-polls the UDP socket and stops once packets have stopped arriving
// for --idle-ms (default 1000), then prints what it received, how many
// messages it missed (sequence-number gaps) and the top of its rebuilt book.
// --buffer asks the kernel for a bigger receive buffer, so fewer packets are
// dropped when the listener falls behind.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <vector>

#include "exchange/market_data.hpp"

using namespace exchange;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    int buffer_bytes = 0;
    long idle_ms = 1000;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--buffer" && i + 1 < argc) buffer_bytes = std::atoi(argv[++i]);
        else if (arg == "--idle-ms" && i + 1 < argc) idle_ms = std::atol(argv[++i]);
        else args.emplace_back(arg);
    }
    auto port = static_cast<std::uint16_t>(args.size() > 0 ? std::atoi(args[0].c_str()) : 9100);

    try {
        feed::FeedReceiver receiver(port, buffer_bytes);
        feed::BookBuilder book;
        std::printf("listening for market data on udp 127.0.0.1:%u\n", receiver.port());
        std::fflush(stdout);

        std::uint8_t packet[2048];
        std::uint64_t bad = 0;
        bool started = false;
        auto last = Clock::now();
        while (!started || Clock::now() - last < std::chrono::milliseconds(idle_ms)) {
            std::size_t size = receiver.try_receive(packet, sizeof(packet));
            if (size == 0) continue;  // busy-poll
            started = true;
            last = Clock::now();
            if (!book.apply(packet, size)) ++bad;
        }

        std::printf("packets: %llu  messages: %llu  bad packets: %llu\n",
                    static_cast<unsigned long long>(book.packets()),
                    static_cast<unsigned long long>(book.messages()),
                    static_cast<unsigned long long>(bad));
        std::printf("gaps: %llu  missed messages: %llu  (book %s)\n",
                    static_cast<unsigned long long>(book.gaps()),
                    static_cast<unsigned long long>(book.missed_messages()),
                    book.stale() ? "may be stale" : "complete");
        std::printf("trades: %llu  traded quantity: %llu\n",
                    static_cast<unsigned long long>(book.trades()),
                    static_cast<unsigned long long>(book.traded_quantity()));
        auto bids = book.depth(Side::Buy, 5);
        auto asks = book.depth(Side::Sell, 5);
        std::printf("top of rebuilt book (bid qty @ price | ask price @ qty):\n");
        for (std::size_t i = 0; i < 5; ++i) {
            if (i < bids.size()) std::printf("  %8u @ %-8lld", bids[i].second, static_cast<long long>(bids[i].first));
            else std::printf("  %19s", "");
            if (i < asks.size()) std::printf(" | %-8lld @ %u", static_cast<long long>(asks[i].first), asks[i].second);
            std::printf("\n");
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
    return 0;
}
