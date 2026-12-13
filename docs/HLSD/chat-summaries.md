# Chat summaries

A chat with the AI is sent whole on every request: the app keeps one append-only record per chat (the `RecordItem` list in `Agent/ProjectStateDocument.hpp`) and each request is built from it. A long chat would grow until the model refuses it at its context limit, and long before that every request pays to read the whole chat again. For chats in Anthropic's Messages format the app asks Anthropic to summarise the chat once a request reaches a size (Anthropic's threshold compaction, beta `compact-2026-01-12`). From then on the app sends only the summary and what follows it.

## What Anthropic does

A request carries `context_management.edits = [{type: "compact_20260112", trigger: {type: "input_tokens", value: N}, instructions}]`. When the request's input reaches N tokens, Anthropic first writes a summary of the whole request, then answers. The reply opens with a `compaction` block holding the summary (one `compaction_delta` event carries all of it), followed by the reply as usual. One thing can come before it: when the reply before asked for a web search and an app tool together, Anthropic runs the search once the tool's result is back, and its result (`web_search_tool_result`) opens this reply. The block can be empty (`content: null`): with tools defined, the model sometimes calls a tool instead of summarising.

The reply's top-level `usage` counts only the answering step. `usage.iterations` lists each step, the summary step included, and the bill is their sum. Every reply to a request that asked for summaries carries `iterations`, summarised or not.

A request that holds a `compaction` block without the setting is refused (400).

## The app

**Which model gets summaries.** `ProviderProfile::compact_trigger` is the size N; 0 asks for none. The model list sets it per model (`ModelOption::compact_trigger`):

- With the person's own Anthropic key, a model whose entry in Anthropic's model list says `context_management.compact_20260112.supported` gets 150,000 (`kDefaultCompactTrigger`, Anthropic's default).
- Through a JusPrin account, the gateway's model list names the trigger per alias (`compact_trigger`), or leaves it out.

The triggers are stored per provider in AppConfig (`<provider>_compact_triggers`), so an agent built at startup before the model list loads still has them. Every place an agent is built reads them: the chat model source, `load_agent_runtime` (project and printer chats), and the account sign-in's agent factory.

**The request** (`AnthropicCodec::build`). A reply request on a profile with a trigger carries the setting, with summary instructions (`kCompactInstructions`, a sentence from Anthropic's page that tells the summary step not to call a tool), and with the person's own key the `compact-2026-01-12` beta header, joined with any other beta. Through a JusPrin account the gateway adds the header and removes the instructions (see The gateway), so they reach Anthropic only with the person's own key. Title requests never carry it.

**What is sent.** The record stays whole and append-only; the summary is one more block in the assistant item that received it. When the profile has a trigger, a request starts at the newest assistant item holding a non-empty summary (`summary_start`) and sends that item's blocks from the summary on. The blocks before the summary must stay behind: a search result there answers a search in the reply before, which is no longer sent, and Anthropic refuses a result without its search (400), on every later message in the chat. Without a trigger, no summary block is sent and the chat is sent whole, so a chat summarised earlier still works on a model or gateway that no longer asks for summaries. An empty summary block is never sent and never cuts the chat. A chat kept in the Responses format never holds a summary.

Because a summary replaces everything before it, the turn loop (`ProviderAgent::push_skills`) looks only at items from the newest summary on when it decides whether a skill that stays in the chat, or the session facts, must be sent again.

**Usage.** `AnthropicCodec::parse` reports the sum over `usage.iterations` when the reply has it.

**The page.** The page shows the chat's messages, not the record, so the summary never appears on screen and the chat does not get shorter. What changes is what the model remembers of the part before the summary.

**Reverting the project.** Revert to here restores the model and settings and keeps the chat, record and summary included, as it was. A summary can then describe settings the revert undid. So the revert adds a note to the chat, "Restored an earlier project version. The model and settings are back to how they were at that point.", which the person sees and the model reads on its next request; and the request carries the current workspace (its revision moves on), as it does for the stale tool results in a chat without a summary.

## The gateway

JusPrin's gateway (`web_ent/jusprin/v2` in tsd-enterprise) accepts `context_management` only as the app sends it, with or without the summary instructions, removes the instructions before it sends the request on, and adds the beta header. With custom instructions claude-sonnet-5-5 summarises a copy of the chat without its earlier thinking blocks; that copy does not match the chat in Anthropic's cache, so the summary step writes the whole chat again (32 to 82 cents a summary in production against about 4 with Anthropic's own prompt). With the person's own key the instructions still go to Anthropic and a summary costs the higher price. Everything the gateway changes in a request, this included, is listed in `docs/jusprin2-gateway-request-changes.md` in tsd-enterprise: what the model receives through a JusPrin account is not always what `AnthropicCodec::build` sends. It names the trigger per alias in its model list (`compact_trigger` on an Anthropic backend in `JUSPRIN_MODEL_ALIASES`, at least 50,000). Turning summaries off means raising the trigger, not removing it: an app that holds a summary and no longer sends the setting sends the whole chat again.

After a reply with a summary the gateway sends no keep-alive, compares workspace copies only from the summary on, records usage as the sum over the steps with the summary step's own counts beside it (`compaction.<count>`), and keeps the summarised request a second time in the chat's stored copies, because later requests no longer hold the chat before the summary.

## Constraints

- Through a JusPrin account the app sends the setting only when the gateway's model list names a trigger, so a new app on an older gateway, which names none and would refuse the field, asks for no summaries.
- A JusPrin release older than this one, opening a chat that holds a summary, sends the summary block without the setting. Anthropic refuses it, so every message in that chat fails with "Something went wrong on our side" and is reported. Nothing strips the block for it: only a downgrade or a copied data folder reaches this.
