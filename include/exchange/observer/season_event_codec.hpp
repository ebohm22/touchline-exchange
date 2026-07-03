#pragma once

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "exchange/observer/season_event.hpp"

// The SeasonEvent wire/disk codec: one JSON object per event, one event per
// line on disk (JSON-lines, plan 5.2). The SAME object shape is used by the
// observer WebSocket feed and the recording file, so the dashboard has exactly
// one parser for live and replay input. Only fields the event kind carries are
// emitted; nlohmann's ordered dump makes serialization deterministic, which is
// what lets a same-seed season reproduce its recording byte for byte.
namespace exchange::observer {

nlohmann::json to_json(const SeasonEvent& event);
std::string to_jsonl_line(const SeasonEvent& event);  // to_json(...).dump(), no newline

// Strict parses: nullopt on malformed JSON, an unknown "type", or a field of
// the wrong JSON type -- a corrupt recording should fail loudly, not render a
// subtly wrong season.
std::optional<SeasonEvent> season_event_from_json(const nlohmann::json& j);
std::optional<SeasonEvent> parse_jsonl_line(std::string_view line);

// Whole-file helpers. read_season_events_jsonl skips blank lines and returns
// nullopt if ANY non-blank line fails to parse.
std::optional<std::vector<SeasonEvent>> read_season_events_jsonl(std::istream& in);
void write_season_events_jsonl(std::ostream& out, const std::vector<SeasonEvent>& events);

}  // namespace exchange::observer
