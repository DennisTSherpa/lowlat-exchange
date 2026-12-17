// Runs the matching engine behind a TCP socket on 127.0.0.1.
//
//   ./exchange_server [--busy-poll] [port] [log_file]
//
// Serves one client at a time, forever. If a log file is given, every
// request is recorded so the session can be replayed with replay_session.
// --busy-poll spins on the socket instead of sleeping in read() (see tcp.hpp).

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "exchange/tcp.hpp"

using namespace exchange;

int main(int argc, char** argv) {
    bool busy_poll = false;
    std::vector<std::string> args;  // the positional arguments
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--busy-poll") busy_poll = true;
        else args.emplace_back(argv[i]);
    }
    auto port = static_cast<std::uint16_t>(args.size() > 0 ? std::atoi(args[0].c_str()) : 9000);

    try {
        std::unique_ptr<EventLogWriter> log;
        if (args.size() > 1) log = std::make_unique<EventLogWriter>(args[1]);

        MatchingEngine engine(log.get());
        TcpServer server(port, busy_poll);
        std::printf("listening on 127.0.0.1:%u (%s)\n", server.port(),
                    busy_poll ? "busy-poll" : "blocking");
        std::fflush(stdout);

        while (true) {
            std::size_t handled = server.serve_one_client(engine);
            if (log) log->flush();
            std::printf("client disconnected after %zu requests; resting orders: %zu\n", handled,
                        engine.book().order_count());
            std::fflush(stdout);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
