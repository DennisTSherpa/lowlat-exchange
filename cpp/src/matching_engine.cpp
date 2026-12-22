#include "exchange/matching_engine.hpp"

namespace exchange {

void MatchingEngine::process(const Event& event, std::vector<Trade>& trades) {
    if (log_ != nullptr) {
        log_->append(event);
    }

    switch (event.type) {
        case EventType::AddLimit:
            book_.add_limit(event.order, trades);
            break;
        case EventType::AddMarket:
            book_.add_market(event.order, trades);
            break;
        case EventType::Cancel:
            book_.cancel(event.order.id);
            break;
    }
}

std::vector<Trade> replay(const std::string& log_path, MatchingEngine& engine) {
    std::vector<Trade> all_trades;
    for (const Event& event : read_event_log(log_path)) {
        engine.process(event, all_trades);  // appends
    }
    return all_trades;
}

}  // namespace exchange
