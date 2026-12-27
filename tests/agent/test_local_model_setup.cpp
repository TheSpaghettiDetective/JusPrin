// Setting up a model on this computer: what the setup asks the app at the
// address, how it tells Ollama from LM Studio, and when a model passes. The
// Ollama answers are as Ollama 0.40.17 gave them on 2026-11-24, and for its
// cloud models as Ollama 0.40.18 gave them on 2026-12-05; the LM Studio ones
// follow LM Studio's REST API documentation (/api/v1/models).

#include <catch2/catch_all.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include "slic3r/GUI/JusPrin/Agent/LocalModelSetup.hpp"
#include "slic3r/GUI/JusPrin/Agent/ProviderProfile.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r::GUI::JusPrin::Agent;
using nlohmann::json;

namespace {

struct AppRequest
{
    std::string                                   method;
    std::string                                   url;
    std::string                                   body;
    std::function<void(LocalModelSetup::Answer)> done;
};

struct PostLog
{
    std::vector<AgentHttpRequest>             requests;
    std::vector<IAgentHttpTransport::EventFn> callbacks;
};

class FakeTransport final : public IAgentHttpTransport
{
public:
    explicit FakeTransport(PostLog& log) : m_log(log) {}
    bool post(AgentHttpRequest request, EventFn event) override
    {
        m_log.requests.push_back(std::move(request));
        m_log.callbacks.push_back(std::move(event));
        return true;
    }
    void cancel() override {}

private:
    PostLog& m_log;
};

std::string sse(const json& event) { return "event: message\ndata: " + event.dump() + "\n\n"; }

const std::string kOllamaModels =
    R"({"object":"list","data":[{"id":"qwen3.5:9b","object":"model","created":1795553472,"owned_by":"library"},)"
    R"({"id":"llama3.2:latest","object":"model","created":1729293543,"owned_by":"library"}]})";

std::string ollama_show(const std::vector<std::string>& capabilities)
{
    return json{{"capabilities", capabilities}, {"details", {{"family", "qwen35"}}}}.dump();
}

std::string ollama_ps(const std::string& model, long context)
{
    return json{{"models", json::array({{{"name", model}, {"model", model}, {"size", 9000000000LL}, {"context_length", context}}})}}
        .dump();
}

struct Fixture
{
    std::vector<AppRequest>                 asked;
    PostLog                                 posts;
    std::vector<LocalModelRecord>           stored;
    bool                                    removed{false};
    std::unique_ptr<LocalModelSetup>        setup;

    Fixture()
    {
        LocalModelSetup::Store store;
        store.load   = [this]() -> std::optional<LocalModelRecord> {
            return stored.empty() || removed ? std::nullopt : std::optional<LocalModelRecord>(stored.back());
        };
        store.store  = [this](const LocalModelRecord& record) { stored.push_back(record); };
        store.remove = [this]() { removed = true; };
        setup        = std::make_unique<LocalModelSetup>(
            [this](const std::string& method, const std::string& url, const std::string& body,
                   std::function<void(LocalModelSetup::Answer)> done) { asked.push_back({method, url, body, std::move(done)}); },
            [this]() -> std::unique_ptr<IAgentHttpTransport> { return std::make_unique<FakeTransport>(posts); },
            std::move(store));
    }

    // Answers the latest request the app was asked, then polls once.
    std::optional<LocalSetupOutcome> answer(unsigned status, const std::string& body, const std::string& error = {})
    {
        REQUIRE_FALSE(asked.empty());
        asked.back().done({status, body, error});
        return setup->poll();
    }

    // Finds the two models Ollama has on the computer these answers came from.
    void found_at_ollama(const std::vector<std::string>& qwen = {"completion", "vision", "tools", "thinking"},
                         const std::vector<std::string>& llama = {"completion", "tools"})
    {
        setup->find("http://127.0.0.1:11434");
        CHECK_FALSE(answer(200, kOllamaModels));
        CHECK_FALSE(answer(200, R"({"version":"0.40.17"})"));
        CHECK_FALSE(answer(200, ollama_show(qwen)));
        const std::optional<LocalSetupOutcome> outcome = answer(200, ollama_show(llama));
        REQUIRE(outcome);
        REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Models);
    }

    // The probe answers, as the model would with any reply.
    std::optional<LocalSetupOutcome> probe_answers()
    {
        REQUIRE_FALSE(posts.callbacks.empty());
        posts.callbacks.back()({AgentHttpEvent::Kind::Data, sse({{"type", "response.output_text.delta"}, {"delta", "ready"}}), {}, 0});
        posts.callbacks.back()(
            {AgentHttpEvent::Kind::Data, sse({{"type", "response.completed"}, {"response", {{"output", json::array()}}}}), {}, 0});
        posts.callbacks.back()({AgentHttpEvent::Kind::Complete, {}, {}, 200});
        return setup->poll();
    }
};

} // namespace

TEST_CASE("finding at Ollama lists its chat models with what each can do", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("127.0.0.1:11434/");
    CHECK(fixture.setup->busy());
    REQUIRE(fixture.asked.size() == 1);
    CHECK(fixture.asked[0].method == "GET");
    CHECK(fixture.asked[0].url == "http://127.0.0.1:11434/v1/models");

    CHECK_FALSE(fixture.answer(200, kOllamaModels));
    CHECK(fixture.asked.back().url == "http://127.0.0.1:11434/api/version");
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.40.17"})"));
    CHECK(fixture.asked.back().method == "POST");
    CHECK(fixture.asked.back().url == "http://127.0.0.1:11434/api/show");
    CHECK(json::parse(fixture.asked.back().body) == json{{"model", "qwen3.5:9b"}});
    CHECK_FALSE(fixture.answer(200, ollama_show({"completion", "vision", "tools", "thinking"})));
    CHECK(json::parse(fixture.asked.back().body) == json{{"model", "llama3.2:latest"}});
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, ollama_show({"completion", "tools"}));

    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Models);
    CHECK_FALSE(fixture.setup->busy());
    CHECK(outcome->models.address == "http://127.0.0.1:11434");
    CHECK(outcome->models.runtime == "Ollama");
    REQUIRE(outcome->models.models.size() == 2);
    CHECK(outcome->models.models[0].id == "qwen3.5:9b");
    CHECK(outcome->models.models[0].tools == true);
    CHECK(outcome->models.models[0].images == true);
    CHECK(outcome->models.models[1].id == "llama3.2:latest");
    CHECK(outcome->models.models[1].images == false);
}

TEST_CASE("an embedding model at Ollama is no chat's model and is left out", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    CHECK_FALSE(fixture.answer(200, R"({"object":"list","data":[{"id":"nomic-embed-text:latest"},{"id":"qwen3.5:9b"}]})"));
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.40.17"})"));
    CHECK_FALSE(fixture.answer(200, ollama_show({"embedding"})));
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, ollama_show({"completion", "tools"}));
    REQUIRE(outcome);
    REQUIRE(outcome->models.models.size() == 1);
    CHECK(outcome->models.models[0].id == "qwen3.5:9b");
}

TEST_CASE("nothing answering at the address is the error the person can act on, with their address", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("localhost:1234");
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(0, {}, "Couldn't connect to server");
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_unreachable");
    CHECK_THAT(outcome->error.message, Catch::Matchers::ContainsSubstring("localhost:1234"));
    CHECK_THAT(outcome->error.message, Catch::Matchers::ContainsSubstring("Ollama or LM Studio"));
    CHECK_FALSE(fixture.setup->busy());
}

TEST_CASE("an app that answers its models but not Ollama's version is asked as LM Studio", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:1234");
    CHECK_FALSE(fixture.answer(200, R"({"object":"list","data":[{"id":"qwen/qwen3-4b"},{"id":"google/gemma-3-4b"},)"
                                    R"({"id":"text-embedding-nomic-embed-text-v1.5"}]})"));
    CHECK_FALSE(fixture.answer(404, R"j({"error":"Unexpected endpoint or method. (GET /api/version)"})j"));
    CHECK(fixture.asked.back().url == "http://127.0.0.1:1234/api/v1/models");
    const json lms = {{"models", json::array({
        {{"type", "llm"}, {"key", "qwen/qwen3-4b"}, {"capabilities", {{"vision", false}, {"trained_for_tool_use", true}}},
         {"loaded_instances", json::array()}},
        {{"type", "llm"}, {"key", "google/gemma-3-4b"}, {"capabilities", {{"vision", true}, {"trained_for_tool_use", false}}},
         {"loaded_instances", json::array()}},
        {{"type", "embedding"}, {"key", "text-embedding-nomic-embed-text-v1.5"}, {"loaded_instances", json::array()}},
    })}};
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, lms.dump());
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Models);
    CHECK(outcome->models.runtime == "LM Studio");
    REQUIRE(outcome->models.models.size() == 2);
    CHECK(outcome->models.models[0].tools == true);
    CHECK(outcome->models.models[0].images == false);
    CHECK(outcome->models.models[1].tools == false);
    CHECK(outcome->models.models[1].images == true);
}

TEST_CASE("an app that is neither lists its models with nothing known about them", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:8080");
    CHECK_FALSE(fixture.answer(200, R"({"object":"list","data":[{"id":"some-model"}]})"));
    CHECK_FALSE(fixture.answer(404, "Not Found"));
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(404, "Not Found");
    REQUIRE(outcome);
    CHECK(outcome->models.runtime.empty());
    REQUIRE(outcome->models.models.size() == 1);
    CHECK_FALSE(outcome->models.models[0].tools.has_value());
    CHECK_FALSE(outcome->models.models[0].images.has_value());
}

TEST_CASE("a model that answers with the app's tools and a 32k context passes and is stored", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b");
    CHECK(fixture.setup->busy());
    CHECK_FALSE(fixture.setup->poll());

    // The check is a real turn's request, at the address, with no credential.
    REQUIRE(fixture.posts.requests.size() == 1);
    const AgentHttpRequest& probe = fixture.posts.requests[0];
    CHECK(probe.url == "http://127.0.0.1:11434/v1/responses");
    CHECK(probe.header("Authorization").empty());
    const json body = json::parse(probe.body);
    CHECK(body.at("model") == "qwen3.5:9b");
    CHECK_FALSE(body.at("tools").empty());
    // A model on this computer has no web search.
    for (const json& tool : body.at("tools"))
        CHECK(tool.value("type", "") != "web_search");

    CHECK_FALSE(fixture.probe_answers());
    CHECK(fixture.asked.back().url == "http://127.0.0.1:11434/api/ps");
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, ollama_ps("qwen3.5:9b", 32768));
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Checked);
    CHECK(outcome->service != nullptr);
    CHECK_FALSE(fixture.setup->busy());
    REQUIRE(fixture.stored.size() == 1);
    CHECK(fixture.stored[0] == LocalModelRecord{"http://127.0.0.1:11434", "qwen3.5:9b", "Ollama", true});
    // No output limit was set, so none is sent: the app's own applies.
    CHECK_FALSE(body.contains("max_output_tokens"));
    CHECK(fixture.stored[0].max_output_tokens == 0);
}

TEST_CASE("an output limit the person set is sent with the check, stored with the model, and sent by the chat agent",
          "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b", 16000);
    CHECK_FALSE(fixture.setup->poll());
    REQUIRE(fixture.posts.requests.size() == 1);
    CHECK(json::parse(fixture.posts.requests[0].body).at("max_output_tokens") == 16000);

    CHECK_FALSE(fixture.probe_answers());
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, ollama_ps("qwen3.5:9b", 32768));
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Checked);
    REQUIRE(fixture.stored.size() == 1);
    CHECK(fixture.stored[0] == LocalModelRecord{"http://127.0.0.1:11434", "qwen3.5:9b", "Ollama", true, 16000});
    // A different limit is a different setup.
    CHECK_FALSE(fixture.stored[0] == LocalModelRecord{"http://127.0.0.1:11434", "qwen3.5:9b", "Ollama", true});

    // The checked agent is the one chats use: its requests carry the limit.
    AgentRequest request;
    request.request_id = "assistant-1-attempt-1";
    request.source     = "m-1";
    request.user_text  = "Hello";
    request.on_recorded = [](const std::string&, std::vector<RecordItem>) {};
    request.keep_blob   = [](const std::string&) -> std::string { return "chats/test/blob"; };
    REQUIRE(outcome->service->start(request));
    REQUIRE(fixture.posts.requests.size() == 2);
    CHECK(json::parse(fixture.posts.requests[1].body).at("max_output_tokens") == 16000);
}

TEST_CASE("a model loaded with a context under 32k can't run the app's tools and is not stored", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("llama3.2:latest");
    CHECK_FALSE(fixture.setup->poll());
    CHECK_FALSE(fixture.probe_answers());
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(200, ollama_ps("llama3.2:latest", 4096));
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_cant_run");
    CHECK(fixture.stored.empty());
}

namespace {

// /api/tags as Ollama lists a cloud model: no weights here, and the host
// that runs it.
std::string ollama_tags_cloud(const std::string& model, long context)
{
    return json{{"models", json::array({{{"name", model},
                                         {"model", model},
                                         {"remote_model", "glm-5.3-flash"},
                                         {"remote_host", "https://ollama.com"},
                                         {"size", 317},
                                         {"details", {{"format", ""}, {"parameter_size", "321B"}, {"context_length", context}}},
                                         {"capabilities", {"completion", "thinking", "tools", "vision"}}}})}}
        .dump();
}

// Finds one Ollama cloud model, then checks it as far as its answer to the
// probe, after which Ollama has not loaded it here.
std::optional<LocalSetupOutcome> checked_cloud_model(Fixture& fixture, long context)
{
    fixture.setup->find("http://127.0.0.1:11434");
    CHECK_FALSE(fixture.answer(200, R"({"object":"list","data":[{"id":"glm-5.3-flash:cloud","object":"model","owned_by":"library"}]})"));
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.40.18"})"));
    REQUIRE(fixture.answer(200, ollama_show({"completion", "thinking", "tools", "vision"})));
    fixture.setup->check("glm-5.3-flash:cloud");
    CHECK_FALSE(fixture.setup->poll());
    CHECK_FALSE(fixture.probe_answers());
    CHECK(fixture.asked.back().url == "http://127.0.0.1:11434/api/ps");
    CHECK_FALSE(fixture.answer(200, R"({"models":[]})"));
    CHECK(fixture.asked.back().url == "http://127.0.0.1:11434/api/tags");
    return fixture.answer(200, ollama_tags_cloud("glm-5.3-flash:cloud", context));
}

} // namespace

TEST_CASE("an Ollama cloud model, which never loads on this computer, passes on its own largest context", "[LocalModelSetup]")
{
    Fixture fixture;
    const std::optional<LocalSetupOutcome> outcome = checked_cloud_model(fixture, 1048576);
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Checked);
    CHECK(outcome->service != nullptr);
    CHECK_FALSE(fixture.setup->busy());
    REQUIRE(fixture.stored.size() == 1);
    CHECK(fixture.stored[0] == LocalModelRecord{"http://127.0.0.1:11434", "glm-5.3-flash:cloud", "Ollama", true});
}

TEST_CASE("an Ollama cloud model whose largest context is under 32k can't run the app's tools", "[LocalModelSetup]")
{
    Fixture fixture;
    const std::optional<LocalSetupOutcome> outcome = checked_cloud_model(fixture, 8192);
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_cant_run");
    CHECK(fixture.stored.empty());
}

TEST_CASE("a model Ollama neither loaded after the check nor runs elsewhere stops the setup and goes up", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b");
    CHECK_FALSE(fixture.setup->poll());
    CHECK_FALSE(fixture.probe_answers());
    CHECK_FALSE(fixture.answer(200, R"({"models":[]})"));
    REQUIRE(fixture.asked.back().url == "http://127.0.0.1:11434/api/tags");
    const json local_only = {{"models", json::array({{{"name", "qwen3.5:9b"}, {"model", "qwen3.5:9b"}, {"size", 7639229431LL}}})}};
    CHECK_THROWS_WITH(fixture.answer(200, local_only.dump()), Catch::Matchers::ContainsSubstring("qwen3.5:9b"));
    CHECK_FALSE(fixture.setup->busy());
    CHECK(fixture.stored.empty());
}

TEST_CASE("a model the app says takes no tools fails at once, with nothing sent to it", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama({"completion", "vision"});
    fixture.setup->check("qwen3.5:9b");
    const std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    REQUIRE(outcome);
    CHECK(outcome->error.code == "local_cant_run");
    CHECK(fixture.posts.requests.empty());
    CHECK(fixture.stored.empty());
}

TEST_CASE("the app stopping during the check is the unreachable error", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b");
    CHECK_FALSE(fixture.setup->poll());
    fixture.posts.callbacks.back()({AgentHttpEvent::Kind::Error, {}, "Couldn't connect to server", 0});
    const std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_unreachable");
    CHECK_THAT(outcome->error.message, Catch::Matchers::ContainsSubstring("127.0.0.1:11434"));
}

TEST_CASE("the app's own refusal while listing is shown in its words, after the address", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(500, R"({"error":"llama runner process has terminated"})");
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_refused");
    CHECK(outcome->error.message == "127.0.0.1:11434 says: “llama runner process has terminated”");
    CHECK_FALSE(fixture.setup->busy());
}

// Port 5000 on a Mac is the system's AirPlay receiver, which answers 403 with
// nothing in it. The other two are a web page and another program's JSON.
TEST_CASE("an answer at the address that is no model list is the unreachable error", "[LocalModelSetup]")
{
    const auto [status, body] = GENERATE(std::pair<unsigned, std::string>{403, ""},
                                         std::pair<unsigned, std::string>{200, "<html><body>Welcome</body></html>"},
                                         std::pair<unsigned, std::string>{404, R"({"detail":"Not Found"})"});
    CAPTURE(status, body);
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:5000");
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(status, body);
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_unreachable");
    CHECK_THAT(outcome->error.message, Catch::Matchers::ContainsSubstring("127.0.0.1:5000"));
    CHECK_FALSE(fixture.setup->busy());
}

// Ollama 0.40.18's answer to /api/show for a model it does not have.
TEST_CASE("a model deleted after the list is shown in Ollama's words", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    CHECK_FALSE(fixture.answer(200, kOllamaModels));
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.40.18"})"));
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(404, R"({"error":"model 'qwen3.5:9b' not found"})");
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_refused");
    CHECK(outcome->error.message == "Ollama says: “model 'qwen3.5:9b' not found”");
}

// Ollama 0.40.18's answer to /v1/responses for a model it does not have.
TEST_CASE("the check of a model deleted since is shown in Ollama's words", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b");
    CHECK_FALSE(fixture.setup->poll());
    fixture.posts.callbacks.back()({AgentHttpEvent::Kind::Error,
                                    R"({"error":{"message":"model 'qwen3.5:9b' not found","type":"not_found_error","param":null,"code":null}})",
                                    "HTTP error", 404});
    const std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_refused");
    CHECK(outcome->error.message == "Ollama says: “model 'qwen3.5:9b' not found”");
    CHECK(fixture.stored.empty());
}

// An Ollama older than its Responses endpoint answers the check with Go's
// plain-text 404.
TEST_CASE("a check answered by something other than the app's own words is the unreachable error", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    fixture.setup->check("qwen3.5:9b");
    CHECK_FALSE(fixture.setup->poll());
    fixture.posts.callbacks.back()({AgentHttpEvent::Kind::Error, "404 page not found", "HTTP error", 404});
    const std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_unreachable");
    CHECK_THAT(outcome->error.message, Catch::Matchers::ContainsSubstring("127.0.0.1:11434"));
}

TEST_CASE("an answer with no words, from an app that already answered, stops the setup and goes up", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    CHECK_FALSE(fixture.answer(200, kOllamaModels));
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.40.18"})"));
    fixture.asked.back().done({500, R"({"status":"unknown"})", {}});
    CHECK_THROWS_WITH(fixture.setup->poll(), Catch::Matchers::ContainsSubstring(R"({"status":"unknown"})"));
    CHECK_FALSE(fixture.setup->busy());
}

TEST_CASE("an answer that comes after Cancel is dropped", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    fixture.setup->cancel();
    CHECK_FALSE(fixture.setup->busy());
    fixture.asked.back().done({200, kOllamaModels, {}});
    CHECK_FALSE(fixture.setup->poll());
}

TEST_CASE("checking a model the last list does not have is a broken page", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.found_at_ollama();
    CHECK_THROWS(fixture.setup->check("mistral:7b"));
}

TEST_CASE("an address is kept as the app's base, whatever the person typed", "[LocalModelSetup]")
{
    CHECK(normalized_local_address(" 127.0.0.1:11434 ") == "http://127.0.0.1:11434");
    CHECK(normalized_local_address("http://localhost:1234/v1/") == "http://localhost:1234");
    CHECK(local_endpoint("http://localhost:1234") == "http://localhost:1234/v1/responses");
    CHECK(local_address_shown("http://127.0.0.1:11434/v1/responses") == "127.0.0.1:11434");
}

namespace {

// KoboldCpp's server as its source (koboldcpp.py, LostRuins/koboldcpp branch
// concedo at bc74893ef2ea, 2026-12-17) routes these requests: the model list
// and Ollama's version by how the path ends, Ollama's show request only at
// exactly /api/show, and anything else not found with an empty body.
LocalModelSetup::Answer koboldcpp(const AppRequest& request)
{
    const std::size_t scheme = request.url.find("://");
    const std::size_t slash  = request.url.find('/', scheme + 3);
    const std::string path   = slash == std::string::npos ? "/" : request.url.substr(slash);
    const auto ends = [&path](const std::string& end) {
        return path.size() >= end.size() && path.compare(path.size() - end.size(), end.size(), end) == 0;
    };
    if (request.method == "GET" && ends("/v1/models"))
        return {200, R"({"object":"list","data":[{"id":"koboldcpp/Huihui-Qwen3.5-4B","object":"model","created":1,"owned_by":"koboldcpp"}]})", {}};
    if (request.method == "GET" && ends("/api/version"))
        return {200, R"({"version":"0.0.0"})", {}};
    if (request.method == "GET" && (ends("/api/tags") || ends("/api/ps")))
        return {200, R"({"models":[{"name":"koboldcpp/Huihui-Qwen3.5-4B","model":"koboldcpp/Huihui-Qwen3.5-4B:latest","size":394998579,"details":{"format":"gguf","family":"koboldcpp"}},{"name":"koboldcpp/Huihui-Qwen3.5-4B","model":"koboldcpp/Huihui-Qwen3.5-4B","size":394998579,"details":{"format":"gguf","family":"koboldcpp"}}]})", {}};
    if (request.method == "POST" && path == "/api/show")
        return {200, R"({"license":"Ollama Emulation. Running on KoboldCpp","capabilities":["completion","tools"],"details":{}})", {}};
    return {404, {}, {}};
}

} // namespace

// Answers every request the setup makes with what KoboldCpp would, until
// it has an outcome.
std::optional<LocalSetupOutcome> asked_koboldcpp(Fixture& fixture)
{
    std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    for (int asked = 0; asked < 8 && !outcome && fixture.setup->busy(); ++asked) {
        const LocalModelSetup::Answer answer = koboldcpp(fixture.asked.back());
        outcome = fixture.answer(answer.status, answer.body, answer.error);
    }
    return outcome;
}

TEST_CASE("an address pasted as a whole Markdown link is refused with the person's own address, asking nothing",
          "[LocalModelSetup]")
{
    // JUSPRIN-APP-2Y: KoboldCpp answered the list and Ollama's version at
    // this address, then not Ollama's show request, and the setup went up.
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:5001/v1](http://127.0.0.1:5001");
    const std::optional<LocalSetupOutcome> outcome = fixture.setup->poll();
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Failed);
    CHECK(outcome->error.code == "local_unusable_address");
    CHECK(outcome->error.message ==
          "JusPrin can't use this as an address. Type just the address, with nothing before or after it, such as "
          "http://127.0.0.1:5001.");
    CHECK(fixture.asked.empty());
    CHECK_FALSE(fixture.setup->busy());
}

TEST_CASE("an address is usable only as a scheme, a host, a port and a plain path", "[LocalModelSetup]")
{
    for (const char* usable : {"http://127.0.0.1:11434", "https://ollama.example.com", "http://localhost:1234/ollama",
                               "http://[::1]:11434", "http://my-pc.local:8080/api_proxy/v2",
                               // Names a home network gives, and a server behind a sign-in.
                               "http://my_pc:11434", "my_pc:11434/v1", "http://b\xC3\xBCro-pc:11434", "http://[fe80::1%25en0]:11434",
                               "http://[fe80::1%en0]:11434", "http://me:secret@192.168.1.20:11434"})
        CHECK(usable_local_address(normalized_local_address(usable)));
    for (const char* unusable : {"http://127.0.0.1:5001/v1](http://127.0.0.1:5001", "[http://127.0.0.1:5001](http://127.0.0.1:5001)",
                                 "http://127.0.0.1 11434", "ftp://127.0.0.1:21", "http://127.0.0.1:11434?x=1",
                                 "Ollama runs at http://127.0.0.1:11434", "http://127.0.0.1:port",
                                 "http://\"127.0.0.1\":11434", "<http://127.0.0.1:11434>", "http://"})
        CHECK_FALSE(usable_local_address(normalized_local_address(unusable)));
}

TEST_CASE("the example for an unusable address is the first address in it, or Ollama's", "[LocalModelSetup]")
{
    CHECK(local_address_example("http://127.0.0.1:5001/v1](http://127.0.0.1:5001") == "http://127.0.0.1:5001");
    CHECK(local_address_example("[localhost:1234](https://example.com)") == "http://localhost:1234");
    CHECK(local_address_example("Ollama runs at https://192.168.1.20:11434 here") == "https://192.168.1.20:11434");
    CHECK(local_address_example("my ollama") == "http://127.0.0.1:11434");
}

TEST_CASE("KoboldCpp at its own address sets up as an app that is neither, on the test reply alone", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:5001");
    const std::optional<LocalSetupOutcome> listed = asked_koboldcpp(fixture);
    REQUIRE(listed);
    REQUIRE(listed->kind == LocalSetupOutcome::Kind::Models);
    REQUIRE(listed->models.models.size() == 1);
    fixture.setup->check("koboldcpp/Huihui-Qwen3.5-4B");
    CHECK_FALSE(fixture.setup->poll());
    CHECK_FALSE(fixture.probe_answers());
    const std::optional<LocalSetupOutcome> outcome = asked_koboldcpp(fixture);
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Checked);
    CHECK(outcome->record.runtime.empty());
    REQUIRE(fixture.stored.size() == 1);
    CHECK(fixture.stored.back().address == "http://127.0.0.1:5001");
}

TEST_CASE("an app that answers Ollama's version but not its show request is neither", "[LocalModelSetup]")
{
    Fixture fixture;
    fixture.setup->find("http://127.0.0.1:11434");
    CHECK_FALSE(fixture.answer(200, kOllamaModels));
    CHECK_FALSE(fixture.answer(200, R"({"version":"0.7.0"})"));
    CHECK_FALSE(fixture.answer(200, ollama_show({"completion", "vision", "tools"})));
    const std::optional<LocalSetupOutcome> outcome = fixture.answer(404, {});
    REQUIRE(outcome);
    REQUIRE(outcome->kind == LocalSetupOutcome::Kind::Models);
    CHECK(outcome->models.runtime.empty());
    REQUIRE(outcome->models.models.size() == 2);
    for (const LocalModelInfo& info : outcome->models.models) {
        CHECK_FALSE(info.tools.has_value());
        CHECK_FALSE(info.images.has_value());
    }
}
