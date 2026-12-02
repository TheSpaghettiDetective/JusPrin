#include "ResponsesCodec.hpp"
#include "RecordConversion.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace Slic3r::GUI::JusPrin::Agent {

namespace {

using nlohmann::json;

json text_part(std::string text) { return json{{"type", "input_text"}, {"text", std::move(text)}}; }

std::string data_url(const std::string& mime, const std::string& base64) { return "data:" + mime + ";base64," + base64; }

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

json tools_json(const std::vector<OfferedTool>& tools, const ProviderProfile& profile)
{
    json items = json::array();
    for (const OfferedTool& tool : tools)
        items.push_back(json{{"type", "function"},
                             {"name", tool.definition->name},
                             {"description", tool.description},
                             // OpenAI strict mode cannot express optional
                             // fields or dynamic maps. Preserve the registry
                             // schema; native validation still owns acceptance.
                             {"strict", has_closed_required_objects(tool.definition->input_schema)},
                             {"parameters", tool.definition->input_schema}});
    // The provider's own web search, which the instructions tell the model
    // to use before it guesses. The provider runs it inside the response, so
    // its call and the cited text come back among the output items.
    // A provider without one, such as a model on this computer, gets none.
    if (!profile.web_search_type.empty())
        items.push_back(json{{"type", profile.web_search_type}});
    return items;
}

json input_part(const RecordPart& part)
{
    if (part.kind == RecordPart::Kind::Image)
        return json{{"type", "input_image"}, {"image_url", data_url(part.mime, part.base64)}};
    if (part.kind == RecordPart::Kind::Pdf)
        return json{{"type", "input_file"}, {"filename", part.filename}, {"file_data", data_url(part.mime, part.base64)}};
    return text_part(part.text);
}

json input_items(const TurnTranscript& transcript)
{
    json input = json::array();
    for (const RecordItem& item : transcript.items) {
        switch (item.kind) {
        case RecordItem::Kind::User: {
            json content = json::array();
            for (const RecordPart& part : item.parts)
                content.push_back(input_part(part));
            input.push_back(json{{"role", "user"}, {"content", std::move(content)}});
            break;
        }
        // An app note or a fired skill, in the app's voice.
        case RecordItem::Kind::Operator: input.push_back(json{{"role", "developer"}, {"content", item.text}}); break;
        case RecordItem::Kind::Assistant:
            // The response's own items, reasoning included, exactly as sent; a
            // turn another format holds, as this format reads it.
            if (item.output_format.empty() || item.output_format == kFormatResponses)
                input.insert(input.end(), item.output.begin(), item.output.end());
            else {
                const json output = assistant_output_as(item.output, item.output_format, kFormatResponses);
                input.insert(input.end(), output.begin(), output.end());
            }
            break;
        case RecordItem::Kind::Results:
            for (const RecordResult& result : item.results)
                input.push_back(json{{"type", "function_call_output"}, {"call_id", result.call_id}, {"output", result.output_json}});
            // A function result is text only; the pictures follow the results
            // as image inputs.
            for (const RecordResult& result : item.results)
                if (result.image)
                    input.push_back(json{{"role", "user"},
                                         {"content", json::array({text_part("The image returned by call " + result.call_id + "."),
                                                                  input_part(*result.image)})}});
            break;
        }
    }
    return input;
}

// The output limit the person set for a model on this computer. Nothing is
// sent without one, so the app that runs the model applies its own; the
// cloud rows send none (JusPrin's gateway refuses a field it does not list).
void with_output_limit(json& body, const ProviderProfile& profile)
{
    if (profile.on_this_computer && profile.max_tokens > 0)
        body["max_output_tokens"] = profile.max_tokens;
}

std::optional<AgentUsage> usage_of(const json& response)
{
    if (!response.contains("usage") || !response["usage"].is_object())
        return std::nullopt;
    const json& usage = response["usage"];
    AgentUsage  reported;
    reported.input  = usage.value("input_tokens", std::uint64_t{0});
    reported.output = usage.value("output_tokens", std::uint64_t{0});
    reported.total  = usage.value("total_tokens", std::uint64_t{0});
    if (usage.contains("input_tokens_details") && usage["input_tokens_details"].is_object())
        reported.cached_input = usage["input_tokens_details"].value("cached_tokens", std::uint64_t{0});
    return reported;
}

// The response says it stopped at its output limit: the Responses API's own
// way (response.incomplete, reason max_output_tokens), or a gateway's
// completed response that names the stop the way the model's own API did
// (Bifrost before maximhq/bifrost#7651: stop_reason "length" or
// "max_tokens", with no output list).
bool stopped_at_output_limit(const json& response)
{
    if (!response.is_object())
        return false;
    const json details = response.value("incomplete_details", json());
    if (details.is_object() && details.value("reason", json()) == "max_output_tokens")
        return true;
    const json stop = response.value("stop_reason", json());
    return stop == "length" || stop == "max_tokens";
}

// An item of a stopped reply the next request can carry: a message, cut off
// or not, and a call whose arguments arrived whole. A call is never run from
// a stopped reply; the next turn answers it as ended (with_ended_turns_closed).
bool keepable(const json& item)
{
    if (!item.is_object())
        return false;
    const std::string type = item.value("type", "");
    if (type == "message")
        return item.value("role", "assistant") == "assistant" && item.contains("content");
    if (type != "function_call" || item.value("status", "completed") != "completed" || !item.value("call_id", json()).is_string())
        return false;
    const json arguments = item.value("arguments", json());
    return arguments.is_string() && json::parse(arguments.get<std::string>(), nullptr, false).is_object();
}

} // namespace

json ResponsesCodec::kept_of_stopped(const json& output) const
{
    json kept = json::array();
    for (const json& item : output.is_array() && !output.empty() ? output : m_done_items)
        if (keepable(item))
            kept.push_back(item);
    if (kept.empty() && !m_text.empty())
        kept.push_back(json{{"type", "message"},
                            {"role", "assistant"},
                            {"content", json::array({json{{"type", "output_text"}, {"text", m_text}, {"annotations", json::array()}}})}});
    return kept;
}

ProviderRequest ResponsesCodec::build(const TurnTranscript& transcript, const ProviderProfile& profile, RequestKind kind) const
{
    ProviderRequest request;
    request.headers.push_back({"Idempotency-Key", transcript.request_id + "-request-" + std::to_string(transcript.request_sequence)});
    json input = input_items(transcript);
    if (kind == RequestKind::ConversationTitle) {
        request.body = json{{"model", profile.model}, {"store", false}, {"stream", true},
                            {"instructions", kConversationTitleInstructions}, {"input", std::move(input)}};
        with_output_limit(request.body, profile);
        return request;
    }
    // Every session's instructions are written by its page and arrive in the
    // session profile, the project assistant's included
    // (AgentUI/src/projectInstructions.ts); this codec adds no words of its
    // own. The text is the same on every request of a conversation, which the
    // provider's prompt cache depends on. A response may hold several calls:
    // a read and the change it does not depend on belong in one step, and
    // some models send several whatever this says (ProviderAgent runs them
    // all, in order).
    request.body = json{{"model", profile.model}, {"store", false}, {"stream", true}, {"parallel_tool_calls", true},
                        {"instructions", transcript.instructions}, {"tools", tools_json(transcript.tools, profile)}, {"input", std::move(input)}};
    // OpenAI and OpenRouter read the same field.
    if (!profile.effort.empty())
        request.body["reasoning"] = json{{"effort", profile.effort}};
    // Every chat opens with the same instructions and tools, which is what
    // the provider picks a cache machine by; the key keeps each chat on its
    // own. JusPrin's gateway refuses a field it does not list, and does not
    // list this one yet.
    if (!transcript.chat_key.empty() && !profile.account_sign_in)
        request.body["prompt_cache_key"] = transcript.chat_key;
    with_output_limit(request.body, profile);
    return request;
}

std::vector<StreamEvent> ResponsesCodec::parse(const std::string& payload)
{
    std::vector<StreamEvent> events;
    const auto               push = [&events](StreamEvent::Kind kind) -> StreamEvent& {
        events.push_back(StreamEvent{});
        events.back().kind = kind;
        return events.back();
    };
    const json event = json::parse(payload, nullptr, false);
    if (!event.is_object()) {
        push(StreamEvent::Kind::ServiceError).text = "sent an event that is not JSON: " + payload;
        return events;
    }
    const std::string type = event.value("type", "");
    const auto stopped = [&](const json& response) {
        StreamEvent& stop   = push(StreamEvent::Kind::OutputLimit);
        stop.text           = "stopped its reply at its output limit: " + payload;
        stop.assistant_turn = kept_of_stopped(response.value("output", json()));
        stop.usage          = usage_of(response);
    };
    if (type == "response.output_text.delta" && event.contains("delta") && event["delta"].is_string()) {
        m_text += event["delta"].get<std::string>();
        push(StreamEvent::Kind::TextDelta).text = event["delta"].get<std::string>();
    } else if (type == "response.output_item.done" && event.value("item", json()).is_object()) {
        m_done_items.push_back(event["item"]);
    } else if (type == "response.completed" && event.contains("response")) {
        if (m_completed)
            return events;
        m_completed = true;
        const json& response = event["response"];
        if (!response.is_object() || !response.contains("output") || !response["output"].is_array()) {
            if (stopped_at_output_limit(response))
                stopped(response);
            else
                push(StreamEvent::Kind::ServiceError).text = "sent a completed response without an output list: " + payload;
            return events;
        }
        StreamEvent& complete = push(StreamEvent::Kind::TurnComplete);
        complete.assistant_turn = response["output"];
        for (const json& item : complete.assistant_turn)
            if (item.is_object() && item.value("type", "") == "function_call")
                complete.calls.push_back({item.value("call_id", ""), item.value("name", ""), item.value("arguments", "{}")});
        complete.usage = usage_of(response);
    } else if (type == "response.incomplete" && stopped_at_output_limit(event.value("response", json()))) {
        if (m_completed)
            return events;
        m_completed = true;
        stopped(event["response"]);
    } else if (type == "response.incomplete" || type == "response.failed" || type == "error") {
        // The loop stops the turn with the cause it names, or reports it.
        StreamEvent& failed = push(StreamEvent::Kind::ServiceError);
        failed.text   = "sent the event " + payload;
        failed.answer = event;
    }
    return events;
}

} // namespace Slic3r::GUI::JusPrin::Agent
