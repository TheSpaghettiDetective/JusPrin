#include "AnthropicCodec.hpp"
#include "RecordConversion.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <utility>

#include "libslic3r/format.hpp"

// Last: it defines the L marker.
#include "slic3r/GUI/JusPrin/Support/Translate.hpp"

namespace Slic3r::GUI::JusPrin::Agent {

namespace {

using nlohmann::json;

json ephemeral() { return json{{"type", "ephemeral"}}; }

json text_block(std::string text) { return json{{"type", "text"}, {"text", std::move(text)}}; }

json image_block(const std::string& mime, const std::string& base64)
{
    return json{{"type", "image"}, {"source", json{{"type", "base64"}, {"media_type", mime}, {"data", base64}}}};
}

// The objects-closed rule strict mode needs: every object closes its
// properties and requires all of them. The same rule the Responses codec
// applies, read here on the projected schema.
bool has_closed_required_objects(const json& schema)
{
    if (schema.value("type", json()) == "object") {
        if (schema.value("additionalProperties", json()) != false)
            return false;
        const auto properties = schema.value("properties", json::object());
        const auto required = schema.value("required", json::array());
        for (const auto& property : properties.items())
            if (std::find(required.begin(), required.end(), property.key()) == required.end() ||
                !has_closed_required_objects(property.value()))
                return false;
    }
    return !schema.contains("items") || has_closed_required_objects(schema["items"]);
}

void project(json& node)
{
    if (node.is_array()) {
        for (json& child : node)
            project(child);
        return;
    }
    if (!node.is_object())
        return;
    static const std::array<const char*, 10> kMoved{"minimum",   "maximum",  "exclusiveMinimum", "multipleOf",    "minLength",
                                                    "maxLength", "minItems", "maxItems",         "minProperties", "maxProperties"};
    std::string moved;
    for (const char* keyword : kMoved) {
        if (!node.contains(keyword))
            continue;
        // minItems of 0 or 1 is the one array constraint strict mode takes.
        if (std::string(keyword) == "minItems" && node[keyword].is_number_integer() && node[keyword].get<long long>() <= 1)
            continue;
        moved += (moved.empty() ? "" : ", ") + std::string(keyword) + " " + node[keyword].dump();
        node.erase(keyword);
    }
    if (!moved.empty()) {
        const std::string description = node.value("description", "");
        node["description"]           = description + (description.empty() ? "(" : " (") + moved + ")";
    }
    for (const char* child : {"properties", "$defs", "definitions"})
        if (node.contains(child) && node[child].is_object())
            for (auto& [key, value] : node[child].items())
                project(value);
    for (const char* child : {"items", "additionalProperties", "anyOf", "oneOf", "allOf", "not"})
        if (node.contains(child))
            project(node[child]);
}

json tools_json(const std::vector<OfferedTool>& tools)
{
    json items = json::array();
    for (const OfferedTool& tool : tools) {
        json schema = anthropic_strict_schema(tool.definition->input_schema);
        const bool strict = has_closed_required_objects(schema);
        items.push_back(json{{"name", tool.definition->name},
                             {"description", tool.description},
                             {"input_schema", std::move(schema)},
                             {"strict", strict}});
    }
    // Anthropic's web search, which the instructions tell the model to use
    // before it guesses. Direct calls only, so no code execution blocks or
    // containers come back to be replayed.
    items.push_back(json{{"type", "web_search_20250305"}, {"name", "web_search"}, {"max_uses", 5}});
    // Tools render first, so one breakpoint on the last caches them all.
    if (!items.empty())
        items.back()["cache_control"] = ephemeral();
    return items;
}

// One message of the request as it is built: a role and its blocks, or for
// role "system" its text and whether it clears at the next user message.
// Adjacent messages of one role are merged after.
struct Message
{
    std::string role;
    json        blocks{json::array()};
    std::string text; // system only
    bool        clears{false};
};

void push(std::vector<Message>& messages, std::string role, json blocks)
{
    if (blocks.empty())
        return;
    messages.push_back(Message{std::move(role), std::move(blocks), {}});
}

void push_system(std::vector<Message>& messages, std::string text, bool clears)
{
    if (!text.empty())
        messages.push_back(Message{"system", json::array(), std::move(text), clears});
}

// The API takes alternating roles, and mid-conversation system messages
// only right after a user message, as the last message or before an
// assistant one; a run of them is judged as one. Adjacent messages of one
// role become one, except system messages that clear and ones that stay;
// a run of system messages anywhere else becomes text blocks of the user
// message it then joins. What a message becomes depends only on its
// neighbours, which a later request keeps, so the history stays
// append-only.
std::vector<Message> normalized(std::vector<Message> messages)
{
    for (bool changed = true; changed;) {
        changed = false;
        std::vector<Message> merged;
        for (Message& message : messages) {
            if (!merged.empty() && merged.back().role == message.role && merged.back().clears == message.clears) {
                Message& last = merged.back();
                if (message.role == "system")
                    last.text += "\n\n" + message.text;
                else
                    last.blocks.insert(last.blocks.end(), message.blocks.begin(), message.blocks.end());
                changed = true;
                continue;
            }
            merged.push_back(std::move(message));
        }
        messages = std::move(merged);
        for (std::size_t start = 0; start < messages.size(); ++start) {
            if (messages[start].role != "system")
                continue;
            std::size_t end = start;
            while (end + 1 < messages.size() && messages[end + 1].role == "system")
                ++end;
            const bool after_user  = start > 0 && messages[start - 1].role == "user";
            const bool then_answer = end + 1 == messages.size() || messages[end + 1].role == "assistant";
            if (!after_user || !then_answer) {
                for (std::size_t i = start; i <= end; ++i) {
                    messages[i].role   = "user";
                    messages[i].blocks = json::array({text_block(messages[i].text)});
                    messages[i].text.clear();
                    messages[i].clears = false;
                }
                changed = true;
            }
            start = end;
        }
    }
    return messages;
}

json message_json(const Message& message)
{
    if (message.role == "system" && message.clears)
        return json{{"role", "system"}, {"content", message.text}, {"clear_at", "next_user_message"}};
    if (message.role == "system")
        return json{{"role", "system"}, {"content", message.text}};
    return json{{"role", message.role}, {"content", message.blocks}};
}

json part_block(const RecordPart& part)
{
    if (part.kind == RecordPart::Kind::Image)
        return image_block(part.mime, part.base64);
    if (part.kind == RecordPart::Kind::Pdf)
        return json{{"type", "document"}, {"source", json{{"type", "base64"}, {"media_type", "application/pdf"}, {"data", part.base64}}}};
    return text_block(part.text);
}

// A fired skill clears only where the provider can clear it; elsewhere it
// stays in place, as on Responses. A request that asks for summaries starts
// at the newest one, not at the reply that holds it: a search's result before
// the summary may answer a search in an earlier reply, and Anthropic refuses
// a result without its search. Any other request leaves the summaries out and
// sends the whole chat, which the record always holds. An empty summary is
// never sent: it holds nothing.
std::vector<Message> conversation(const TurnTranscript& transcript, bool clears, bool summarised)
{
    std::vector<Message> messages;
    const std::size_t start = summarised ? summary_start(transcript.items, kFormatAnthropic) : 0;
    for (std::size_t i = start; i < transcript.items.size(); ++i) {
        const RecordItem& item = transcript.items[i];
        switch (item.kind) {
        case RecordItem::Kind::User: {
            json blocks = json::array();
            for (const RecordPart& part : item.parts)
                blocks.push_back(part_block(part));
            push(messages, "user", std::move(blocks));
            break;
        }
        case RecordItem::Kind::Operator: push_system(messages, item.text, item.clears && clears); break;
        case RecordItem::Kind::Assistant:
            // The response's own content, thinking included, exactly as it came;
            // a turn another format holds, as this format reads it.
            if (json output = assistant_output_as(item.output, item.output_format.empty() ? kFormatAnthropic : item.output_format, kFormatAnthropic);
                !output.empty()) {
                json kept = json::array();
                for (json& block : output) {
                    const bool summary = summarised && holds_summary(block);
                    if (summary)
                        kept.clear();
                    if (summary || !block.is_object() || block.value("type", "") != "compaction")
                        kept.push_back(std::move(block));
                }
                push(messages, "assistant", std::move(kept));
            }
            break;
        case RecordItem::Kind::Results: {
            json results = json::array();
            for (const RecordResult& result : item.results) {
                json block{{"type", "tool_result"}, {"tool_use_id", anthropic_tool_id(result.call_id)}};
                json parts = json::array({text_block(result.output_json)});
                if (result.image)
                    parts.push_back(part_block(*result.image));
                block["content"] = std::move(parts);
                if (result.failed)
                    block["is_error"] = true;
                results.push_back(std::move(block));
            }
            push(messages, "user", std::move(results));
            break;
        }
        }
    }
    return messages;
}

// With JUSPRIN_TEST_WEB_SEARCH_LOG set, one line per response, to read what
// was searched. Holds no encrypted result content, only what was searched,
// found and cited.
void log_response(const std::string& model, const json& blocks, const json& first_usage, const json& last_usage, const std::string& stop_reason,
                  long long elapsed_ms)
{
    const char* path = std::getenv("JUSPRIN_TEST_WEB_SEARCH_LOG");
    if (path == nullptr)
        return;
    json summary = json::array();
    for (const json& block : blocks) {
        const std::string type = block.value("type", "");
        if (type == "web_search_tool_result" && block.contains("content") && block["content"].is_array()) {
            json results = json::array();
            for (const json& result : block["content"])
                results.push_back(json{{"url", result.value("url", "")}, {"title", result.value("title", "")}, {"page_age", result.value("page_age", json())}});
            summary.push_back(json{{"type", type}, {"results", std::move(results)}});
        } else if (type == "text") {
            summary.push_back(json{{"type", type}, {"text", block.value("text", "")}, {"citations", block.value("citations", json())}});
        } else if (type == "server_tool_use" || type == "tool_use") {
            summary.push_back(json{{"type", type}, {"name", block.value("name", "")}, {"input", block.value("input", json())}});
        } else if (type != "thinking" && type != "redacted_thinking") {
            summary.push_back(block);
        }
    }
    std::ofstream(path, std::ios::app) << json{{"model", model}, {"stop_reason", stop_reason}, {"elapsed_ms", elapsed_ms}, {"usage_start", first_usage}, {"usage_end", last_usage}, {"blocks", std::move(summary)}}.dump() << '\n';
}

std::uint64_t count(const json& usage, const char* field)
{
    return usage.contains(field) && usage[field].is_number_unsigned() ? usage[field].get<std::uint64_t>() : 0;
}

} // namespace

json anthropic_strict_schema(const json& schema)
{
    json projected = schema;
    project(projected);
    return projected;
}

ProviderRequest AnthropicCodec::build(const TurnTranscript& transcript, const ProviderProfile& profile, RequestKind kind) const
{
    const bool title = kind == RequestKind::ConversationTitle;
    // A title is asked of the person's first message alone: never summarised.
    const bool summarised = !title && profile.compact_trigger > 0;
    json       messages = json::array();
    std::vector<Message> built = normalized(conversation(transcript, clears_skills(profile), summarised));
    for (const Message& message : built)
        messages.push_back(message_json(message));
    // A breakpoint on the newest user content caches the turn so far for the
    // next request of the same turn.
    for (auto it = messages.rbegin(); it != messages.rend(); ++it)
        if ((*it)["role"] == "user") {
            (*it)["content"].back()["cache_control"] = ephemeral();
            break;
        }

    ProviderRequest request;
    // One header names every beta. JusPrin's gateway sends the ones it is
    // configured with, and adds compaction's to a request that asks for it.
    std::string betas = clears_skills(profile) ? kClearAtBeta : "";
    if (summarised && !profile.account_sign_in)
        betas += (betas.empty() ? "" : ",") + std::string(kCompactBeta);
    if (!betas.empty())
        request.headers.push_back({"anthropic-beta", betas});
    request.body = json{{"model", profile.model},
                        {"max_tokens", profile.max_tokens},
                        {"stream", true},
                        {"system", json::array({json{{"type", "text"},
                                                     {"text", title ? std::string(kConversationTitleInstructions) : transcript.instructions},
                                                     {"cache_control", ephemeral()}}})},
                        {"messages", std::move(messages)}};
    if (!title && !transcript.tools.empty())
        request.body["tools"] = tools_json(transcript.tools);
    // Once the request reaches the trigger, Anthropic first writes a summary
    // of the chat into a compaction block at the start of its reply, then
    // answers from it. Every request of a chat that holds one must carry this.
    if (summarised)
        request.body["context_management"] =
            json{{"edits", json::array({json{{"type", "compact_20260112"},
                                             {"trigger", json{{"type", "input_tokens"}, {"value", profile.compact_trigger}}},
                                             {"instructions", kCompactInstructions}}})}};
    // The model list offers levels only for models with adaptive thinking,
    // where the level is effort and thinking stays adaptive.
    if (!title && !profile.effort.empty()) {
        request.body["thinking"]      = json{{"type", "adaptive"}};
        request.body["output_config"] = json{{"effort", profile.effort}};
    }
    // An empty system text is not accepted; the loop never builds one for a
    // reply (the page supplies the instructions), but a test may.
    if (request.body["system"][0]["text"] == "")
        request.body.erase("system");
    return request;
}

void AnthropicCodec::reset()
{
    m_blocks.clear();
    m_usage = AgentUsage{};
    m_stop_reason.clear();
    m_stop_details = json();
    m_first_usage = json();
    m_last_usage = json();
    m_model.clear();
    m_started = std::chrono::steady_clock::now();
}

std::vector<StreamEvent> AnthropicCodec::parse(const std::string& payload)
{
    std::vector<StreamEvent> events;
    // The loop stops the turn with the cause the service's error event names,
    // or reports what the service sent.
    const auto               failed = [&events](std::string text, json answer = json()) {
        StreamEvent event;
        event.kind   = StreamEvent::Kind::ServiceError;
        event.text   = std::move(text);
        event.answer = std::move(answer);
        events.push_back(std::move(event));
    };
    const json event = json::parse(payload, nullptr, false);
    if (!event.is_object()) {
        failed("sent an event that is not JSON: " + payload);
        return events;
    }
    const std::string type = event.value("type", "");
    if (type == "message_start") {
        const json usage   = event.value("message", json::object()).value("usage", json::object());
        m_first_usage = usage;
        m_model       = event.value("message", json::object()).value("model", "");
        m_usage.cached_input   = count(usage, "cache_read_input_tokens");
        m_usage.cache_creation = count(usage, "cache_creation_input_tokens");
        // Anthropic counts cache reads and writes apart from input_tokens;
        // AgentUsage's input is all of it, as OpenAI reports it.
        m_usage.input  = count(usage, "input_tokens") + m_usage.cached_input + m_usage.cache_creation;
        m_usage.output = count(usage, "output_tokens");
    } else if (type == "content_block_start") {
        m_blocks[event.value("index", 0)] = Block{event.value("content_block", json::object()), {}};
    } else if (type == "content_block_delta") {
        const auto found = m_blocks.find(event.value("index", 0));
        if (found == m_blocks.end()) {
            failed("sent a delta for a block it never opened: " + payload);
            return events;
        }
        Block&            block = found->second;
        const json        delta = event.value("delta", json::object());
        const std::string kind  = delta.value("type", "");
        if (kind == "text_delta") {
            const std::string text = delta.value("text", "");
            block.content["text"]  = block.content.value("text", "") + text;
            StreamEvent out;
            out.kind = StreamEvent::Kind::TextDelta;
            out.text = text;
            events.push_back(std::move(out));
        } else if (kind == "compaction_delta") {
            // The summary, whole in one delta as of 2026-12-03.
            const json& was        = block.content.contains("content") ? block.content["content"] : json();
            block.content["content"] = (was.is_string() ? was.get<std::string>() : std::string()) + delta.value("content", "");
        } else if (kind == "citations_delta") {
            // Each search citation has to come back in later requests as it came.
            if (!block.content.contains("citations") || !block.content["citations"].is_array())
                block.content["citations"] = json::array();
            block.content["citations"].push_back(delta.value("citation", json::object()));
        } else if (kind == "input_json_delta") {
            block.partial_json += delta.value("partial_json", "");
        } else if (kind == "thinking_delta") {
            block.content["thinking"] = block.content.value("thinking", "") + delta.value("thinking", "");
        } else if (kind == "signature_delta") {
            block.content["signature"] = block.content.value("signature", "") + delta.value("signature", "");
        }
    } else if (type == "content_block_stop") {
        const auto found = m_blocks.find(event.value("index", 0));
        if (found != m_blocks.end() && (found->second.content.value("type", "") == "tool_use" || found->second.content.value("type", "") == "server_tool_use")) {
            const std::string& text  = found->second.partial_json;
            const json         input = json::parse(text.empty() ? "{}" : text, nullptr, false);
            if (input.is_discarded()) {
                failed("sent tool call arguments that are not JSON: " + text);
                return events;
            }
            found->second.content["input"] = input;
        }
    } else if (type == "message_delta") {
        const json delta = event.value("delta", json::object());
        if (delta.contains("stop_reason") && delta["stop_reason"].is_string())
            m_stop_reason = delta["stop_reason"].get<std::string>();
        if (delta.contains("stop_details"))
            m_stop_details = delta["stop_details"];
        const json usage = event.value("usage", json::object());
        m_last_usage = usage;
        if (usage.contains("output_tokens"))
            m_usage.output = count(usage, "output_tokens");
        // With compaction asked for, each step of the reply (a summary, the
        // answer) reports its own tokens, and only their sum is the
        // response's: message_start's are the first step's alone.
        if (usage.contains("iterations") && usage["iterations"].is_array()) {
            m_usage = AgentUsage{};
            for (const json& step : usage["iterations"]) {
                const std::uint64_t read = count(step, "cache_read_input_tokens"), written = count(step, "cache_creation_input_tokens");
                m_usage.cached_input += read;
                m_usage.cache_creation += written;
                m_usage.input += count(step, "input_tokens") + read + written;
                m_usage.output += count(step, "output_tokens");
            }
        }
    } else if (type == "message_stop") {
        events.push_back(finish());
    } else if (type == "error") {
        failed("sent the event " + payload, event);
    }
    return events;
}

StreamEvent AnthropicCodec::finish()
{
    StreamEvent event;
    if (m_stop_reason == "refusal") {
        event.kind = StreamEvent::Kind::Failed;
        std::string category = m_stop_details.is_object() && m_stop_details.value("category", json()).is_string() ?
                                   m_stop_details["category"].get<std::string>() : std::string("unspecified");
        // TRN %1% is the AI service's own reason, in English, such as "cyber".
        event.error = {"refusal", Slic3r::format(translated(L("The AI service declined to answer (%1%).")), category), false};
        return event;
    }
    if (m_stop_reason != "end_turn" && m_stop_reason != "tool_use" && m_stop_reason != "stop_sequence" &&
        m_stop_reason != "pause_turn") {
        // The loop stops the turn with it.
        event.kind = StreamEvent::Kind::ServiceError;
        event.text = "ended its response with the stop reason \"" + m_stop_reason + "\"";
        return event;
    }
    event.kind           = StreamEvent::Kind::TurnComplete;
    event.assistant_turn = json::array();
    for (auto& [index, block] : m_blocks) {
        if (block.content.value("type", "") == "tool_use")
            event.calls.push_back({block.content.value("id", ""), block.content.value("name", ""),
                                   block.partial_json.empty() ? "{}" : block.partial_json});
        event.assistant_turn.push_back(block.content);
    }
    log_response(m_model, event.assistant_turn, m_first_usage, m_last_usage, m_stop_reason,
                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_started).count());
    m_usage.total = m_usage.input + m_usage.output;
    event.usage   = m_usage;
    event.resend  = m_stop_reason == "pause_turn";
    return event;
}

} // namespace Slic3r::GUI::JusPrin::Agent
