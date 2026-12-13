#pragma once

// A chat can hold turns in both wire formats: a turn the app starts before the
// person's first message, such as the reply to an opened file, runs before the
// chat has a model of its own (on a JusPrin account, on the Expert alias), and
// the person may then pick a model served in another format. A record item keeps the
// provider's own output, so a codec reading another format's turn converts it
// here. The same input always gives the same bytes, so a later request repeats
// an earlier one's and the provider's cache still hits.

#include "ProjectStateDocument.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r::GUI::JusPrin::Agent {

// One assistant turn's output as `to` reads it: its words and its tool calls.
// Thinking and reasoning are left out, as each provider's are signed for itself.
nlohmann::json assistant_output_as(const nlohmann::json& output, const std::string& from, const std::string& to);

// A tool call's id as Anthropic accepts it. An id of its own is unchanged.
std::string anthropic_tool_id(const std::string& id);

// A chat's earlier turns as the next request sends them. A reply is kept as
// it arrives, so a turn that ended (stopped, failed, the app closed) before
// the app sent back its reply's results leaves calls without one, and the
// provider refuses a call without its result. Each such call gets a failed
// result saying the turn ended, right after its reply. A server tool call
// with no result anywhere is left out: Anthropic runs a web search asked for
// beside an app call only once the app's results come back, so a search
// whose turn ended first never ran, and Anthropic refuses a search without
// its result. The same items always give the same output, so later requests
// repeat it. `format` is the record's own, for replies that name none.
std::vector<RecordItem> with_ended_turns_closed(std::vector<RecordItem> items, const std::string& format);

// Whether a reply block is a summary Anthropic wrote of the chat before it: a
// compaction block with words. One that came back empty summarises nothing.
bool holds_summary(const nlohmann::json& block);

// The newest reply that holds a summary, or 0 when none does. The Messages API
// starts reading a chat at that summary (Anthropic's threshold compaction
// ignores everything before it, earlier blocks of the same reply included).
// `format` is the record's own, for replies that name none.
std::size_t summary_start(const std::vector<RecordItem>& items, const std::string& format);

} // namespace Slic3r::GUI::JusPrin::Agent
