// OutboundSink specification. This is the fill-delivery abstraction: keyed
// by order id rather than by session, so a SymbolEngineActor never needs to
// know who's listening -- only a future symbol-level fan-out would need to
// change, not this calling convention.

#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

using namespace exchange;
using namespace exchange::server;

namespace {

// A DeliverFn that records every event it receives, guarded by its own mutex
// (delivery can be called from any actor thread).
class RecordingDeliverer {
public:
    void operator()(OutboundEvent event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }

    std::vector<OutboundEvent> events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<OutboundEvent> events_;
};

}  // namespace

TEST_CASE("01 publish_for_order delivers only to the registered owner", "[outbound-sink]") {
    RecordingOutboundSink sink;
    RecordingDeliverer session1;
    RecordingDeliverer session2;
    sink.connect_session(1, std::ref(session1));
    sink.connect_session(2, std::ref(session2));

    sink.register_order_owner(100, 1);
    sink.publish_for_order(100, OutboundAck{100});

    REQUIRE(session1.events().size() == 1);
    REQUIRE(std::get<OutboundAck>(session1.events()[0]).order_id == 100);
    REQUIRE(session2.events().empty());
}

TEST_CASE("02 publish for an unregistered order id is dropped, not a crash", "[outbound-sink]") {
    RecordingOutboundSink sink;
    RecordingDeliverer session1;
    sink.connect_session(1, std::ref(session1));

    // No register_order_owner call for order 999 -- publish should no-op.
    sink.publish_for_order(999, OutboundAck{999});

    REQUIRE(session1.events().empty());
}

TEST_CASE("03 forget_order stops further delivery for that order", "[outbound-sink]") {
    RecordingOutboundSink sink;
    RecordingDeliverer session1;
    sink.connect_session(1, std::ref(session1));
    sink.register_order_owner(100, 1);

    sink.forget_order(100);
    sink.publish_for_order(100, OutboundFill{100, 200, 10025, 5});

    REQUIRE(session1.events().empty());
}

TEST_CASE("04 disconnect_session stops delivery even if the order is still registered", "[outbound-sink]") {
    RecordingOutboundSink sink;
    RecordingDeliverer session1;
    sink.connect_session(1, std::ref(session1));
    sink.register_order_owner(100, 1);

    sink.disconnect_session(1);
    sink.publish_for_order(100, OutboundAck{100});

    REQUIRE(session1.events().empty());
}

TEST_CASE("05 concurrent publish_for_order calls to different sessions never cross-deliver", "[outbound-sink]") {
    constexpr int kSessions = 8;
    constexpr int kEventsPerSession = 200;

    RecordingOutboundSink sink;
    std::vector<RecordingDeliverer> deliverers(kSessions);
    for (int s = 0; s < kSessions; ++s) {
        auto session_id = static_cast<SessionId>(s);
        sink.connect_session(session_id, std::ref(deliverers[static_cast<std::size_t>(s)]));
        for (int e = 0; e < kEventsPerSession; ++e) {
            auto order_id = static_cast<OrderId>(s * kEventsPerSession + e + 1);
            sink.register_order_owner(order_id, session_id);
        }
    }

    std::vector<std::thread> threads;
    for (int s = 0; s < kSessions; ++s) {
        threads.emplace_back([&, s] {
            for (int e = 0; e < kEventsPerSession; ++e) {
                auto order_id = static_cast<OrderId>(s * kEventsPerSession + e + 1);
                sink.publish_for_order(order_id, OutboundAck{order_id});
            }
        });
    }
    for (auto& t : threads) t.join();

    for (int s = 0; s < kSessions; ++s) {
        auto events = deliverers[static_cast<std::size_t>(s)].events();
        REQUIRE(events.size() == static_cast<std::size_t>(kEventsPerSession));
        for (auto& event : events) {
            auto order_id = std::get<OutboundAck>(event).order_id;
            REQUIRE(static_cast<int>(order_id - 1) / kEventsPerSession == s);
        }
    }
}
