#include "exchange/observer/season_recording.hpp"

#include <algorithm>
#include <utility>

#include "exchange/observer/season_event_codec.hpp"

namespace exchange::observer {

SeasonRecording::SeasonRecording(std::vector<SeasonEvent> events) : events_(std::move(events)) {}

SeasonRecording::~SeasonRecording() { close_jsonl_sink(); }

std::uint64_t SeasonRecording::append(SeasonEvent event) {
    std::uint64_t sequence = 0;
    std::vector<Listener> to_notify;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sequence = events_.size() + 1;
        event.sequence = sequence;
        if (sink_.is_open()) {
            sink_ << to_jsonl_line(event) << '\n';
            sink_.flush();
        }
        events_.push_back(std::move(event));
        to_notify.reserve(listeners_.size());
        for (const auto& [id, listener] : listeners_) to_notify.push_back(listener);
    }
    // Outside the lock: a listener that (indirectly) triggers a concurrent
    // read of the recording must not deadlock against this append.
    for (const auto& listener : to_notify) listener(sequence);
    return sequence;
}

std::uint64_t SeasonRecording::latest_sequence() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_.size();
}

std::size_t SeasonRecording::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return events_.size();
}

std::vector<SeasonEvent> SeasonRecording::events_from(std::uint64_t first_sequence,
                                                      std::size_t max_count) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SeasonEvent> out;
    if (first_sequence == 0) first_sequence = 1;
    if (first_sequence > events_.size() || max_count == 0) return out;
    const std::size_t begin = static_cast<std::size_t>(first_sequence - 1);
    const std::size_t end = std::min(events_.size(), begin + max_count);
    out.assign(events_.begin() + static_cast<std::ptrdiff_t>(begin),
               events_.begin() + static_cast<std::ptrdiff_t>(end));
    return out;
}

void SeasonRecording::visit_up_to(std::uint64_t up_to_sequence,
                                  const std::function<void(const SeasonEvent&)>& fn) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t count = std::min<std::uint64_t>(up_to_sequence, events_.size());
    for (std::size_t i = 0; i < count; ++i) fn(events_[i]);
}

SeasonRecording::ListenerId SeasonRecording::add_listener(Listener listener) {
    std::lock_guard<std::mutex> lock(mutex_);
    const ListenerId id = next_listener_id_++;
    listeners_[id] = std::move(listener);
    return id;
}

void SeasonRecording::remove_listener(ListenerId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners_.erase(id);
}

bool SeasonRecording::open_jsonl_sink(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sink_.is_open()) sink_.close();
    sink_.open(path, std::ios::out | std::ios::trunc);
    if (!sink_.is_open()) return false;
    // A sink opened mid-recording still writes a complete file: everything
    // already appended goes out first, then append() keeps it current.
    for (const SeasonEvent& event : events_) sink_ << to_jsonl_line(event) << '\n';
    sink_.flush();
    return true;
}

void SeasonRecording::close_jsonl_sink() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sink_.is_open()) {
        sink_.flush();
        sink_.close();
    }
}

}  // namespace exchange::observer
