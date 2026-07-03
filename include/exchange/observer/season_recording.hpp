#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "exchange/observer/season_event.hpp"

// The Season Recording (plan 2.1): the single, ordered, append-only event log
// that IS the season's source of truth for the observer dashboard. Everything
// the dashboard shows is a projection over this log up to some sequence
// number; nothing else is stored (plan 3.2).
//
// Concurrency model: appends come from one producer (the season harness's
// orchestrator thread -- which is what makes the sequence assignment
// deterministic per seed), while observer connections read slices and register
// listeners from their own io threads. One mutex guards everything; listener
// callbacks are invoked OUTSIDE the lock (same discipline as
// MarketDataPublisher::publish) and must be cheap and non-blocking -- the
// observer connection's listener just posts a wake-up to its strand.
namespace exchange::observer {

class SeasonRecording {
public:
    SeasonRecording() = default;
    // Rehydrate a completed recording (e.g. a loaded JSONL file). Events are
    // taken as-is, sequences included; append() would continue after them.
    explicit SeasonRecording(std::vector<SeasonEvent> events);
    ~SeasonRecording();

    SeasonRecording(const SeasonRecording&) = delete;
    SeasonRecording& operator=(const SeasonRecording&) = delete;

    // Stamps the next sequence number (1-based, contiguous) onto the event,
    // appends it, writes it through to the JSONL sink if one is open, then
    // notifies listeners. Returns the assigned sequence.
    std::uint64_t append(SeasonEvent event);

    std::uint64_t latest_sequence() const;
    std::size_t size() const;

    // Copy of events with sequence in [first_sequence, first_sequence + max_count).
    // The catch-up read used by observer connections: the recording itself is
    // the replay buffer, so a subscriber that joins late (or drains slowly)
    // just reads older slices -- no per-subscriber queue to overflow.
    std::vector<SeasonEvent> events_from(std::uint64_t first_sequence, std::size_t max_count) const;

    // Visit events with sequence <= up_to_sequence, in order, under the lock.
    // `fn` must be quick and must not call back into this recording.
    void visit_up_to(std::uint64_t up_to_sequence,
                     const std::function<void(const SeasonEvent&)>& fn) const;

    // Listeners are notified with the latest sequence after every append.
    using ListenerId = std::uint64_t;
    using Listener = std::function<void(std::uint64_t latest_sequence)>;
    ListenerId add_listener(Listener listener);
    void remove_listener(ListenerId id);

    // Write-through JSONL persistence (plan 5.2): one event per line, flushed
    // per append so a live `tail -f` (or a crash) never sees a torn line.
    // Returns false if the file cannot be opened (existing content truncated).
    bool open_jsonl_sink(const std::string& path);
    void close_jsonl_sink();

private:
    mutable std::mutex mutex_;
    std::vector<SeasonEvent> events_;
    std::map<ListenerId, Listener> listeners_;
    ListenerId next_listener_id_ = 1;
    std::ofstream sink_;
};

}  // namespace exchange::observer
