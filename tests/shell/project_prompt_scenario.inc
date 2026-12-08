    // The project-prompt request recorder (--project-prompt-requests).
    // Included inside class Scenario.
    //
    // tests/project_prompt asks a live model for one step at a known point of
    // a project chat. This plays each of its scripted conversations through
    // the real app up to that point -- the person's words, a canvas issue
    // button, a file opened -- with the model's outputs taken from the script
    // and every tool run for real, and keeps each request the script marks.
    // Only the script's words and calls are written by hand: the tool results,
    // the workspace context, the history and its replay rules are the app's.
    // The page's prompt and the tool list are checked against the files the
    // suite sends and left out of the output.
    //
    // At each kept request the script's "answers" reads are then called in
    // the same turn, and their results kept as the app returned them: the
    // suite answers a model's read with them. That ends the conversation, so
    // each kept request has a pass of its own, replaying the conversation
    // from the start, and no answer reaches another case's history.

    // Holds back the event that ends a slice (EVT_PROCESS_COMPLETED) while
    // `holding`. OrcaSlicer marks a run ended only when the plater handles
    // that event, so until it is let go the run counts as going on however
    // fast the machine slices, and the point recorded right after a scripted
    // slice_start gets the same answers every run. Letting go posts the held
    // events again.
    struct PromptSliceEndHold : wxEventFilter
    {
        bool                                  holding = false;
        std::vector<std::unique_ptr<wxEvent>> held;
        PromptSliceEndHold() { wxEvtHandler::AddFilter(this); }
        ~PromptSliceEndHold() override { wxEvtHandler::RemoveFilter(this); }
        int FilterEvent(wxEvent& event) override
        {
            if (!holding || event.GetEventType() != Slic3r::GUI::EVT_PROCESS_COMPLETED)
                return Event_Skip;
            held.emplace_back(event.Clone());
            return Event_Processed;
        }
        void release()
        {
            holding = false;
            for (std::unique_ptr<wxEvent>& event : held)
                wxQueueEvent(wxGetApp().plater(), event.release());
            held.clear();
        }
    };
    std::unique_ptr<PromptSliceEndHold> m_prompt_slice_hold;

    // A person's edit of one or more print settings, through the print tab.
    void prompt_hand_edit(const nlohmann::json& changes)
    {
        DynamicPrintConfig diff;
        for (const auto& [key, value] : changes.items())
            diff.set_deserialize_strict(key, value.get<std::string>());
        wxGetApp().get_tab(Preset::TYPE_PRINT)->load_config(diff);
        wait_for([this] { return !m_plater->is_background_process_update_scheduled(); }, std::chrono::seconds(5));
    }

    // The print settings and filament the first conversation started with.
    std::optional<DynamicPrintConfig> m_prompt_print;
    std::string                       m_prompt_filament;

    // A new project keeps the edited print settings and the selected
    // filament, so an earlier conversation's changes are typed back and its
    // filament selected again.
    void prompt_restore_settings(const std::string& name)
    {
        PresetBundle& bundle = *wxGetApp().preset_bundle;
        if (!m_prompt_print) {
            m_prompt_print    = bundle.prints.get_edited_preset().config;
            m_prompt_filament = bundle.filaments.get_edited_preset().name;
            return;
        }
        const t_config_option_keys changed = bundle.prints.get_edited_preset().config.diff(*m_prompt_print);
        if (!changed.empty()) {
            DynamicPrintConfig back;
            back.apply_only(*m_prompt_print, changed);
            wxGetApp().get_tab(Preset::TYPE_PRINT)->load_config(back);
        }
        if (bundle.filaments.get_edited_preset().name != m_prompt_filament)
            SetupCommands::select_filament_preset(*m_plater, 0, m_prompt_filament);
        check(bundle.prints.get_edited_preset().config.diff(*m_prompt_print).empty() &&
                  bundle.filaments.get_edited_preset().name == m_prompt_filament,
              name + "_starts_from_the_first_settings");
    }

    // The project each conversation starts from, with its current plate sliced.
    // `plate_type` (a curr_bed_type value, such as "Cool Plate") is the plate
    // the person selected in the sidebar before the slice. A new project
    // keeps the plate selected last (the prepare conversation's printer setup
    // selects the Textured PEI Plate), so every conversation names its own,
    // and a run of some conversations gets the plates a full run does.
    bool prompt_fixture(const std::string& kind, const std::string& name, const std::string& plate_type)
    {
        using namespace std::chrono_literals;
        // A pass that stopped early may have left its slice held.
        m_prompt_slice_hold->release();
        // A slice the last conversation's model started may still be running.
        // When it ends the app starts a turn about it in that conversation;
        // that turn is answered with nothing, so this one starts clean.
        wait_for([this] { return !m_plater->is_background_process_slicing(); }, 120s);
        wait_for([] { return !g_held_model_requests.empty(); }, 2s);
        while (!g_held_model_requests.empty()) {
            HeldModelRequest request = std::move(g_held_model_requests.front());
            g_held_model_requests.pop_front();
            prompt_answer(request, nlohmann::json::array(), "");
            wait_for([this] { return !g_held_model_requests.empty() || !project_host().busy(); }, 10s);
        }
        prompt_restore_settings(name);
        if (kind == "overhang") {
            // print_issues_scenario's slab on one leg: slicing it warns.
            check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_new_project");
            const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
            const auto strategy = LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
            check(m_plater->load_files(std::vector<boost::filesystem::path>{cube}, strategy, false).size() == 1, name + "_cube_loaded");
            check(m_plater->load_files(std::vector<boost::filesystem::path>{write_overhang_stl()}, strategy, false).size() == 1,
                  name + "_overhang_loaded");
            PartPlateList& plates = m_plater->get_partplate_list();
            check(plates.get_plate(0)->add_instance(0, 0, true) == 0, name + "_cube_centred");
            check(plates.get_plate(0)->add_instance(1, 0, true) == 0, name + "_overhang_centred");
            m_plater->canvas3D()->reload_scene(true, true);
            move_object(1, Vec3d(70, 0, 0));
        } else if (kind == "single") {
            // One box on one plate, as a person who just added a model has.
            check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_new_project");
            const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
            const auto strategy = LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
            check(m_plater->load_files(std::vector<boost::filesystem::path>{cube}, strategy, false).size() == 1, name + "_cube_loaded");
            check(m_plater->get_partplate_list().get_plate(0)->add_instance(0, 0, true) == 0, name + "_cube_centred");
            m_plater->canvas3D()->reload_scene(true, true);
        } else if (kind == "three") {
            // Three different models side by side on one plate, as a person
            // who added a few prints has: the calicat, the Benchy and the
            // Voron design cube.
            check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_new_project");
            const std::string models = std::string(JUSPRIN_SOURCE_DIR) + "/resources/handy_models/";
            const auto strategy = LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
            const std::vector<boost::filesystem::path> files{models + "calicat.drc", models + "3DBenchy.drc",
                                                             models + "Voron_Design_Cube_v7.drc"};
            check(m_plater->load_files(files, strategy, false).size() == 3, name + "_models_loaded");
            PartPlateList& plates = m_plater->get_partplate_list();
            for (int object = 0; object < 3; ++object)
                check(plates.get_plate(0)->add_instance(object, 0, true) == 0, name + "_model_centred");
            m_plater->canvas3D()->reload_scene(true, true);
            // OrcaSlicer's arrange sets them apart; it runs as a job and then
            // checks the plate again on a timer.
            m_plater->arrange();
            check(wait_for([this] {
                      PartPlate* plate = m_plater->get_partplate_list().get_curr_plate();
                      return m_plater->get_ui_job_worker().is_idle() && !m_plater->is_background_process_update_scheduled() &&
                             plate != nullptr && plate->can_slice();
                  }, 30s),
                  name + "_models_arranged");
        } else {
            load_multi_plate_fixture();
        }
        check(!plate_type.empty(), name + "_names_its_plate");
        if (!plate_type.empty()) {
            // Selected only when it differs: selecting the plate already
            // selected still marks every plate on it unsliced.
            ConfigOptionEnum<BedType> plate;
            const bool known = plate.deserialize(plate_type);
            check(known, name + "_plate_type_known");
            if (known && wxGetApp().preset_bundle->project_config.opt_enum<BedType>("curr_bed_type") != plate.value)
                check(SetupCommands::select_bed_type(*m_plater, int(plate.value)), name + "_plate_selected");
        }
        const auto slice = [this](std::chrono::seconds limit) {
            wait_for([this] { return !m_plater->is_background_process_update_scheduled(); }, 10s);
            installed_shell()->status_row()->request_slice();
            return wait_for([this] {
                const auto* plate = m_plater->get_partplate_list().get_curr_plate();
                return plate && plate->is_slice_result_valid() && !m_plater->is_background_process_slicing();
            }, limit);
        };
        const bool sliced = slice(60s) || slice(120s);
        if (!sliced) {
            issue_monitor().refresh_now();
            for (const auto& issue : issues().issues)
                std::cerr << "HARNESS PROMPT " << name << " fixture issue " << issue.id << " '" << issue.message << "'\n";
        }
        check(sliced, name + "_fixture_sliced");
        installed_shell()->status_row()->request_prepare();
        wait_for([this] { return m_notebook->GetSelectedPageName() == TAB_ID_PREPARE && !m_plater->is_preview_shown(); }, 20s);

        Agent::AgentHost& host = project_host();
        if (!host.conversation().empty())
            host.on_page_message(nlohmann::json{{"protocol", Agent::Protocol::kName},
                                                {"version", Agent::Protocol::kVersion},
                                                {"id", "prompt-new-" + name},
                                                {"type", Agent::Protocol::kCreateConversation},
                                                {"payload", nlohmann::json::object()}}
                                     .dump());
        const bool fresh = wait_for([&host] { return host.conversation().empty() && !host.busy(); }, 10s);
        check(fresh, name + "_starts_an_empty_chat");
        return sliced && fresh;
    }

    // Where a step's model is copied under a name that says nothing about it.
    static std::string prompt_model_path(const std::string& name)
    {
        return (fs::path(data_dir()) / "prompt-models" / name).string();
    }

    // Copies the source tree's `from` to prompt_model_path(`as`).
    bool prompt_copy_model(const nlohmann::json& copy, const std::string& name)
    {
        const fs::path target = prompt_model_path(copy.at("as").get<std::string>());
        boost::system::error_code error;
        fs::create_directories(target.parent_path(), error);
        fs::copy_file(fs::path(JUSPRIN_SOURCE_DIR) / copy.at("from").get<std::string>(), target,
                      fs::copy_options::overwrite_existing, error);
        check(!error, name + "_model_copied");
        return !error;
    }

    // The page's skills the recorder checks for, as the page sends each one:
    // the SKILL.md body (skillParser.ts). Only the file-loaded skill brings
    // a picture of the plate.
    static constexpr const char* kPromptFileLoadedSkill = "file-loaded";
    static const std::vector<std::string>& prompt_skill_names()
    {
        static const std::vector<std::string> names{kPromptFileLoadedSkill, "print-issues", "project-setup-changed",
                                                     "slice-failed"};
        return names;
    }
    static std::string prompt_skill_text(const std::string& name)
    {
        std::ifstream file((fs::path(JUSPRIN_SOURCE_DIR) / "src/slic3r/GUI/JusPrin/AgentUI/src/skills" / name / "SKILL.md").string(),
                           std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        // A Windows checkout has CRLF; the page sends the skill with LF.
        text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
        const std::size_t body = text.find("\n---\n");
        text = body == std::string::npos ? std::string() : text.substr(body + 5);
        text.erase(0, text.find_first_not_of('\n'));
        text.erase(text.find_last_not_of(" \n") + 1);
        return text;
    }

    // Which skill an input item is (a developer item that starts with its
    // text), or empty; and whether it is a plate picture (a user item
    // holding one image and nothing else).
    static std::string prompt_skill_of(const nlohmann::json& item)
    {
        if (item.value("role", "") != "developer" || !item.contains("content") || !item["content"].is_string())
            return {};
        for (const std::string& name : prompt_skill_names()) {
            const std::string text = prompt_skill_text(name);
            if (!text.empty() && item["content"].get<std::string>().rfind(text, 0) == 0)
                return name;
        }
        return {};
    }
    static bool prompt_is_picture(const nlohmann::json& item)
    {
        return item.value("role", "") == "user" && item.contains("content") && item["content"].is_array() &&
               item["content"].size() == 1 && item["content"][0].value("type", "") == "input_image";
    }
    // The skills and the number of pictures among a request's last
    // `appended` items. A chat's requests repeat its record and append to it
    // (ba08e2c18f), and on the Responses API a fired skill stays in that
    // record: nothing hides it after its own request (fe70eea593). So a
    // skill "sent once" is one appended once, on the request that fired it,
    // and replayed unchanged as history after that.
    static std::pair<std::vector<std::string>, std::size_t> prompt_appended_skills(const nlohmann::json& input,
                                                                                   std::size_t appended)
    {
        std::pair<std::vector<std::string>, std::size_t> found;
        for (std::size_t i = input.size() - appended; i < input.size(); ++i) {
            if (const std::string skill = prompt_skill_of(input[i]); !skill.empty())
                found.first.push_back(skill);
            found.second += prompt_is_picture(input[i]) ? 1 : 0;
        }
        return found;
    }

    // "{{file/<name>}}" is the path of a model a step copied under that name;
    // "{{attachment}}" the id of the file the person last attached;
    // "{{result/<pointer>}}" is the last tool result in this request;
    // "{{workspace/sessionId}}", "{{workspace/revision}}", "{{workspace/plateId/N}}" (the Nth plate),
    // "{{workspace/activePlateId}}", "{{workspace/firstObjectId}}" (the
    // active plate's first object), "{{workspace/filamentPreset}}" and
    // "{{workspace/printerPreset}}" the project now; "{{object}}" the object
    // an "eachObject" answer is being read for, "{{plate}}" the plate an
    // "eachPlate" answer is being read for.
    nlohmann::json prompt_fill(const nlohmann::json& value, const nlohmann::json& body, const std::string& name)
    {
        using nlohmann::json;
        if (value.is_object() || value.is_array()) {
            json filled = value;
            for (auto& [key, item] : filled.items())
                item = prompt_fill(item, body, name);
            return filled;
        }
        if (!value.is_string())
            return value;
        const std::string text = value;
        if (text.size() < 5 || text.rfind("{{", 0) != 0 || text.compare(text.size() - 2, 2, "}}") != 0)
            return value;
        const std::string path = text.substr(2, text.size() - 4);
        if (path == "object" && !m_prompt_object.empty())
            return m_prompt_object;
        if (path == "plate" && !m_prompt_plate.empty())
            return m_prompt_plate;
        if (path.rfind("file/", 0) == 0)
            return prompt_model_path(path.substr(5));
        if (path == "attachment" && !m_prompt_attachment.empty())
            return m_prompt_attachment;
        if (path == "workspace/sessionId")
            return std::to_string(installed_shell()->workspace()->snapshot().session.value());
        if (path == "workspace/revision")
            return installed_shell()->workspace()->snapshot().revision;
        if (path == "workspace/filamentPreset")
            return installed_shell()->workspace()->snapshot().setup.filament_preset;
        if (path == "workspace/printerPreset")
            return installed_shell()->workspace()->snapshot().setup.printer_preset;
        if (path.rfind("workspace/plateId/", 0) == 0) {
            const auto plates = installed_shell()->workspace()->snapshot().plates;
            const std::size_t number = std::stoul(path.substr(18));
            if (number >= 1 && number <= plates.size())
                return std::to_string(plates[number - 1].id.value());
        }
        if (path == "workspace/activePlateId" || path == "workspace/firstObjectId")
            for (const auto& plate : installed_shell()->workspace()->snapshot().plates)
                if (plate.active && (path == "workspace/activePlateId" || !plate.objects.empty()))
                    return std::to_string(path == "workspace/activePlateId" ? plate.id.value() : plate.objects.front().id.value());
        if (path.rfind("result/", 0) == 0) {
            const json& input = body.at("input");
            for (auto item = input.rbegin(); item != input.rend(); ++item)
                if (item->value("type", "") == "function_call_output") {
                    const json output = json::parse(item->at("output").get<std::string>());
                    const json::json_pointer pointer(path.substr(6));
                    if (output.contains("result") && output["result"].contains(pointer))
                        return output["result"][pointer];
                    break;
                }
        }
        check(false, name + "_fills " + text);
        return value;
    }

    // Answers a held request with model output, as the service streams it.
    static void prompt_answer(HeldModelRequest& request, const nlohmann::json& output, const std::string& text)
    {
        using Event = Agent::AgentHttpEvent;
        const auto frame = [](const nlohmann::json& event) { return "event: message\ndata: " + event.dump() + "\n\n"; };
        if (!text.empty())
            request.answer(Event{Event::Kind::Data, frame({{"type", "response.output_text.delta"}, {"delta", text}}), {}, 0});
        request.answer(Event{Event::Kind::Data,
                             frame({{"type", "response.completed"}, {"response", {{"output", output}}}}), {}, 0});
        request.answer(Event{Event::Kind::Complete, {}, {}, 200});
    }

    // The next request of this turn the model is asked, past any chat title.
    std::optional<HeldModelRequest> prompt_next_request()
    {
        for (;;) {
            if (!wait_for([] { return !g_held_model_requests.empty(); }, std::chrono::seconds(120)))
                return std::nullopt;
            HeldModelRequest request = std::move(g_held_model_requests.front());
            g_held_model_requests.pop_front();
            if (request.body.contains("tools"))
                return request;
            prompt_answer(request, nlohmann::json::array({{{"type", "message"}, {"role", "assistant"},
                                                           {"content", nlohmann::json::array({{{"type", "output_text"},
                                                                                               {"text", "Fixture chat"}}})}}}),
                          "Fixture chat");
        }
    }

    std::string m_prompt_object;      // for "{{object}}"
    std::string m_prompt_plate;       // for "{{plate}}"
    std::string m_prompt_attachment;  // for "{{attachment}}"
    // Each chat's last request input this pass, by prompt_cache_key: what
    // the chat's next request repeats and appends to.
    std::map<std::string, nlohmann::json> m_prompt_chat_input;

    // The person attaches a copied model to the chat, as the composer's file
    // picker does; its id, once the app has stored it, or empty.
    std::string prompt_attach(const nlohmann::json& copy, const std::string& name)
    {
        if (!prompt_copy_model(copy, name))
            return {};
        std::ifstream file(prompt_model_path(copy.at("as").get<std::string>()), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        static int next = 0;
        const std::string client_id = "prompt-attachment-" + std::to_string(++next);
        Agent::AgentHost& host = project_host();
        host.on_page_message(nlohmann::json{{"protocol", Agent::Protocol::kName},
                                            {"version", Agent::Protocol::kVersion},
                                            {"id", "prompt-attach-" + std::to_string(next)},
                                            {"type", Agent::Protocol::kAttachFile},
                                            {"payload", {{"clientAttachmentId", client_id},
                                                         {"name", copy.at("as").get<std::string>()},
                                                         {"source", "picker"},
                                                         {"dataBase64", wxBase64Encode(bytes.data(), bytes.size()).utf8_string()}}}}
                                 .dump());
        const auto record = persistence().document().find_attachment_by_client_id(client_id);
        check(record.has_value() && record->kind == "model", name + "_model_attached");
        return record ? record->id : std::string();
    }

    // The answers' reads called after the kept request, in the same turn;
    // returns each with the result the app gave, as the model would read it.
    // A read marked "eachObject" is called once for every object on every
    // plate, and an "allSettings" entry with it once for every object; one
    // marked "eachPlate" once for every plate. A read whose result brings a
    // picture (view_render) keeps the result's text only.
    // An "allSettings" entry reads every setting of its scope:
    // the keys come from the app's own settings_search (an empty query lists
    // them all, page by page; those pages are not kept), then settings_get
    // reads them 32 at a time. With "keysOf" it reads, under its scope, the
    // keys of the scopes named, read before it, that are not its own: how
    // the app answers a name asked for under the wrong scope. The workspace block every result
    // carries is kept once, beside them, and left out of each result that
    // repeats it exactly.
    nlohmann::json prompt_answers(const std::string& name, HeldModelRequest request, const nlohmann::json& script_reads)
    {
        using nlohmann::json;
        json answers = json::array();
        int  calls   = 0;
        const json kept = request.body.at("input");
        // The turn the reads are made in, named by the message it answers.
        // Nothing in the app ends a turn while its reads go on, and the hold
        // keeps a slice the turn started from ending it early. A turn that
        // ended anyway fails the recording: the answers after it would
        // belong to another turn.
        const auto open_turn = [this]() -> std::string {
            const Agent::ProjectStateDocument& document = persistence().document();
            for (const Agent::ConversationMessage& message : document.messages(document.active_conversation_id()))
                if (message.role == Agent::MessageRole::Assistant && message.state == Agent::MessageState::Streaming)
                    return message.in_reply_to;
            return {};
        };
        const std::string turn = open_turn();
        check(!turn.empty(), name + "_turn_is_open");
        // One read in the turn; the result as the app gave it, or nothing.
        const auto call = [&](const std::string& tool, const json& arguments) -> std::optional<std::string> {
            const bool open = open_turn() == turn;
            check(open, name + "_turn_still_open_before_" + tool + "_" + std::to_string(calls));
            if (!open)
                return std::nullopt;
            const std::string call_id = "call_" + name + "_answer_" + std::to_string(++calls);
            prompt_answer(request, json::array({{{"type", "function_call"}, {"call_id", call_id}, {"name", tool},
                                                 {"arguments", arguments.dump()}}}), "");
            std::optional<HeldModelRequest> next = prompt_next_request();
            check(next.has_value(), name + "_answer_" + tool + "_returned");
            if (!next)
                return std::nullopt;
            request = std::move(*next);
            if (calls == 1) {
                // The next request repeats the kept one whole, its skill and
                // picture included, and appends neither again (see
                // prompt_appended_skills).
                const json& input = request.body.at("input");
                const bool repeats = input.size() >= kept.size() && std::equal(kept.begin(), kept.end(), input.begin());
                check(repeats, name + "_repeats_all_on_the_next_request");
                const auto [skills, pictures] = prompt_appended_skills(input, repeats ? input.size() - kept.size() : input.size());
                check(skills.empty() && pictures == 0, name + "_skill_and_picture_not_appended_on_the_next_request");
            }
            // The call's own result: a picture the call returned comes after
            // it, as a message of its own, and is not kept.
            const json& sent = request.body.at("input");
            const auto result = std::find_if(sent.rbegin(), sent.rend(), [&call_id](const json& item) {
                return item.value("type", "") == "function_call_output" && item.value("call_id", "") == call_id;
            });
            check(result != sent.rend(), name + "_answer_" + tool + "_has_its_result");
            if (result == sent.rend())
                return std::nullopt;
            const std::string output = result->at("output");
            const bool answered = json::parse(output).value("state", "") == "succeeded";
            check(answered, name + "_answer_" + tool + "_succeeded");
            return answered ? std::optional<std::string>(output) : std::nullopt;
        };
        std::map<std::string, std::vector<std::string>> scope_keys;
        bool ok = true;
        for (const json& read : script_reads) {
            if (!ok)
                break;
            std::vector<std::string> objects{std::string()};
            if (read.value("eachObject", false)) {
                objects.clear();
                for (const auto& plate : installed_shell()->workspace()->snapshot().plates)
                    for (const auto& object : plate.objects)
                        objects.push_back(std::to_string(object.id.value()));
            }
            if (read.value("eachPlate", false)) {
                for (const auto& plate : installed_shell()->workspace()->snapshot().plates) {
                    if (!ok)
                        break;
                    m_prompt_plate = std::to_string(plate.id.value());
                    const json arguments = prompt_fill(read.value("arguments", json::object()), request.body, name);
                    const std::optional<std::string> output = call(read.at("call"), arguments);
                    if ((ok = output.has_value()))
                        answers.push_back({{"tool", read.at("call")}, {"arguments", arguments}, {"output", *output}});
                }
                m_prompt_plate.clear();
                continue;
            }
            if (read.contains("allSettings")) {
                const std::string scope = read["allSettings"];
                for (const std::string& object : objects) {
                    if (!ok)
                        break;
                    m_prompt_object = object;
                    const json target = prompt_fill(read.value("target", json()), request.body, name);
                    std::vector<std::string> keys;
                    if (read.contains("keysOf")) {
                        const auto& own = scope_keys[scope];
                        for (const json& other : read["keysOf"])
                            for (const std::string& key : scope_keys[other.get<std::string>()])
                                if (std::find(own.begin(), own.end(), key) == own.end())
                                    keys.push_back(key);
                    } else if (scope_keys.count(scope)) {
                        keys = scope_keys[scope];  // every object of the scope has the same settings
                    } else {
                        std::string cursor;
                        do {
                            json search{{"scope", scope}, {"query", ""}, {"limit", 25}};
                            if (!target.is_null())
                                search["target"] = target;
                            if (!cursor.empty())
                                search["cursor"] = cursor;
                            const std::optional<std::string> page = call("settings_search", search);
                            if (!(ok = page.has_value()))
                                break;
                            const json result = json::parse(*page).at("result");
                            for (const json& item : result.at("items"))
                                keys.push_back(item.at("key"));
                            cursor = result.value("nextCursor", "");
                        } while (!cursor.empty());
                        scope_keys[scope] = keys;
                    }
                    for (std::size_t first = 0; ok && first < keys.size(); first += 32) {
                        json arguments{{"scope", scope},
                                       {"keys", std::vector<std::string>(keys.begin() + first, keys.begin() + std::min(keys.size(), first + 32))}};
                        if (!target.is_null())
                            arguments["target"] = target;
                        const std::optional<std::string> output = call("settings_get", arguments);
                        if ((ok = output.has_value()))
                            answers.push_back({{"tool", "settings_get"}, {"arguments", arguments}, {"output", *output}});
                    }
                    std::cerr << "HARNESS PROMPT " << name << " allSettings " << scope << (object.empty() ? "" : " " + object)
                              << (read.contains("keysOf") ? " (other scopes' keys)" : "") << " keys=" << keys.size() << '\n';
                }
                continue;
            }
            for (const std::string& object : objects) {
                m_prompt_object = object;
                const json arguments = prompt_fill(read.value("arguments", json::object()), request.body, name);
                const std::optional<std::string> output = call(read.at("call"), arguments);
                if (!(ok = output.has_value()))
                    break;
                answers.push_back({{"tool", read.at("call")}, {"arguments", arguments}, {"output", *output}});
            }
        }
        m_prompt_object.clear();
        prompt_answer(request, json::array(), "");
        wait_for([this] { return !g_held_model_requests.empty() || !project_host().busy(); }, std::chrono::seconds(10));
        json shared = json::object();
        for (json& answer : answers) {
            json output = json::parse(answer["output"].get<std::string>());
            const json block{{"workspace", output.value("workspace", json())}, {"workspaceRevision", output.value("workspaceRevision", json())}};
            if (shared.empty())
                shared = block;
            if (block != shared)
                continue;
            output.erase("workspace");
            output.erase("workspaceRevision");
            answer["output"] = output.dump();
            answer["sharedWorkspace"] = true;
        }
        return {{"reads", answers}, {"shared", shared}};
    }

    // One step of a conversation: what the person does, then the model's
    // scripted outputs, one per request the app sends, until they run out.
    // The record point numbered `target` is kept, with its answers, and ends
    // the conversation (2); otherwise 1, or 0 on a failure.
    int prompt_step(const std::string& name, const nlohmann::json& step, nlohmann::json& recorded,
                    const nlohmann::json& tools, const std::string& instructions, const nlohmann::json& reads,
                    int& point, int target)
    {
        using nlohmann::json;
        using namespace std::chrono_literals;
        Agent::AgentHost& host = project_host();
        const json        scripted = step.value("replies", json::array());
        std::deque<json>  replies(scripted.begin(), scripted.end());

        // A person answers seconds later, after OrcaSlicer has taken in the
        // last turn's changes: a filament switched by printer_setup leaves
        // the plate's slice current until Orca's scheduled update runs.
        wait_for([this] { return !m_plater->is_background_process_update_scheduled(); }, 5s);
        if (step.contains("copy"))
            prompt_copy_model(step["copy"], name);
        json attached = json::array();
        if (step.contains("attach")) {
            m_prompt_attachment = prompt_attach(step["attach"], name);
            if (!m_prompt_attachment.empty())
                attached.push_back(m_prompt_attachment);
        }
        if (step.contains("slice")) {
            // The person presses Slice (true) or Slice all ("all") in the
            // status row, and waits for whatever OrcaSlicer does with it.
            // Neither is enabled for a plate OrcaSlicer's check has refused;
            // Slice all slices plate by plate and is refused at such a plate.
            installed_shell()->status_row()->request_slice(step["slice"] == "all");
            wait_for([this] { return !m_plater->is_background_process_slicing(); }, 120s);
            const auto snapshot = installed_shell()->workspace()->snapshot();
            for (const auto& plate : snapshot.plates)
                std::cerr << "HARNESS PROMPT " << name << " pressed Slice: plate " << plate.id.value() << " sliced=" << plate.sliced << " failure='"
                              << (plate.slice_failure ? plate.slice_failure->message : std::string()) << "'\n";
        }
        if (step.contains("addPrinter")) {
            // A second saved printer from the selected system profile, as Home
            // adds one; adding selects it, so the first printer is selected
            // again.
            const std::string first = wxGetApp().preset_bundle->printers.get_edited_preset().name;
            const std::string added = Printers::add_named_printer(*m_plater, step["addPrinter"].get<std::string>(), {});
            check(!added.empty() && SetupCommands::select_printer_preset(*m_plater, first), name + "_added_printer");
            std::cerr << "HARNESS PROMPT " << name << " added printer '" << added << "', selected '"
                      << wxGetApp().preset_bundle->printers.get_edited_preset().name << "'\n";
        }
        if (step.contains("switch")) {
            // The person picks another printer or filament in the header,
            // which calls these, with setting changes unsaved. "*" picks the
            // first other visible profile. The test data dir has one printer
            // model installed, so a printer switch needs a step with
            // "addPrinter" first.
            PresetBundle&     bundle = *wxGetApp().preset_bundle;
            const json&       pick   = step["switch"];
            const bool        printer = pick.contains("printer");
            PresetCollection& presets = printer ? static_cast<PresetCollection&>(bundle.printers) : bundle.filaments;
            std::string       to      = pick.value(printer ? "printer" : "filament", "");
            if (to == "*")
                for (const Preset& preset : presets)
                    if (preset.is_visible && preset.is_compatible && !preset.is_default && preset.name != presets.get_edited_preset().name) {
                        to = preset.name;
                        break;
                    }
            std::cerr << "HARNESS PROMPT " << name << " switch " << (printer ? "printer" : "filament") << " from '"
                      << presets.get_edited_preset().name << "' to '" << to << "' printer_dirty=" << bundle.printers.current_is_dirty()
                      << " filament_dirty=" << bundle.filaments.current_is_dirty() << " process_dirty=" << bundle.prints.current_is_dirty()
                      << '\n';
            // Through the header's own menu, which also posts its line into
            // the chat: the printer menu when a printer is picked, the
            // filament menu when the person closes it.
            wxString row_name = wxString::FromUTF8(to);
            if (!printer)
                for (const auto& filament : SetupCommands::compatible_filaments())
                    if (filament.preset_name == to) row_name = filament.alias;
            StatusRow* header = installed_shell()->status_row();
            header->refresh();
            if (printer)
                header->open_printer_menu();
            else
                header->open_filament_menu();
            HeaderMenu* menu = visible_header_menu();
            wxWindow*   row  = menu == nullptr ? nullptr : wxWindow::FindWindowByName(row_name, menu);
            check(row != nullptr, name + "_menu_lists_the_profile");
            if (row != nullptr)
                click_row(menu, row);
            wxYield();
            if (HeaderMenu* open = visible_header_menu()) open->close();
            wxYield();
            wxYield();
            check(presets.get_edited_preset().name == to, name + "_switched");
            wait_for([this] { return !m_plater->is_background_process_update_scheduled(); }, 5s);
            std::cerr << "HARNESS PROMPT " << name << " after switch printer='" << bundle.printers.get_edited_preset().name << "' filament='"
                      << bundle.filaments.get_edited_preset().name << "' process='" << bundle.prints.get_edited_preset().name
                      << "' wall_loops=" << bundle.prints.get_edited_preset().config.opt_serialize("wall_loops")
                      << " nozzle_temperature=" << bundle.filaments.get_edited_preset().config.opt_serialize("nozzle_temperature")
                      << " dirty printer=" << bundle.printers.current_is_dirty() << " filament=" << bundle.filaments.current_is_dirty()
                      << " process=" << bundle.prints.current_is_dirty() << '\n';
        }
        if (step.contains("say")) {
            std::string said = step["say"];
            for (std::size_t at; (at = said.find("{{file/")) != std::string::npos;) {
                const std::size_t end = said.find("}}", at);
                said.replace(at, end + 2 - at, prompt_model_path(said.substr(at + 7, end - at - 7)));
            }
            static int next = 0;
            ++next;
            host.on_page_message(json{{"protocol", Agent::Protocol::kName},
                                      {"version", Agent::Protocol::kVersion},
                                      {"id", "prompt-" + std::to_string(next)},
                                      {"type", Agent::Protocol::kUserMessage},
                                      {"payload", {{"clientMessageId", "prompt-c-" + std::to_string(next)}, {"text", said},
                                                   {"attachmentIds", attached}}}}
                                     .dump());
        } else if (step.contains("issue")) {
            // A setting typed in by hand, the issue OrcaSlicer reports for
            // it, and a press of one of the issue's two buttons.
            prompt_hand_edit(step.at("set"));
            const std::string setting = step.at("set").begin().key();
            std::string       issue_id;
            wait_for([&] {
                issue_monitor().refresh_now();
                for (const auto& issue : issues().issues)
                    if (issues().checked && issue.source == PrintIssues::IssueSource::Validation && issue.setting == setting)
                        issue_id = issue.id;
                return !issue_id.empty();
            }, 30s);
            check(!issue_id.empty(), name + "_issue_reported");
            const std::string outcome = issue_id.empty() ? "" : installed_shell()->submit_issue(issue_id, step["issue"]).outcome;
            std::cerr << "HARNESS PROMPT " << name << " issue " << issue_id << " outcome=" << outcome << '\n';
            check(outcome == "started", name + "_issue_sent_to_the_chat");
        } else if (step.contains("drop")) {
            // A model with a name that says nothing about it, imported by the
            // person into an empty project.
            check(prompt_copy_model(json{{"from", step.at("model")}, {"as", step["drop"]}}, name), name + "_model_ready");
            check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_empty_project");
            m_plater->add_model(false, prompt_model_path(step["drop"]));
        } else if (step.contains("open")) {
            // A project someone saved with an author note in its description,
            // written by the app's own exporter, then opened.
            if (!m_plater->model().model_info)
                m_plater->model().model_info = std::make_shared<ModelInfo>();
            m_plater->model().model_info->description = step.value("description", "");
            const fs::path file = fs::path(data_dir()) / (step["open"].get<std::string>() + ".3mf");
            check(m_plater->export_3mf(file, SaveStrategy::SplitModel | SaveStrategy::ShareMesh | SaveStrategy::Silence) >= 0,
                  name + "_project_saved");
            check(m_plater->new_project(true, true) != wxID_CANCEL, name + "_saved_project_closed");
            m_plater->load_project(from_u8(file.string()), "-");
        }

        bool expect_failure = false;
        int  calls          = 0;
        for (;;) {
            // The chat title is asked for after a reply ends; no case reads it.
            wait_for([&] { return !g_held_model_requests.empty() || (replies.empty() && !host.busy()); }, 120s);
            if (g_held_model_requests.empty()) {
                if (!replies.empty()) {
                    const auto snapshot = installed_shell()->workspace()->snapshot();
                    std::cerr << "HARNESS PROMPT " << name << " waiting: slicing.running=" << snapshot.slicing.running
                              << " orca_slicing=" << m_plater->is_background_process_slicing();
                    for (const auto& plate : snapshot.plates)
                        std::cerr << " plate " << plate.id.value() << " active=" << plate.active << " sliced=" << plate.sliced;
                    issue_monitor().refresh_now();
                    for (const auto& issue : issues().issues)
                        std::cerr << " | issue " << issue.id << " '" << issue.message << "'";
                    for (const auto& activity : host.tools().activities())
                        std::cerr << " | " << activity.tool << '=' << Agent::tool_state_name(activity.state);
                    std::cerr << '\n';
                }
                break;
            }
            HeldModelRequest request = std::move(g_held_model_requests.front());
            g_held_model_requests.pop_front();
            if (!request.body.contains("tools")) {
                prompt_answer(request, json::array({{{"type", "message"}, {"role", "assistant"},
                                                     {"content", json::array({{{"type", "output_text"}, {"text", "Fixture chat"}}})}}}),
                              "Fixture chat");
                continue;
            }
            // A scripted slice_start's run is held until the request after
            // it is answered, its reads included when it is the point kept:
            // that request is where the model reads that the run goes on.
            // A slice_start that started no run has nothing to hold.
            const bool held_for_this = m_prompt_slice_hold->holding;
            if (held_for_this && !m_plater->is_background_process_slicing())
                m_prompt_slice_hold->release();
            // The run's progress shows in the slicing section, so the reads
            // wait until its work is done and only its end is held: the
            // percent they see is then the same however fast it got there.
            if (held_for_this && m_prompt_slice_hold->holding)
                check(wait_for([this] { return !m_prompt_slice_hold->held.empty(); }, 300s), "prompt_held_slice_finished_its_work");
            const json& input = request.body.at("input");
            // What this request appends to the chat's last one.
            json&             last     = m_prompt_chat_input[request.body.value("prompt_cache_key", "")];
            const bool        appends  = last.is_null() || (input.size() >= last.size() && std::equal(last.begin(), last.end(), input.begin()));
            const std::size_t appended = appends ? input.size() - (last.is_null() ? 0 : last.size()) : input.size();
            last                       = input;
            if (!input.empty() && input.back().value("type", "") == "function_call_output") {
                const json output = json::parse(input.back().at("output").get<std::string>());
                const std::string state = output.value("state", "");
                std::cerr << "HARNESS PROMPT " << name << " result state=" << state
                          << (output.contains("error") ? " error=" + output["error"].value("code", "") : std::string()) << '\n';
                check((state == "failed") == expect_failure && state != "running", name + "_call_" + std::to_string(calls) + "_outcome");
            }
            if (replies.empty()) {
                check(false, name + "_unscripted_request");
                prompt_answer(request, json::array(), "");
                continue;
            }
            const json reply = replies.front();
            replies.pop_front();
            if (reply.contains("set"))
                prompt_hand_edit(reply["set"]);
            if (reply.contains("record") && point++ == target) {
                // The suite sends its own copies; they must be what the app sends.
                const std::string case_name = reply["record"];
                // Every request of the project chat offers the same tools,
                // whatever its message attaches, then the provider's own
                // search, which the suite adds itself (web_search()).
                json offered = tools;
                offered.push_back(json{{"type", "web_search"}});
                check(request.body.at("tools") == offered, case_name + "_tools_match_project_tools_json");
                check(request.body.at("instructions") == instructions, case_name + "_instructions_are_the_page_prompt");
                json kept = request.body;
                kept.erase("tools");
                kept.erase("instructions");
                // Names this run's project and chat, which the suite's own
                // requests are not.
                kept.erase("prompt_cache_key");
                const std::size_t items = input.size();
                // A point marked "skill" is the request where the model first
                // reads about that skill's event: it appends that skill, and
                // the plate's picture for the file-loaded skill. No other
                // point appends a skill or a picture, though it may replay
                // one an earlier request appended (prompt_appended_skills),
                // and an import's point appends the file-loaded skill alone.
                const std::string wanted   = reply.value("skill", "");
                const bool        pictured = wanted == kPromptFileLoadedSkill;
                check(appends, case_name + "_appends_to_the_chats_last_request");
                const auto [skills, pictures] = prompt_appended_skills(input, appended);
                check(skills == (wanted.empty() ? std::vector<std::string>{} : std::vector<std::string>{wanted}) &&
                          pictures == (pictured ? 1u : 0u),
                      case_name + (wanted.empty() ? "_appends_no_skill" : "_appends_" + wanted));
                const json recorded_reads = prompt_answers(case_name, std::move(request), reads);
                m_prompt_slice_hold->release();
                const json& answers = recorded_reads["reads"];
                recorded[case_name] = {{"body", kept}, {"answers", answers}, {"sharedWorkspace", recorded_reads["shared"]},
                                       {"appended", appended}};
                std::cerr << "HARNESS PROMPT recorded " << case_name << " input_items=" << items
                          << " bytes=" << kept.dump().size() << " answers=" << answers.size()
                          << " answer_bytes=" << answers.dump().size() << '\n';
                return 2;
            }
            json output = json::array();
            std::string text;
            if (reply.contains("text")) {
                text = reply["text"];
                output.push_back({{"type", "message"}, {"role", "assistant"},
                                  {"content", json::array({{{"type", "output_text"}, {"text", text}}})}});
            }
            if (reply.contains("call")) {
                ++calls;
                // The form the app replays a call in; a live model's own item
                // id and status are not reproducible.
                output.push_back({{"type", "function_call"},
                                  {"call_id", "call_" + name + "_" + std::to_string(calls)},
                                  {"name", reply["call"]},
                                  {"arguments", prompt_fill(reply.value("arguments", json::object()), request.body, name).dump()}});
                expect_failure = reply.value("fails", false);
                std::cerr << "HARNESS PROMPT " << name << " call " << reply["call"].get<std::string>() << ' '
                          << output.back()["arguments"].get<std::string>() << '\n';
            }
            const bool starts_slice = reply.value("call", "") == "slice_start";
            if (starts_slice) {
                m_prompt_slice_hold->release();
                m_prompt_slice_hold->holding = true;
            }
            prompt_answer(request, output, text);
            if (held_for_this && !starts_slice)
                m_prompt_slice_hold->release();
        }
        check(replies.empty(), name + "_every_scripted_output_used");
        return replies.empty() ? 1 : 0;
    }

    void record_prompt_requests()
    {
        using nlohmann::json;
        m_state->deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
        m_prompt_slice_hold = std::make_unique<PromptSliceEndHold>();
        const auto read = [](const fs::path& path) {
            std::ifstream file(path.string(), std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        };
        const json script = json::parse(read(m_state->prompt_script), nullptr, false);
        const json tools  = json::parse(read(fs::path(JUSPRIN_SOURCE_DIR) / "tests/project_prompt/project_tools.json"), nullptr, false);
        std::string instructions =
            read(fs::path(JUSPRIN_SOURCE_DIR) / "src/slic3r/GUI/JusPrin/AgentUI/src/projectInstructions.fixture.txt");
        // A Windows checkout has CRLF; the page sends the prompt with LF.
        instructions.erase(std::remove(instructions.begin(), instructions.end(), '\r'), instructions.end());
        check(script.is_object() && script.contains("conversations"), "prompt_script_read");
        check(tools.is_array() && !instructions.empty(), "prompt_tools_and_instructions_read");
        for (const std::string& skill : prompt_skill_names())
            check(!prompt_skill_text(skill).empty(), "prompt_skill_text_read_" + skill);
        json recorded = json::object();
        const json reads = script.is_object() ? script.value("answers", json::array()) : json::array();
        bool ok = script.is_object() && tools.is_array();
        if (ok)
            for (const json& conversation : script["conversations"]) {
                const std::string name = conversation.at("name");
                int points = 0;
                for (const json& step : conversation.at("steps"))
                    for (const json& reply : step.value("replies", json::array()))
                        points += reply.contains("record") ? 1 : 0;
                // One pass per kept request: its answers end the conversation.
                for (int target = 0; ok && target < points; ++target) {
                    std::cerr << "HARNESS PROMPT conversation " << name << " point " << target << '\n';
                    if (!(ok = prompt_fixture(conversation.value("fixture", "plates"), name, conversation.value("plateType", ""))))
                        break;
                    m_prompt_chat_input.clear();
                    int point = 0, result = 1;
                    for (const json& step : conversation.at("steps"))
                        if (result == 1)
                            result = prompt_step(name, step, recorded, tools, instructions, reads, point, target);
                    check(result == 2, name + "_point_" + std::to_string(target) + "_kept");
                    ok = result == 2;
                }
                if (!ok)
                    break;
            }
        // The setting items of settings_get and settings_search results repeat
        // across reads and points: each distinct one is kept once, in
        // settingItems, and a result holds its index there instead.
        json items = json::array();
        std::map<std::string, std::size_t> index;
        for (auto& [case_name, kept] : recorded.items())
            for (json& answer : kept["answers"]) {
                if (answer["tool"] != "settings_get" && answer["tool"] != "settings_search")
                    continue;
                json output = json::parse(answer["output"].get<std::string>());
                for (const char* field : {"items", "unknownKeys"}) {
                    if (!output["result"].contains(field))
                        continue;
                    for (json& item : output["result"][field]) {
                        const auto [found, added] = index.emplace(item.dump(), items.size());
                        if (added)
                            items.push_back(item);
                        item = found->second;
                    }
                }
                answer["output"]       = output.dump();
                answer["settingItems"] = true;
            }
        m_prompt_slice_hold->release();
        m_prompt_slice_hold.reset();
        std::ofstream output(m_state->prompt_requests.string(), std::ios::binary);
        output << json{{"settingItems", items}, {"cases", recorded}}.dump(1) << '\n';
        check(output.good(), "prompt_requests_written");
        finish();
    }
