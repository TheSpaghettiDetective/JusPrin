// --model-edits-capture <output-directory>: the model edits the app guide's
// page "Changing a model's shape" describes, done the way the page tells a
// person to do them. Menu items are chosen from the 3D view's own menus, the
// size window is filled in and its OK pressed, the tools' own buttons are
// clicked with pointer events where ImGui draws them, and parts are picked
// by clicking them in the 3D view. Each result is read back from the model.
//
//   a hole: Add Negative Part › Cylinder, then Move's Position typed to 0
//   a shape: Add Part › Cube, and Add Primitive › Sphere on the empty plate
//   take one part out of another: Mesh Boolean's Difference, Delete input;
//     then Assemble on two objects
//   fewer triangles: Modify › Simplify Model, Apply
//   one part on another: a height typed under Move for an object on its own,
//     which drops back; then, once assembled, for the part, which stays up;
//     and Y opens the Assembly tool on the object
//   cut in two with pegs: Cut, Add connectors, a click on the cut face,
//     Confirm connectors, Perform cut
//
// Pictures: model-edits-*.png, from the 3D view's own pixels and from the
// Plates tab's own drawing; issues-dialog-<n>.png is the size window, from
// the screen.

    // The submenu or item named `path`, from `menu` down, chosen as a person
    // chooses it. Off Windows the handler is bound on the menu that holds the
    // item; on Windows on the window that shows it.
    bool pick_menu(wxMenu* menu, const std::vector<wxString>& path)
    {
        for (std::size_t at = 0; menu != nullptr && at < path.size(); ++at) {
            wxMenuItem* found = nullptr;
            for (wxMenuItem* item : menu->GetMenuItems())
                if (item->GetItemLabelText() == path[at]) {
                    found = item;
                    break;
                }
            if (found == nullptr) {
                std::cerr << "HARNESS MODEL EDITS no menu item '" << path[at].ToUTF8().data() << "'\n";
                return false;
            }
            if (at + 1 < path.size()) {
                menu = found->GetSubMenu();
                continue;
            }
            wxCommandEvent pick(wxEVT_MENU, found->GetId());
            pick.SetEventObject(menu);
            return menu->ProcessEvent(pick) || m_plater->GetEventHandler()->ProcessEvent(pick) ||
                   m_frame->GetEventHandler()->ProcessEvent(pick);
        }
        return false;
    }

    static void collect_size_inputs(wxWindow* window, std::vector<::TextInput*>& inputs, DialogButtons*& buttons)
    {
        for (wxWindow* child : window->GetChildren()) {
            if (auto* input = dynamic_cast<::TextInput*>(child)) {
                inputs.push_back(input);
                continue;
            }
            if (auto* found = dynamic_cast<DialogButtons*>(child))
                buttons = found;
            collect_size_inputs(child, inputs, buttons);
        }
    }

    // Answers the next size window with these values, typed in its fields in
    // order, and its OK button. The window reads and checks the values itself.
    void answer_size_window(const std::string& name, std::vector<std::string> values)
    {
        m_me_sized.reset();
        m_modal_gate = [this, name, values](wxDialog& dialog) {
            auto* window = dynamic_cast<PrimitiveSizeDialog*>(&dialog);
            if (window == nullptr)
                return true;
            std::vector<::TextInput*> inputs;
            DialogButtons*            buttons = nullptr;
            collect_size_inputs(window, inputs, buttons);
            check(inputs.size() == values.size(), name + "_size_window_asks_for_" + std::to_string(values.size()) + "_sizes");
            check(buttons != nullptr && buttons->GetOK() != nullptr, name + "_size_window_has_ok");
            if (inputs.size() != values.size() || buttons == nullptr || buttons->GetOK() == nullptr)
                return true;
            m_me_sized = window->GetTitle().ToUTF8().data();
            std::cerr << "HARNESS MODEL EDITS size window '" << *m_me_sized << "'\n";
            for (std::size_t i = 0; i < values.size(); ++i)
                inputs[i]->GetTextCtrl()->ChangeValue(wxString::FromUTF8(values[i]));
            // The next window's picture gets a name of its own.
            ++m_modals_answered;
            wxCommandEvent press(wxEVT_BUTTON, buttons->GetOK()->GetId());
            press.SetEventObject(buttons->GetOK());
            buttons->GetOK()->GetEventHandler()->ProcessEvent(press);
            return false;
        };
        answer_modals(wxID_CANCEL);
    }

    // A world point as the 3D view shows it, in the coordinates its mouse
    // events carry.
    wxPoint canvas_point_of(const Vec3d& world)
    {
        const Camera&         camera = m_plater->get_camera();
        const Eigen::Vector4d clip   = camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix() *
                                     Eigen::Vector4d(world.x(), world.y(), world.z(), 1.0);
        const Vec3d ndc   = clip.head<3>() / clip.w();
        const auto& view  = camera.get_viewport();
        const double x    = view[0] + (ndc.x() + 1.0) * 0.5 * view[2];
        const double y    = view[1] + (1.0 - ndc.y()) * 0.5 * view[3];
        const double scale = prepare_canvas().get_scale();
        return wxPoint(int(std::lround(x / scale)), int(std::lround(y / scale)));
    }

    void click_canvas_at(const wxPoint& at)
    {
        send_canvas_mouse(wxEVT_MOTION, at, false);
        prepare_canvas().render();
        send_canvas_mouse(wxEVT_LEFT_DOWN, at, true);
        prepare_canvas().render();
        send_canvas_mouse(wxEVT_LEFT_UP, at, false);
        prepare_canvas().render();
    }

    BoundingBoxf3 volume_world_box(std::size_t object, std::size_t volume)
    {
        const ModelObject* mo = m_plater->model().objects[object];
        return mo->volumes[volume]->mesh().transformed_bounding_box(mo->instances.front()->get_matrix() *
                                                                    mo->volumes[volume]->get_matrix());
    }

    static ImGuiWindow* imgui_window(const std::string& prefix)
    {
        for (ImGuiWindow* window : GImGui->Windows)
            if (window->Active && !window->Hidden && std::string(window->Name).rfind(prefix, 0) == 0)
                return window;
        return nullptr;
    }

    enum class ImGuiClick { NoWindow, NotFound, Clicked };

    // Presses the ImGui item `label` in the tool window whose name starts with
    // `window_prefix`, as a pointer does: ImGui keeps no item's rectangle
    // between frames, so the pointer is moved over the window until ImGui
    // reports that item under it, then pressed and released there.
    ImGuiClick click_imgui(const std::string& window_prefix, const std::string& label)
    {
        prepare_canvas().render();
        ImGuiWindow* window = imgui_window(window_prefix);
        if (window == nullptr) {
            std::cerr << "HARNESS MODEL EDITS no tool window '" << window_prefix << "'\n";
            return ImGuiClick::NoWindow;
        }
        const ImGuiID id    = ImHashStr(label.c_str(), 0, window->IDStack.back());
        const ImRect  rect  = window->Rect();
        const double  scale = prepare_canvas().get_scale();
        for (float y = rect.Max.y - 2.f; y > rect.Min.y; y -= float(6. * scale))
            for (float x = rect.Min.x + 4.f; x < rect.Max.x; x += float(16. * scale)) {
                const wxPoint at(int(x / scale), int(y / scale));
                send_canvas_mouse(wxEVT_MOTION, at, false);
                prepare_canvas().render();
                if (GImGui->HoveredId != id)
                    continue;
                send_canvas_mouse(wxEVT_LEFT_DOWN, at, true);
                prepare_canvas().render();
                send_canvas_mouse(wxEVT_LEFT_UP, at, false);
                prepare_canvas().render();
                return ImGuiClick::Clicked;
            }
        std::cerr << "HARNESS MODEL EDITS '" << label << "' is not in the tool window '" << window_prefix << "'\n";
        return ImGuiClick::NotFound;
    }

    // The indices of the object's volumes of this type, in the order the
    // object keeps them: the app sorts parts before negative parts.
    std::vector<std::size_t> volumes_of(std::size_t object, ModelVolumeType type)
    {
        std::vector<std::size_t> found;
        const auto& volumes = m_plater->model().objects[object]->volumes;
        for (std::size_t i = 0; i < volumes.size(); ++i)
            if (volumes[i]->type() == type)
                found.push_back(i);
        return found;
    }

    int count_volumes(std::size_t object, ModelVolumeType type)
    {
        int count = 0;
        for (const ModelVolume* volume : m_plater->model().objects[object]->volumes)
            count += volume->type() == type;
        return count;
    }

    void begin_model_edits()
    {
        check(m_plater->new_project(true, true) != wxID_CANCEL, "me_new_project");
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        check(m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                                   LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence, false)
                      .size() == 1,
              "me_cube_loaded");
        check(m_plater->get_partplate_list().get_plate(0)->add_instance(0, 0, true) == 0, "me_cube_on_the_plate");
        m_plater->canvas3D()->reload_scene(true, true);
        if (installed_shell()->is_left_pane_collapsed())
            installed_shell()->toggle_left_pane();
        // Never ask whether to keep a primitive's size: the window is on by default.
        wxGetApp().app_config->set_bool("enable_primitive_size_dialog", true);
        wait_until_settled("me_fixture_settled", [self = shared_from_this()] { self->model_edits_hole(); });
    }

    // A hole: a negative cylinder through the middle of the cube.
    // Selects an object as a click on it does, once the 3D view can show it
    // selected: right after a load or an edit it may not have it yet.
    void select_then(std::size_t object, const std::string& name, std::function<void()> then)
    {
        wait_until([this, object] { return m_plater->select_object(object); }, name, [self = shared_from_this(), then] {
            wxGetApp().obj_list()->update_selections();
            self->wait_until_settled("me_selection_settled", then);
        });
    }

    void model_edits_hole()
    {
        select_then(0, "me_hole_object_selected", [self = shared_from_this()] { self->model_edits_hole_selected(); });
    }

    void model_edits_hole_selected()
    {
        answer_size_window("hole", {"5", "30"});
        check(pick_menu(m_plater->object_menu(), {_L("Add Negative Part"), _L("Cylinder")}), "me_add_negative_cylinder_chosen");
        stop_answering_modals();
        check(m_me_sized == into_u8(_L("Cylinder")), "me_cylinder_size_window_shown");
        const ModelObject* mo = m_plater->model().objects.front();
        check(mo->volumes.size() == 2 && count_volumes(0, ModelVolumeType::NEGATIVE_VOLUME) == 1, "me_negative_part_added");
        if (mo->volumes.size() != 2) {
            finish();
            return;
        }
        const Vec3d size = volume_world_box(0, volumes_of(0, ModelVolumeType::NEGATIVE_VOLUME).front()).size();
        check(std::abs(size.x() - 5.) < 0.1 && std::abs(size.z() - 30.) < 0.1, "me_negative_part_has_the_typed_size");
        wait_until_settled("me_hole_added_settled", [self = shared_from_this()] {
            const Selection& selection = self->prepare_canvas().get_selection();
            self->check(selection.get_volume_idxs().size() == 1 &&
                            selection.get_first_volume()->volume_idx() ==
                                int(self->volumes_of(0, ModelVolumeType::NEGATIVE_VOLUME).front()),
                        "me_negative_part_is_selected");
            self->press_canvas_char('m');
            self->wait_until_settled("me_hole_move_open", [self] {
                self->check(self->open_tool() == GLGizmosManager::Move, "me_m_opens_move_on_the_part");
                self->type_into_field("##position_x", "0");
                self->type_into_field("##position_y", "0");
                self->type_into_field("##position_z", "0");
                self->wait_until_settled("me_hole_moved", [self] { self->model_edits_hole_moved(); });
            });
        });
    }

    void model_edits_hole_moved()
    {
        const BoundingBoxf3 box = volume_world_box(0, 0),
                            hole = volume_world_box(0, volumes_of(0, ModelVolumeType::NEGATIVE_VOLUME).front());
        std::cerr << "HARNESS MODEL EDITS hole centre=(" << hole.center().x() << ", " << hole.center().y() << ", "
                  << hole.center().z() << ") box centre=(" << box.center().x() << ", " << box.center().y() << ", "
                  << box.center().z() << ")\n";
        check((hole.center() - box.center()).norm() < 0.01, "me_position_zero_centres_the_hole_in_the_object");
        prepare_canvas().zoom_to_selection();
        check(write_canvas_pixels("model-edits-hole-move"), "me_captured_hole_move");
        LeftPane* pane = installed_shell()->left_pane();
        bool listed = false;
        for (const PaneRow& row : pane->rows())
            listed = listed || (row.kind == PaneRow::Kind::Volume && row.selected);
        check(listed, "me_plates_tab_lists_the_selected_negative_part");
        save_pane("model-edits-hole-parts", pane->snapshot());
        press_canvas_char('m');
        wait_until_settled("me_hole_move_closed", [self = shared_from_this()] { self->model_edits_add_part(); });
    }

    // A shape: a cube added to the object as a part, and a sphere added to the plate.
    void model_edits_add_part()
    {
        select_then(0, "me_add_part_object_selected", [self = shared_from_this()] { self->model_edits_add_part_selected(); });
    }

    void model_edits_add_part_selected()
    {
        answer_size_window("cube", {"10", "10", "10"});
        check(pick_menu(m_plater->object_menu(), {_L("Add Part"), _L("Cube")}), "me_add_part_cube_chosen");
        stop_answering_modals();
        check(m_me_sized == into_u8(_L("Cube")), "me_cube_size_window_shown");
        check(m_plater->model().objects.front()->volumes.size() == 3 && count_volumes(0, ModelVolumeType::MODEL_PART) == 2,
              "me_cube_part_added");
        if (m_plater->model().objects.front()->volumes.size() == 3) {
            const Vec3d size = volume_world_box(0, volumes_of(0, ModelVolumeType::MODEL_PART).back()).size();
            std::cerr << "HARNESS MODEL EDITS cube part size=(" << size.x() << ", " << size.y() << ", " << size.z() << ")\n";
            check(std::abs(size.x() - 10.) < 0.1 && std::abs(size.z() - 10.) < 0.1, "me_cube_part_has_the_typed_size");
        }
        // Add Primitive adds nothing while something is selected: a right-click
        // on an empty part of the plate clears the selection first.
        m_plater->deselect_all();
        wxGetApp().obj_list()->update_selections();
        answer_size_window("sphere", {"15"});
        check(pick_menu(m_plater->default_menu(), {_L("Add Primitive"), _L("Sphere")}), "me_add_primitive_sphere_chosen");
        stop_answering_modals();
        check(m_plater->model().objects.size() == 2, "me_add_primitive_adds_an_object");
        wait_until_settled("me_shapes_added_settled", [self = shared_from_this()] { self->model_edits_boolean(); });
    }

    // Take the cube part out of the box: Mesh Boolean, Difference.
    void model_edits_boolean()
    {
        select_then(0, "me_boolean_object_selected", [self = shared_from_this()] {
            self->prepare_canvas().zoom_to_selection();
            self->press_canvas_char('b');
            self->wait_until_settled("me_boolean_open", [self] { self->model_edits_boolean_open(); });
        });
    }

    void report_tool(const char* after)
    {
        std::cerr << "HARNESS MODEL EDITS after " << after << ": tool=" << int(open_tool())
                  << " single_volume=" << prepare_canvas().get_selection().is_single_volume()
                  << " full_instance=" << prepare_canvas().get_selection().is_single_full_instance() << '\n';
    }

    void model_edits_boolean_open()
    {
        {
            auto self = shared_from_this();
            self->check(self->open_tool() == GLGizmosManager::MeshBoolean, "me_b_opens_mesh_boolean");
            self->check(self->click_imgui("MeshBoolean", into_u8(_L("Difference"))) == ImGuiClick::Clicked,
                        "me_difference_tab_clicked");
            // The part to subtract from, then the part to subtract, clicked
            // where nothing else is in front of them: the box's far left
            // corner of its top, the cube's corner outside the box.
            const std::vector<std::size_t> parts = self->volumes_of(0, ModelVolumeType::MODEL_PART);
            const BoundingBoxf3 box = self->volume_world_box(0, parts.front()), cube = self->volume_world_box(0, parts.back());
            const wxPoint first  = self->canvas_point_of(Vec3d(box.min.x() + 3., box.max.y() - 3., box.max.z()));
            const wxPoint second = self->canvas_point_of(Vec3d(cube.max.x() - 1., cube.min.y() + 1., cube.max.z()));
            std::cerr << "HARNESS MODEL EDITS boolean clicks at (" << first.x << ", " << first.y << ") and (" << second.x
                      << ", " << second.y << ") on a canvas of " << self->prepare_canvas().get_canvas_size().get_width()
                      << "x" << self->prepare_canvas().get_canvas_size().get_height() << " scale "
                      << self->prepare_canvas().get_scale() << '\n';
            self->report_tool("difference tab");
            self->click_canvas_at(first);
            self->report_tool("first click");
            self->click_canvas_at(second);
            self->report_tool("second click");
            self->check(self->click_imgui("MeshBoolean", into_u8(_L("Delete input"))) == ImGuiClick::Clicked,
                        "me_delete_input_ticked");
            self->check(self->write_canvas_pixels("model-edits-boolean"), "me_captured_boolean");
            const auto pressed = self->click_imgui("MeshBoolean", into_u8(_L("Difference")) + "##btn");
            self->check(pressed == ImGuiClick::Clicked, "me_difference_pressed");
            self->wait_until_settled("me_boolean_done", [self] {
                const ModelObject* mo = self->m_plater->model().objects.front();
                bool result = false;
                for (const ModelVolume* volume : mo->volumes)
                    result = result || volume->name.find(" - difference") != std::string::npos;
                self->check(result, "me_difference_makes_a_new_part");
                self->check(count_volumes_of(mo, ModelVolumeType::MODEL_PART) == 1, "me_delete_input_removes_the_cube_part");
                self->press_canvas_char('b');
                self->wait_until_settled("me_boolean_closed", [self] { self->model_edits_simplify(); });
            });
        }
    }

    static int count_volumes_of(const ModelObject* mo, ModelVolumeType type)
    {
        int count = 0;
        for (const ModelVolume* volume : mo->volumes)
            count += volume->type() == type;
        return count;
    }

    // Fewer triangles: the sphere, simplified from its object menu.
    void model_edits_simplify()
    {
        check(m_plater->model().objects.size() == 2, "me_simplify_has_the_sphere");
        if (m_plater->model().objects.size() != 2) {
            finish();
            return;
        }
        select_then(1, "me_simplify_object_selected", [self = shared_from_this()] { self->model_edits_simplify_selected(); });
    }

    void model_edits_simplify_selected()
    {
        prepare_canvas().zoom_to_selection();
        m_me_triangles = m_plater->model().objects[1]->volumes.front()->mesh().its.indices.size();
        check(pick_menu(m_plater->object_menu(), {_L("Modify"), _L("Simplify Model")}), "me_simplify_model_chosen");
        wait_until_settled("me_simplify_open", [self = shared_from_this()] {
            self->check(self->open_tool() == GLGizmosManager::Simplify, "me_simplify_model_opens_simplify");
            self->m_me_tries = 0;
            if (!self->m_me_retry_bound) {
                self->m_me_retry.Bind(wxEVT_TIMER, [self](wxTimerEvent&) { self->model_edits_simplify_apply(); });
                self->m_me_retry_bound = true;
            }
            self->model_edits_simplify_apply();
        });
    }

    // Apply is greyed out while the preview is being worked out.
    void model_edits_simplify_apply()
    {
        const ImGuiClick pressed = click_imgui(into_u8(_L("Simplify")), into_u8(_L("Apply")));
        // A greyed-out item is never under the pointer for ImGui, so it is
        // not found until the preview is ready: try again a second later.
        if (pressed != ImGuiClick::Clicked && ++m_me_tries < 20) {
            m_me_retry.StartOnce(1000);
            return;
        }
        check(pressed == ImGuiClick::Clicked, "me_simplify_apply_pressed");
        wait_until_settled("me_simplify_applied", [self = shared_from_this()] {
            const std::size_t after = self->m_plater->model().objects[1]->volumes.front()->mesh().its.indices.size();
            std::cerr << "HARNESS MODEL EDITS triangles before=" << self->m_me_triangles << " after=" << after << '\n';
            self->check(after < self->m_me_triangles, "me_apply_leaves_fewer_triangles");
            self->check(self->open_tool() == GLGizmosManager::Undefined, "me_apply_closes_simplify");
            self->model_edits_drop_back();
        });
    }

    // A height typed under Move for an object on its own: the app drops it
    // back onto the plate.
    void model_edits_drop_back()
    {
        m_me_sphere_name = m_plater->model().objects[1]->volumes.front()->name;
        select_then(1, "me_drop_back_object_selected", [self = shared_from_this()] {
            self->press_canvas_char('m');
            self->wait_until_settled("me_drop_back_move_open", [self] {
                self->check(self->open_tool() == GLGizmosManager::Move, "me_m_opens_move_on_the_object");
                self->type_into_field("##position_z", "30");
                self->wait_until_settled("me_drop_back_typed", [self] {
                    const double bottom = self->m_plater->model().objects[1]->instance_bounding_box(0).min.z();
                    std::cerr << "HARNESS MODEL EDITS separate object bottom after typing 30: " << bottom << '\n';
                    self->check(std::abs(bottom) < 0.01, "me_typed_height_drops_a_separate_object_back");
                    self->press_canvas_char('m');
                    self->wait_until_settled("me_drop_back_move_closed", [self] { self->model_edits_assemble(); });
                });
            });
        });
    }

    // Two objects made into one, so Mesh Boolean can use them.
    void model_edits_assemble()
    {
        m_plater->select_all();
        wxGetApp().obj_list()->update_selections();
        check(prepare_canvas().get_selection().is_multiple_full_object(), "me_both_objects_selected");
        wxMenu* menu = m_plater->multi_selection_menu();
        check(menu != nullptr && pick_menu(menu, {_L("Assemble")}), "me_assemble_chosen");
        wait_until_settled("me_assembled", [self = shared_from_this()] {
            self->check(self->m_plater->model().objects.size() == 1, "me_assemble_makes_one_object");
            self->check(self->m_plater->model().objects.front()->volumes.size() >= 3, "me_assembled_object_holds_the_parts");
            self->model_edits_stack();
        });
    }

    // The sphere, now a part of the assembled object, clicked in the Plates
    // tab and lifted with Move onto the top of the box.
    void model_edits_stack()
    {
        const ModelObject* mo = m_plater->model().objects.front();
        m_me_sphere = mo->volumes.size();
        m_me_box    = mo->volumes.size();
        for (std::size_t i = 0; i < mo->volumes.size(); ++i)
            if (mo->volumes[i]->is_model_part())
                (mo->volumes[i]->name == m_me_sphere_name ? m_me_sphere : m_me_box) = i;
        check(m_me_sphere < mo->volumes.size() && m_me_box < mo->volumes.size(), "me_assembled_object_has_the_sphere_and_the_box");
        if (m_me_sphere >= mo->volumes.size() || m_me_box >= mo->volumes.size()) {
            finish();
            return;
        }
        LeftPane* pane = installed_shell()->left_pane();
        const auto find_row = [pane](PaneRow::Kind kind, const std::string& name) -> std::optional<PaneRow> {
            pane->refresh_from_workspace();
            pane->snapshot();
            for (const PaneRow& row : pane->rows())
                if (row.kind == kind && (name.empty() || row.name == name))
                    return row;
            return std::nullopt;
        };
        if (!find_row(PaneRow::Kind::Volume, m_me_sphere_name))
            if (const auto object = find_row(PaneRow::Kind::Object, {}); object && !object->expanded)
                pane->toggle_row(*object);
        const auto part = find_row(PaneRow::Kind::Volume, m_me_sphere_name);
        check(part.has_value(), "me_plates_tab_lists_the_sphere_part");
        if (!part) {
            finish();
            return;
        }
        pane->activate_row(*part);
        wait_until_settled("me_stack_part_selected", [self = shared_from_this()] {
            const Selection& selection = self->prepare_canvas().get_selection();
            self->check(selection.is_single_volume() && selection.get_first_volume()->volume_idx() == int(self->m_me_sphere),
                        "me_plates_tab_click_selects_the_part");
            self->press_canvas_char('m');
            self->wait_until_settled("me_stack_move_open", [self] {
                self->check(self->open_tool() == GLGizmosManager::Move, "me_m_opens_move_on_the_sphere");
                const ModelObject* mo     = self->m_plater->model().objects.front();
                const double       lift   = self->volume_world_box(0, self->m_me_box).max.z() -
                                    self->volume_world_box(0, self->m_me_sphere).min.z();
                const double       target = mo->volumes[self->m_me_sphere]->get_offset().z() + lift;
                char               typed[32];
                std::snprintf(typed, sizeof(typed), "%.2f", target);
                std::cerr << "HARNESS MODEL EDITS sphere lifted by " << lift << ", Z typed " << typed << '\n';
                self->type_into_field("##position_z", typed);
                self->wait_until_settled("me_stack_typed", [self] { self->model_edits_stacked(); });
            });
        });
    }

    void model_edits_stacked()
    {
        const BoundingBoxf3 box = volume_world_box(0, m_me_box), sphere = volume_world_box(0, m_me_sphere);
        std::cerr << "HARNESS MODEL EDITS box top=" << box.max.z() << " sphere bottom=" << sphere.min.z() << '\n';
        check(std::abs(sphere.min.z() - box.max.z()) < 0.05, "me_typed_height_stacks_the_part_on_the_other");
        check(std::abs(m_plater->model().objects.front()->instance_bounding_box(0).min.z()) < 0.01,
              "me_stacked_object_stays_on_the_plate");
        BoundingBoxf3 both = m_plater->model().objects.front()->instance_bounding_box(0);
        both.offset(10.);
        // From the front, where the height between the parts shows.
        prepare_canvas().select_view("front");
        prepare_canvas().zoom_to_box(both);
        check(write_canvas_pixels("model-edits-stacked"), "me_captured_stacked");
        prepare_canvas().select_view("iso");
        press_canvas_char('m');
        wait_until_settled("me_stack_move_closed", [self = shared_from_this()] {
            self->select_then(0, "me_assembly_object_selected", [self] {
                self->press_canvas_char('y');
                self->wait_until_settled("me_assembly_open", [self] {
                    self->check(self->open_tool() == GLGizmosManager::Assembly, "me_y_opens_the_assembly_tool");
                    self->press_canvas_char('y');
                    self->wait_until_settled("me_assembly_closed", [self] { self->model_edits_cut(); });
                });
            });
        });
    }

    // Cut a fresh cube in two with pegs.
    void model_edits_cut()
    {
        const std::string cube = std::string(JUSPRIN_SOURCE_DIR) + "/tests/data/test_stl/ASCII/20mmbox-LF.stl";
        const std::vector<size_t> loaded = m_plater->load_files(std::vector<boost::filesystem::path>{cube},
                                                                LoadStrategy::LoadModel | LoadStrategy::AddDefaultInstances |
                                                                    LoadStrategy::Silence,
                                                                false);
        check(loaded.size() == 1, "me_cut_cube_loaded");
        m_me_cut_object = m_plater->model().objects.size() - 1;
        wait_until_settled("me_cut_cube_settled", [self = shared_from_this()] {
            self->select_then(self->m_me_cut_object, "me_cut_object_selected", [self] { self->model_edits_cut_selected(); });
        });
    }

    void model_edits_cut_selected()
    {
        {
            auto self = shared_from_this();
            self->prepare_canvas().zoom_to_selection();
            self->press_canvas_char('c');
            self->wait_until_settled("me_cut_open", [self] {
                self->check(self->open_tool() == GLGizmosManager::Cut, "me_c_opens_cut");
                const std::string cut = self->prepare_canvas().get_gizmos_manager().get_current()->get_name();
                self->m_me_cut_window = cut;
                self->check(self->click_imgui(cut, into_u8(_L("Add connectors"))) == ImGuiClick::Clicked,
                            "me_add_connectors_pressed");
                self->wait_until_settled("me_connectors_mode", [self] { self->model_edits_place_connector(); });
            });
        }
    }

    void model_edits_place_connector()
    {
        const BoundingBoxf3 box = volume_world_box(m_me_cut_object, 0);
        const Vec3d centre = box.center();
        click_canvas_at(canvas_point_of(centre));
        check(write_canvas_pixels("model-edits-connectors"), "me_captured_connectors");
        check(click_imgui(m_me_cut_window, into_u8(_L("Confirm connectors"))) == ImGuiClick::Clicked, "me_confirm_connectors_pressed");
        wait_until_settled("me_connectors_confirmed", [self = shared_from_this()] {
            self->check(self->write_canvas_pixels("model-edits-cut"), "me_captured_cut");
            const std::size_t objects = self->m_plater->model().objects.size();
            self->check(self->click_imgui(self->m_me_cut_window, into_u8(_L("Perform cut"))) == ImGuiClick::Clicked,
                        "me_perform_cut_pressed");
            self->wait_until_settled("me_cut_done", [self, objects] {
                const auto& model = self->m_plater->model();
                self->check(model.objects.size() == objects + 1, "me_cut_makes_two_objects");
                int holes = 0, pegs = 0;
                for (const ModelObject* mo : model.objects)
                    for (const ModelVolume* volume : mo->volumes)
                        if (volume->cut_info.is_connector) {
                            holes += volume->is_negative_volume();
                            pegs += volume->is_model_part();
                        }
                std::cerr << "HARNESS MODEL EDITS connector holes=" << holes << " pegs=" << pegs << '\n';
                self->check(holes >= 1 && pegs >= 1, "me_cut_leaves_a_peg_and_its_hole");
                self->finish();
            });
        });
    }

    std::optional<std::string> m_me_sized;
    std::size_t                m_me_triangles{0};
    int                        m_me_tries{0};
    std::size_t                m_me_cut_object{0};
    std::string                m_me_sphere_name;
    std::size_t                m_me_sphere{0};
    std::size_t                m_me_box{0};
    std::string                m_me_cut_window;
    wxTimer                    m_me_retry;
    bool                       m_me_retry_bound{false};
