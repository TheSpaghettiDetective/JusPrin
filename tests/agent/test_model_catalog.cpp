// Each provider's model list, read into what the composer's model and
// thinking pickers offer. The answers are shaped like each provider's
// documented response.

#include <catch2/catch_all.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "slic3r/GUI/JusPrin/Agent/ModelCatalog.hpp"

#include <nlohmann/json.hpp>

#include <optional>

using namespace Slic3r::GUI::JusPrin::Agent;
using nlohmann::json;

namespace {

std::vector<std::string> ids(const ModelListPage& page)
{
    std::vector<std::string> result;
    for (const ModelOption& model : page.models)
        result.push_back(model.id);
    return result;
}

json anthropic_effort(std::initializer_list<const char*> supported)
{
    json effort{{"supported", true}};
    for (const char* level : {"low", "medium", "high", "xhigh", "max"})
        effort[level] = json{{"supported", std::find_if(supported.begin(), supported.end(), [&](const char* s) {
                                               return std::string(s) == level;
                                           }) != supported.end()}};
    return effort;
}

} // namespace

TEST_CASE("each provider's list sits beside its request endpoint", "[agent][models]")
{
    CHECK(model_list_url(*profile_for("openai"), "") == "https://api.openai.com/v1/models");
    CHECK(model_list_url(*profile_for("anthropic"), "") == "https://api.anthropic.com/v1/models?limit=1000");
    CHECK(model_list_url(*profile_for("openrouter"), "") == "https://openrouter.ai/api/v1/models?supported_parameters=tools");
    // An endpoint override moves the list with it.
    CHECK(model_list_url(*profile_for("openai"), "http://127.0.0.1:9/v1/responses") == "http://127.0.0.1:9/v1/models");
}

TEST_CASE("Anthropic models offer their effort levels where thinking is adaptive", "[agent][models][anthropic]")
{
    const json response{
        {"data", json::array({
            json{{"id", "claude-opus-5-5"}, {"display_name", "Claude Opus 5.5"},
                 {"capabilities", json{{"thinking", json{{"supported", true},
                                                         {"types", json{{"enabled", json{{"supported", false}}},
                                                                        {"adaptive", json{{"supported", true}}}}}}},
                                       {"effort", anthropic_effort({"low", "medium", "high", "xhigh", "max"})}}}},
            // Effort without adaptive thinking: the request would send
            // adaptive thinking, so no level is offered.
            json{{"id", "claude-opus-4-5"}, {"display_name", "Claude Opus 4.5"},
                 {"capabilities", json{{"thinking", json{{"supported", true},
                                                         {"types", json{{"enabled", json{{"supported", true}}},
                                                                        {"adaptive", json{{"supported", false}}}}}}},
                                       {"effort", anthropic_effort({"low", "medium", "high"})}}}},
            json{{"id", "claude-haiku-4-5"}, {"display_name", "Claude Haiku 4.5"}},
        })},
        {"has_more", true},
        {"last_id", "claude-haiku-4-5"}};
    const ModelListPage page = parse_model_list(*profile_for("anthropic"), response);
    REQUIRE(page.models.size() == 3);
    CHECK(page.models[0].label == "Claude Opus 5.5");
    CHECK(page.models[0].efforts == std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    CHECK(page.models[0].default_effort.empty());
    CHECK(page.models[1].efforts.empty());
    CHECK(page.models[2].efforts.empty());
    CHECK(page.next_after == "claude-haiku-4-5");
}

// Anthropic's list says per model whether it takes threshold compaction; the
// app then uses Anthropic's default trigger. Claude Opus 4.5 does not.
TEST_CASE("Anthropic models that support compaction are summarised at Anthropic's default size", "[agent][models][anthropic]")
{
    const auto model = [](const char* id, json compact) {
        json capabilities = json::object();
        if (!compact.is_null())
            capabilities["context_management"] = json{{"supported", true}, {"compact_20260112", std::move(compact)}};
        return json{{"id", id}, {"display_name", id}, {"capabilities", std::move(capabilities)}};
    };
    const json response{{"data", json::array({model("claude-sonnet-5-5", json{{"supported", true}}),
                                              model("claude-opus-4-5", json{{"supported", false}}),
                                              model("claude-old", nullptr)})}};
    const ModelListPage page = parse_model_list(*profile_for("anthropic"), response);
    REQUIRE(page.models.size() == 3);
    CHECK(page.models[0].compact_trigger == kDefaultCompactTrigger);
    CHECK(page.models[0].compact_trigger == 150000);
    CHECK(page.models[1].compact_trigger == 0);
    CHECK(page.models[2].compact_trigger == 0);
}

// JusPrin's gateway names the trigger for each alias it serves with
// summaries; an alias without one, or an older gateway, is never summarised.
TEST_CASE("an account's model list gives each alias its summary trigger, or none", "[agent][models][account]")
{
    const json response = json::parse(R"({"data": [
        {"id": "slicer-1", "label": "Expert", "format": "anthropic", "compact_trigger": 120000},
        {"id": "slicer-basic", "label": "Standard", "format": "responses"}]})");
    const ModelListPage page = parse_model_list(account_provider(), response);
    REQUIRE(page.models.size() == 2);
    CHECK(page.models[0].compact_trigger == 120000);
    CHECK(page.models[1].compact_trigger == 0);
}

TEST_CASE("OpenRouter models take their levels, default and on/off from the reasoning object", "[agent][models][openrouter]")
{
    const json response{{"data", json::array({
        json{{"id", "anthropic/claude-sonnet-5.5"}, {"name", "Anthropic: Claude Sonnet 5.5"},
             {"supported_parameters", json::array({"tools", "reasoning"})},
             {"reasoning", json{{"supported_efforts", json::array({"high", "medium", "low", "none"})},
                                {"default_effort", "medium"}, {"mandatory", true}}}},
        json{{"id", "openai/gpt-5.4-mini"}, {"name", "OpenAI: GPT-5.4 mini"},
             {"supported_parameters", json::array({"tools", "reasoning"})},
             {"reasoning", json{{"supported_efforts", nullptr}, {"mandatory", false}}}},
        json{{"id", "deepseek/deepseek-v3"}, {"name", "DeepSeek V3"}, {"supported_parameters", json::array({"tools"})}},
        // Asked for already filtered; one that slipped through without
        // tools is still left out.
        json{{"id", "some/chat-only"}, {"name", "Chat only"}, {"supported_parameters", json::array({"temperature"})}},
    })}};
    const ModelListPage page = parse_model_list(*profile_for("openrouter"), response);
    CHECK(ids(page) == std::vector<std::string>{"anthropic/claude-sonnet-5.5", "openai/gpt-5.4-mini", "deepseek/deepseek-v3"});
    // Lowest first, and "none" dropped where reasoning cannot be turned off.
    CHECK(page.models[0].efforts == std::vector<std::string>{"low", "medium", "high"});
    CHECK(page.models[0].default_effort == "medium");
    CHECK(page.models[0].label == "Anthropic: Claude Sonnet 5.5");
    // Null means every level the gateway names.
    CHECK(page.models[1].efforts ==
          std::vector<std::string>{"none", "minimal", "low", "medium", "high", "xhigh", "max"});
    CHECK(page.models[2].efforts.empty());
    CHECK(page.next_after.empty());
}

TEST_CASE("OpenAI's list keeps the conversation models, newest first, with levels for reasoning models", "[agent][models][openai]")
{
    const json response{{"object", "list"}, {"data", json::array({
        json{{"id", "gpt-4.1"}, {"created", 100}, {"object", "model"}, {"owned_by", "openai"}},
        json{{"id", "gpt-5.4-mini"}, {"created", 300}},
        json{{"id", "o4-mini"}, {"created", 200}},
        json{{"id", "text-embedding-3-large"}, {"created", 400}},
        json{{"id", "gpt-4o-realtime-preview"}, {"created", 500}},
        json{{"id", "gpt-image-1"}, {"created", 600}},
        json{{"id", "whisper-1"}, {"created", 50}},
        json{{"id", "omni-moderation-latest"}, {"created", 60}},
        json{{"id", "gpt-6-sol"}, {"created", 700}},
        json{{"id", "gpt-5.5-2026-04-23"}, {"created", 250}},
    })}};
    const ModelListPage page = parse_model_list(*profile_for("openai"), response);
    CHECK(ids(page) == std::vector<std::string>{"gpt-6-sol", "gpt-5.4-mini", "gpt-5.5-2026-04-23", "o4-mini", "gpt-4.1"});
    CHECK(page.models[0].label == "GPT-6 sol");
    CHECK(page.models[1].label == "GPT-5.4 mini");
    CHECK(page.models[2].label == "GPT-5.5 (2026-04-23)");
    CHECK(page.models[3].label == "o4 mini");
    CHECK(page.models[4].label == "GPT-4.1");
    // GPT-5 and later, and the o-series, take the three levels.
    for (int i : {0, 1, 2, 3})
        CHECK(page.models[i].efforts == std::vector<std::string>{"low", "medium", "high"});
    CHECK(page.models[4].efforts.empty());
}

TEST_CASE("an account answer is read only when it has what the app reads from it", "[agent][models][account]")
{
    // Shaped like the server's GET /account (jusprin.ledger.account).
    const json served = json::parse(R"({
        "credits": {"total": 480, "lots": [
            {"kind": "signup", "credits": 480, "granted": 500, "expires_at": "2026-12-01T00:00:00+00:00"},
            {"kind": "pack", "credits": 0, "granted": 100, "expires_at": null}]},
        "plan": null, "v1_subscription": null, "suggestion": null, "delete_warning": "",
        "prices": {"credit_cents": 1, "pack": {}, "plans": []},
        "usage_30d": {"basic_turns": 2, "expert_turns": 0, "credits": 20,
                      "days": [{"date": "2026-11-08", "credits": 20}],
                      "activity": [{"date": "2026-11-08", "chat_id": null, "tier": "basic", "messages": 2, "credits": 20}]}
    })");
    CHECK(account_reply_readable(served));

    json newer = served;
    newer["credits"]["lots"][0]["source"] = "promotion";
    newer["usage_30d"].erase("days");
    newer["plan"]                         = json{{"id", "pro"}, {"name", "Pro"}};
    CHECK(account_reply_readable(newer));

    CHECK_FALSE(account_reply_readable(json::object()));
    CHECK_FALSE(account_reply_readable(json::array()));
    CHECK_FALSE(account_reply_readable(json::parse("not json", nullptr, false)));
    const std::vector<json::json_pointer> required{
        "/credits"_json_pointer, "/credits/total"_json_pointer, "/credits/lots"_json_pointer,
        "/credits/lots/0/kind"_json_pointer, "/credits/lots/1/granted"_json_pointer,
        "/usage_30d"_json_pointer, "/usage_30d/activity"_json_pointer};
    for (const json::json_pointer& field : required) {
        INFO(field.to_string());
        json missing = served;
        missing.at(field.parent_pointer()).erase(field.back());
        CHECK_FALSE(account_reply_readable(missing));
        json wrong = served;
        wrong[field] = field.back() == "kind" ? json(7) : json("480");
        CHECK_FALSE(account_reply_readable(wrong));
    }
    json expiry = served;
    expiry["credits"]["lots"][0]["expires_at"] = 1764547200;
    CHECK_FALSE(account_reply_readable(expiry));
}

TEST_CASE("an account answer that is the server's fault is unexpected, with its status and body", "[agent][models][account][errors]")
{
    using Catch::Matchers::ContainsSubstring;
    const std::string served = R"({"credits": {"total": 5, "lots": []}, "usage_30d": {"activity": []}})";
    REQUIRE(account_answer(200, served).has_value());
    // No answer, or a refused sign-in: nothing to read, and the last answer stays.
    for (const unsigned status : {0u, 401u, 403u, 426u})
        CHECK_FALSE(account_answer(status, "").has_value());
    CHECK_THROWS_WITH(account_answer(500, "<html>down</html>"),
                      ContainsSubstring("500") && ContainsSubstring("<html>down</html>"));
    CHECK_THROWS_WITH(account_answer(200, R"({"credits": {}})"), ContainsSubstring(R"({"credits": {}})"));

    CHECK(account_box_answer(200, "<p>box</p>") == std::optional<std::string>("<p>box</p>"));
    for (const unsigned status : {0u, 204u, 401u, 403u})
        CHECK_FALSE(account_box_answer(status, "").has_value());
    CHECK_THROWS_WITH(account_box_answer(502, "bad gateway"), ContainsSubstring("502") && ContainsSubstring("bad gateway"));

    CHECK_FALSE(model_list_fault(200, R"({"data": []})").has_value());
    for (const unsigned status : {0u, 401u, 403u, 426u})
        CHECK_FALSE(model_list_fault(status, "").has_value());
    const std::optional<std::string> down = model_list_fault(503, "<html>busy</html>");
    REQUIRE(down.has_value());
    CHECK_THAT(*down, ContainsSubstring("503") && ContainsSubstring("<html>busy</html>"));
    CHECK(model_list_fault(200, "{}").has_value());
}
