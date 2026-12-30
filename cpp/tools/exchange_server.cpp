// Runs the matching engine behind a TCP socket on 127.0.0.1.
//
//   ./exchange_server [--busy-poll] [--engine-thread]
//                     [--pin-network CORE] [--pin-engine CORE] [--feed UDP_PORT]
//                     [port] [log_file]
//
// Serves one client at a time, forever. If a log file is given, every
// request is recorded so the session can be replayed with replay_session.
// --busy-poll      spin on the socket instead of sleeping in read() (see tcp.hpp)
// --engine-thread  run the engine on its own thread, fed by a lock-free queue
//                  (always busy-polls the socket)
// --pin-network N  pin the thread that serves the socket to core N
// --pin-engine N   pin the engine thread to core N
// --feed P         publish market data (book changes and trades) as UDP
//                  packets to 127.0.0.1:P; watch it with feed_client P

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "exchange/tcp.hpp"

using namespace exchange;

int main(int argc, char** argv) {
    ServerOptions options;
    std::vector<std::string> args;  // the positional arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--busy-poll") options.busy_poll = true;
        else if (arg == "--engine-thread") options.engine_thread = true;
        else if (arg == "--pin-network" && i + 1 < argc) options.network_core = std::atoi(argv[++i]);
        else if (arg == "--pin-engine" && i + 1 < argc) options.engine_core = std::atoi(argv[++i]);
        else if (arg == "--feed" && i + 1 < argc) options.feed_port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
        else args.emplace_back(arg);
    }
    auto port = static_cast<std::uint16_t>(args.size() > 0 ? std::atoi(args[0].c_str()) : 9000);

    try {
        std::unique_ptr<EventLogWriter> log;
        if (args.size() > 1) log = std::make_unique<EventLogWriter>(args[1]);

        MatchingEngine engine(log.get());
        TcpServer server(port, options);
        std::printf("listening on 127.0.0.1:%u (%s)\n", server.port(),
                    options.engine_thread ? "engine thread + lock-free queues, busy-poll"
                    : options.busy_poll   ? "busy-poll"
                                          : "blocking");
        if (options.feed_port != 0) std::printf("market data feed: udp 127.0.0.1:%u\n", options.feed_port);
        std::fflush(stdout);

        while (true) {
            std::size_t handled = server.serve_one_client(engine);
            if (log) log->flush();
            std::printf("client disconnected after %zu requests; resting orders: %zu\n", handled,
                        engine.book().order_count());
            if (const auto* feed = server.feed()) {
                std::printf("feed packets sent: %llu  dropped: %llu\n",
                            static_cast<unsigned long long>(feed->packets_sent()),
                            static_cast<unsigned long long>(feed->packets_dropped()));
            }
            std::fflush(stdout);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
