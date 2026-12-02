#pragma once

// The OpenAI Responses API wire format, for OpenAI and any host that serves a
// compatible endpoint. Pure JSON in and out; see ProviderCodec.hpp.

#include "ProviderCodec.hpp"

namespace Slic3r::GUI::JusPrin::Agent {

class ResponsesCodec final : public IProviderCodec
{
public:
    ProviderRequest          build(const TurnTranscript& transcript, const ProviderProfile& profile, RequestKind kind) const override;
    void                     reset() override
    {
        m_completed = false;
        m_text.clear();
        m_done_items = nlohmann::json::array();
    }
    std::vector<StreamEvent> parse(const std::string& payload) override;

private:
    // What arrived of a reply stopped at its output limit, as the record can
    // send it again.
    nlohmann::json kept_of_stopped(const nlohmann::json& output) const;

    // A response ends once; a second response.completed in the same stream
    // says nothing more, valid or not.
    bool m_completed{false};
    // The reply so far: its text as it streamed and the items the service
    // finished, for a reply stopped at its output limit whose last event
    // carries no output (older Bifrost gateways).
    std::string    m_text;
    nlohmann::json m_done_items = nlohmann::json::array();
};

} // namespace Slic3r::GUI::JusPrin::Agent
