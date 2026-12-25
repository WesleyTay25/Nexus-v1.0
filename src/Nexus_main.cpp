// Demo: sends a few orders through the engine and prints every event that comes back

#include <cstdio>

#include "core/types.h"
#include "matching/event_text.h"
#include "matching/matching_engine.h"

using namespace Nexus;
using core::Side;
using matching::RequestAction;

int main(){
    const core::Symbol nvda = core::make_symbol("NVDA");

    // small capacities, the defaults reserve about 310 MB per book
    matching::MatchingEngine<1'000, 100, 1'000, 100> engine;
    engine.prepare_symbol({&nvda, 1}); // a span of one symbol

    const auto send = [&](const char *label, matching::InboundOrder order) {
        order.symbol = nvda;
        std::printf("%s\n", label);
        // process_order returns a view that the next call overwrites, so we print before sending another order
        for (const matching::Event &event : engine.process_order(order)) {
            std::printf("    %s\n", matching::to_string(event).c_str());
        }
    };

    // prices are scaled by PRICE_SCALE (10'000), so 150.25 is 1'502'500
    send("Sell 150 @ 150.25", {.order_id = 1, .side = Side::SELL, .price = 1'502'500, .quantity = 150});
    send("Sell 200 @ 150.30", {.order_id = 2, .side = Side::SELL, .price = 1'503'000, .quantity = 200});
    send("Buy 400 @ 150.30 (fills 350, rests 50)", {.order_id = 3, .side = Side::BUY, .price = 1'503'000, .quantity = 400});
    send("Reduce #3 to 20", {.action = RequestAction::MODIFY, .order_id = 3, .price = 1'503'000, .quantity = 20});
    send("Cancel #3", {.action = RequestAction::CANCEL, .order_id = 3});
    send("Cancel #3 again (rejected, no longer active)", {.action = RequestAction::CANCEL, .order_id = 3});
}
