// Sends the benchmark workload to a running exchange_server, one request
// at a time, and measures the round trip of each: from just before the
// request is written to the socket until its response has been read.
//
//   ./load_client [--busy-poll] [--pin CORE] [--window N] [port] [number_of_requests]
//
// --busy-poll makes the client spin while it waits for each response
// instead of sleeping in read(). Start the server with --busy-poll too to
// remove the sleep/wake-up cost on both sides. --pin runs the client on one
// core (pick one the server doesn't use).
//
// --window N (N > 1) measures throughput instead of latency: the client sends
// N requests in one write(), then reads their N responses, and repeats
// ("pipelining"). It prints requests per second for the whole run.
//
// This is end-to-end latency: client socket write, kernel loopback, server
// read, matching, server write, client read.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <vector>

#include "../bench/workload.hpp"
#include "exchange/cpu.hpp"
#include "exchange/tcp.hpp"

using namespace exchange;
using Clock = std::chrono::steady_clock;

namespace {

long long percentile(const std::vector<long long>& sorted, double p) {
    return sorted[static_cast<std::size_t>(p / 100.0 * double(sorted.size() - 1))];
}

}  // namespace

int main(int argc, char** argv) {
    bool busy_poll = false;
    int core = -1;
    std::size_t window = 1;
    std::vector<std::string> args;  // the positional arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--busy-poll") busy_poll = true;
        else if (arg == "--pin" && i + 1 < argc) core = std::atoi(argv[++i]);
        else if (arg == "--window" && i + 1 < argc) window = std::strtoull(argv[++i], nullptr, 10);
        else args.emplace_back(arg);
    }
    if (!pin_this_thread(core)) std::fprintf(stderr, "warning: could not pin to core %d\n", core);
    auto port = static_cast<std::uint16_t>(args.size() > 0 ? std::atoi(args[0].c_str()) : 9000);
    std::size_t count = args.size() > 1 ? std::strtoull(args[1].c_str(), nullptr, 10) : 100'000;

    try {
        TcpClient client("127.0.0.1", port, busy_poll);

        if (window > 1) {
            std::vector<Event> requests;
            for (const auto& action : bench::make_workload(count))
                requests.push_back({action.is_cancel ? EventType::Cancel : EventType::AddLimit, action.order});
            std::vector<wire::Response> responses(window);
            std::size_t accepted = 0;
            auto start = Clock::now();
            for (std::size_t first = 0; first < requests.size(); first += window) {
                std::size_t n = std::min(window, requests.size() - first);
                client.send_batch(&requests[first], n);
                client.receive_batch(responses.data(), n);
                for (std::size_t i = 0; i < n; ++i) accepted += responses[i].status == wire::Status::Accepted;
            }
            double seconds = std::chrono::duration<double>(Clock::now() - start).count();
            std::printf("client mode: %s, window %zu\n", busy_poll ? "busy-poll" : "blocking", window);
            std::printf("requests: %zu  accepted: %zu\n", requests.size(), accepted);
            std::printf("throughput: %.2f million requests/s\n", double(requests.size()) / seconds / 1e6);
            return 0;
        }

        std::vector<long long> nanos;
        nanos.reserve(count);
        std::size_t accepted = 0;
        std::size_t trades = 0;

        for (const auto& action : bench::make_workload(count)) {
            Event request{action.is_cancel ? EventType::Cancel : EventType::AddLimit, action.order};

            auto start = Clock::now();
            wire::Response response = client.send(request);
            auto end = Clock::now();

            nanos.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
            accepted += response.status == wire::Status::Accepted;
            trades += response.trade_count;
        }

        std::sort(nanos.begin(), nanos.end());
        std::printf("client mode: %s\n", busy_poll ? "busy-poll" : "blocking");
        std::printf("requests: %zu  accepted: %zu  trades: %zu\n\n", nanos.size(), accepted, trades);
        std::printf("| p50 | p90 | p99 | p99.9 | max |\n");
        std::printf("|-----|-----|-----|-------|-----|\n");
        std::printf("| %.1f us | %.1f us | %.1f us | %.1f us | %.1f us |\n",
                    percentile(nanos, 50) / 1000.0, percentile(nanos, 90) / 1000.0,
                    percentile(nanos, 99) / 1000.0, percentile(nanos, 99.9) / 1000.0,
                    nanos.back() / 1000.0);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
    return 0;
}
