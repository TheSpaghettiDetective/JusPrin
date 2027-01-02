// Region annotations against the live Orca model: resolving a request into a
// record, generating its artifacts (support and seam paint, support blockers
// and enforcers, modifier volumes, object overrides), removing them, and
// checking whether a stored record still matches the model; and the shapes
// object_add_shape adds as solid or negative parts, on the same volume path.

#include "OrcaWorkspaceAdapter.hpp"
#include "OrcaGeometry.hpp"
#include "OrcaSettingDefinitions.hpp"
#include "OrcaSettings.hpp"
#include "Regions.hpp"
#include "SettingsSupport.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Measure.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <wx/thread.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

namespace Slic3r::GUI::JusPrin::Workspace {
namespace {

// A painted facet's state, read without the GUI's selector. The original
// facets are the first entries of the selector's triangle list.
class PaintReader : public TriangleSelector
{
public:
    using TriangleSelector::TriangleSelector;
    bool painted(int facet, EnforcerBlockerType state) const
    {
        if (facet < 0 || facet >= static_cast<int>(m_triangles.size()))
            return false;
        const Triangle& triangle = m_triangles[facet];
        return triangle.valid() && !triangle.is_split() && triangle.get_state() == state;
    }
};

std::vector<std::size_t> part_facets(const ModelObject& object)
{
    std::vector<std::size_t> counts;
    for (const ModelVolume* part : model_parts(object))
        counts.push_back(part->mesh().facets_count());
    return counts;
}

FacetsAnnotation& paint_layer(ModelVolume& part, const std::string& target)
{
    return target == "support" ? part.supported_facets : target == "seam" ? part.seam_facets : part.mmu_segmentation_facets;
}

EnforcerBlockerType paint_state(const std::string& state)
{
    if (state == "enforcer")
        return EnforcerBlockerType::ENFORCER;
    if (state == "blocker")
        return EnforcerBlockerType::BLOCKER;
    return static_cast<EnforcerBlockerType>(std::stoi(state));
}

ModelVolumeType volume_type(const std::string& target)
{
    return target == "support_blocker"  ? ModelVolumeType::SUPPORT_BLOCKER :
           target == "support_enforcer" ? ModelVolumeType::SUPPORT_ENFORCER :
           target == "part"             ? ModelVolumeType::MODEL_PART :
           target == "negative_part"    ? ModelVolumeType::NEGATIVE_VOLUME : ModelVolumeType::PARAMETER_MODIFIER;
}

// A volume made from a primitive mesh given in the object's frame, kept where
// it is placed, with an extruder of its own as the object list gives one.
ModelVolume& add_primitive_volume(ModelObject& object, TriangleMesh&& mesh, ModelVolumeType type, const std::string& name, int extruder)
{
    ModelVolume* volume = object.add_volume(std::move(mesh), type);
    volume->name        = name;
    volume->config.set_key_value("extruder", new ConfigOptionInt(extruder));
    return *volume;
}

// After objects' volumes changed: the object list, the scene and the print
// follow, and the crash backup's per-object mesh file is written again (paint
// lives there, as in Orca's paint tools).
void refresh_objects(Plater& plater, const std::set<std::size_t>& touched)
{
    Model&      model = plater.model();
    ObjectList* list  = wxGetApp().obj_list();
    for (std::size_t index : touched) {
        if (list) {
            list->add_volumes_to_object_in_list(index);
            list->object_config_options_changed({model.objects[index], nullptr});
            list->update_info_items(index);
        }
        plater.changed_object(static_cast<int>(index));
        Slic3r::save_object_mesh(*model.objects[index]);
    }
    plater.notify_project_state_changed(ProjectStateChangeReason::Objects);
}

int find_volume(const ModelObject& object, const RegionArtifact& artifact)
{
    for (std::size_t index = 0; index < object.volumes.size(); ++index)
        if (object.volumes[index]->name == artifact.name && object.volumes[index]->type() == volume_type(artifact.target))
            return static_cast<int>(index);
    return -1;
}

} // namespace

std::optional<std::size_t> OrcaWorkspaceAdapter::region_object(const RegionRecord& record) const
{
    const Model& model = m_plater.model();
    std::optional<std::size_t> by_name;
    for (std::size_t index = 0; index < model.objects.size(); ++index) {
        const ModelObject& object = *model.objects[index];
        if (part_facets(object) != record.part_facets)
            continue;
        if (record.session == m_session.value() && object.id().id == record.object)
            return index;
        if (!by_name && object.name == record.object_name)
            by_name = index;
    }
    return by_name;
}

CommandResult OrcaWorkspaceAdapter::plan_regions(const std::vector<RegionRequest>& requests, const std::vector<RegionRecord>& stored,
                                                 std::vector<RegionRecord>& planned) const
{
    wxASSERT(wxIsMainThread());
    planned.clear();
    if (requests.empty() || requests.size() > kRegionLimit)
        return CommandResult::failure(WorkspaceError::InvalidArgument, "Annotate 1 to 32 regions at a time");
    const Model& model = m_plater.model();
    std::set<std::string> seen;
    for (const RegionRequest& request : requests) {
        const RegionRecord* existing = nullptr;
        if (!request.region_id.empty()) {
            for (const RegionRecord& record : stored)
                if (record.id == request.region_id)
                    existing = &record;
            if (existing == nullptr)
                return CommandResult::failure(WorkspaceError::NotFound,
                                              "There is no region " + request.region_id + "; read object_analyze's regions section");
            if (!seen.insert(request.region_id).second)
                return CommandResult::failure(WorkspaceError::InvalidArgument, "Region " + request.region_id + " is named twice");
        }
        RegionRecord record;
        record.kind = request.kind.empty() && existing ? existing->kind : request.kind;
        if (!region_kind(record.kind))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "\"" + record.kind + "\" is not a region kind");
        const std::string geometry_type = request.geometry ? request.geometry->type : existing ? existing->geometry.type : std::string();
        if (!geometry_type.empty() && !region_kind_accepts(record.kind, geometry_type))
            return CommandResult::failure(WorkspaceError::InvalidArgument, "A " + record.kind + " region cannot be a " + geometry_type);

        std::optional<std::size_t> index;
        if (request.object) {
            const auto resolved = resolve(*request.object);
            if (!resolved)
                return id_error(*request.object);
            index = resolved->index;
        } else if (existing) {
            index = region_object(*existing);
            if (!index)
                return CommandResult::failure(WorkspaceError::StaleId,
                                              "Region " + existing->id + "'s object is not in the project; annotate it again with an objectId");
        } else {
            return CommandResult::failure(WorkspaceError::InvalidArgument, "A new region needs an objectId");
        }
        const ModelObject& object = *model.objects[*index];
        const auto         parts  = model_parts(object);
        if (parts.empty() || object.instances.empty())
            return CommandResult::failure(WorkspaceError::Refused, object.name + " has no solid part to annotate");
        if (!request.object && existing && request.geometry == std::nullopt && existing->part >= parts.size())
            return CommandResult::failure(WorkspaceError::StaleId, "Region " + existing->id + "'s part is gone");

        record.id          = existing ? existing->id : next_region_id(stored, planned);
        record.session     = m_session.value();
        record.object      = object.id().id;
        record.object_name = object.name;
        record.part_facets = part_facets(object);

        if (request.geometry) {
            const RegionGeometry& asked = *request.geometry;
            record.geometry.type        = asked.type;
            if (!asked.handle.empty()) {
                FoundFeature found;
                if (auto result = find_feature(asked.handle, object, m_changes.revision(), found); !result.succeeded())
                    return result;
                const auto&                    address   = found.address;
                const ModelVolume&             part      = *found.volume;
                const indexed_triangle_set&    its       = part.mesh().its;
                const Measure::Measuring&      measuring = *found.measuring;
                const Measure::SurfaceFeature& feature   = found.feature();
                record.part = static_cast<std::size_t>(std::find(parts.begin(), parts.end(), &part) - parts.begin());
                if (asked.type == "face" && feature.get_type() == Measure::SurfaceFeatureType::Plane) {
                    const std::vector<int>& facets = measuring.get_plane_triangle_indices(address.plane);
                    const auto&             first  = its.indices[facets.front()];
                    record.geometry.normal = vec3(plane_normal(measuring, address.plane).value_or(Vec3d::UnitZ()));
                    record.geometry.center = vec3(its.vertices[first[0]].cast<double>());
                    record.geometry.area   = facets_area(its, facets);
                } else if (asked.type == "hole" && feature.get_type() == Measure::SurfaceFeatureType::Circle) {
                    record.geometry = hole_from(its, measuring, address.plane, address.feature);
                } else {
                    return CommandResult::failure(WorkspaceError::InvalidArgument,
                                                  asked.handle + " is a " +
                                                      (feature.get_type() == Measure::SurfaceFeatureType::Circle ? "hole" :
                                                       feature.get_type() == Measure::SurfaceFeatureType::Plane  ? "face" : "edge") +
                                                      " handle, not a " + asked.type + " handle; use the handles listed under features " +
                                                      (asked.type == "hole" ? "holes" : "faces"));
                }
            } else if (asked.type == "box" || asked.type == "cylinder" || asked.type == "direction") {
                // Given as the object stands now; kept in the first part's mesh
                // frame, so moving the object later does not move the region.
                record.part                  = 0;
                const Transform3d world      = world_of(object, *parts.front());
                const Transform3d to_mesh    = world.inverse();
                const Matrix3d    linear     = world.linear();
                if (asked.type == "direction") {
                    const Vec3d direction = eigen(asked.normal);
                    if (direction.norm() < 1e-9 || asked.tolerance_degrees <= 0 || asked.tolerance_degrees > 90)
                        return CommandResult::failure(WorkspaceError::InvalidArgument, "A direction needs a vector and a tolerance of 0 to 90 degrees");
                    record.geometry.normal            = vec3((linear.transpose() * direction).normalized());
                    record.geometry.tolerance_degrees = asked.tolerance_degrees;
                } else {
                    record.geometry.center = vec3(to_mesh * eigen(asked.center));
                    if (asked.type == "box") {
                        // World-aligned now; stored as its extent along the part's axes.
                        const Vec3d half = 0.5 * eigen(asked.size);
                        if (half.minCoeff() <= 0)
                            return CommandResult::failure(WorkspaceError::InvalidArgument, "A box needs a positive size");
                        const Matrix3d back = linear.inverse();
                        Vec3d extent = Vec3d::Zero();
                        for (int axis = 0; axis < 3; ++axis)
                            extent += (back * (half[axis] * Vec3d::Unit(axis))).cwiseAbs();
                        record.geometry.size = vec3(2 * extent);
                    } else {
                        const Vec3d axis = eigen(asked.normal);
                        if (axis.norm() < 1e-9 || asked.diameter <= 0 || asked.length <= 0)
                            return CommandResult::failure(WorkspaceError::InvalidArgument, "A cylinder needs an axis, a diameter and a length");
                        const Vec3d mesh_axis = linear.inverse() * axis.normalized();
                        const double scale    = mesh_axis.norm();
                        record.geometry.normal   = vec3(mesh_axis.normalized());
                        record.geometry.length   = asked.length * scale;
                        record.geometry.diameter = asked.diameter * scale;
                    }
                }
            } else if (asked.type == "object") {
                record.part = 0;
            } else {
                return CommandResult::failure(WorkspaceError::InvalidArgument,
                                              "A " + asked.type + " region needs a handle from object_analyze");
            }
        } else if (existing) {
            record.geometry = existing->geometry;
            record.part     = existing->part;
        } else {
            return CommandResult::failure(WorkspaceError::InvalidArgument, "A new region needs a geometry");
        }
        if (!region_kind_accepts(record.kind, record.geometry.type))
            return CommandResult::failure(WorkspaceError::InvalidArgument,
                                          "A " + record.kind + " region cannot be a " + record.geometry.type);

        record.extruder = request.extruder != 0 ? request.extruder : existing ? existing->extruder : 0;
        if (record.kind == "material") {
            const int filaments = static_cast<int>(wxGetApp().preset_bundle->filament_presets.size());
            if (record.extruder < 1 || record.extruder > filaments)
                return CommandResult::failure(WorkspaceError::InvalidArgument,
                                              "A material region needs an extruder from 1 to " + std::to_string(filaments));
        }
        record.settings = !request.settings.empty() ? request.settings :
                          existing && existing->kind == record.kind ? existing->settings : region_default_settings(record.kind);
        if (record.kind == "reinforce" || record.kind == "flexible") {
            DynamicPrintConfig check = wxGetApp().preset_bundle->prints.get_edited_preset().config;
            for (const auto& [key, value] : record.settings) {
                // A modifier volume carries region settings; an object override
                // may carry object settings too.
                const bool region = PrintRegionConfig().optptr(key) != nullptr;
                if (!writable_setting(key) || !(region || (record.geometry.type == "object" && object_setting(key))))
                    return CommandResult::failure(WorkspaceError::InvalidArgument, key + " cannot be set on a region");
                if (auto refused = set_setting_value(check, key, value))
                    return CommandResult::failure(WorkspaceError::InvalidArgument, key + ": " + *refused + setting_limits(setting_definition(key)));
                record.settings[key] = check.option(key)->serialize();
            }
        } else if (!request.settings.empty()) {
            return CommandResult::failure(WorkspaceError::InvalidArgument, "Only reinforce and flexible regions take settings");
        }

        record.artifacts = region_artifact_plan(record);
        for (RegionArtifact& artifact : record.artifacts) {
            if (artifact.type != "paint")
                continue;
            artifact.facets = facets_of(parts[record.part]->mesh().its, record.geometry);
            // A direction is the caller's own and matches or not whatever was
            // read before: reading again, which a stale id asks for, only
            // repeats the call. A face comes from an analysis, so it can be stale.
            if (artifact.facets.empty() && record.geometry.type == "direction")
                return CommandResult::failure(WorkspaceError::InvalidArgument,
                                              "No surface of " + object.name + " faces within " +
                                                  region_number(record.geometry.tolerance_degrees) +
                                                  " degrees of that direction. Give a wider toleranceDegrees or another vector.");
            if (artifact.facets.empty())
                return CommandResult::failure(WorkspaceError::StaleId, "No facet of " + object.name + " matches that face");
        }
        record.label = region_label(record);
        planned.push_back(std::move(record));
    }
    return CommandResult::success();
}

void OrcaWorkspaceAdapter::remove_region_artifacts(ModelObject& object, const RegionRecord& record)
{
    const auto parts = model_parts(object);
    for (const RegionArtifact& artifact : record.artifacts) {
        if (artifact.type == "volume") {
            const int index = find_volume(object, artifact);
            // The last solid part stays; region volumes are never solid.
            if (index >= 0)
                object.delete_volume(static_cast<std::size_t>(index));
        } else if (artifact.type == "paint") {
            if (artifact.part >= parts.size())
                continue;
            ModelVolume&      part  = *parts[artifact.part];
            FacetsAnnotation& layer = paint_layer(part, artifact.target);
            PaintReader       paint(part.mesh());
            paint.deserialize(layer.get_data(), false);
            const EnforcerBlockerType state = paint_state(artifact.state);
            for (int facet : artifact.facets)
                if (facet < static_cast<int>(part.mesh().its.indices.size()) && paint.painted(facet, state))
                    paint.set_facet(facet, EnforcerBlockerType::NONE);
            layer.set(paint);
        } else if (object.config.has(artifact.target) && object.config.option(artifact.target)->serialize() == artifact.state) {
            object.config.erase(artifact.target);
        }
    }
}

void OrcaWorkspaceAdapter::generate_region_artifacts(ModelObject& object, RegionRecord& record)
{
    const auto parts = model_parts(object);
    for (RegionArtifact& artifact : record.artifacts) {
        if (artifact.type == "volume") {
            const RegionGeometry geometry = volume_geometry(record);
            ModelVolume& volume = add_primitive_volume(object, primitive_mesh(geometry, parts[record.part]->get_matrix()),
                                                       volume_type(artifact.target), artifact.name,
                                                       artifact.target == "modifier" && record.kind == "material" ? record.extruder : 0);
            for (const auto& [key, value] : record.settings) {
                DynamicPrintConfig parsed;
                parsed.set_deserialize_strict(key, value);
                volume.config.set_key_value(key, parsed.option(key)->clone());
            }
        } else if (artifact.type == "paint") {
            ModelVolume&      part  = *parts[artifact.part];
            FacetsAnnotation& layer = paint_layer(part, artifact.target);
            TriangleSelector  paint(part.mesh());
            paint.deserialize(layer.get_data(), false);
            const EnforcerBlockerType state = paint_state(artifact.state);
            for (int facet : artifact.facets)
                paint.set_facet(facet, state);
            layer.set(paint);
        } else {
            DynamicPrintConfig parsed;
            parsed.set_deserialize_strict(artifact.target, artifact.state);
            object.config.set_key_value(artifact.target, parsed.option(artifact.target)->clone());
        }
    }
}

CommandResult OrcaWorkspaceAdapter::change_regions(const std::vector<RegionRecord>& removed, const std::vector<RegionRecord>& added,
                                                   const char* snapshot_name)
{
    Model& model = m_plater.model();
    // An open paint gizmo keeps its own copy of the paint and would write it
    // back over ours.
    m_plater.canvas3D()->get_gizmos_manager().reset_all_states();
    const ProjectStateTransaction transaction = m_plater.project_state_transaction();
    Plater::TakeSnapshot          snapshot(&m_plater, snapshot_name);
    std::set<std::size_t>         touched;
    for (const RegionRecord& record : removed)
        if (const auto index = region_object(record)) {
            remove_region_artifacts(*model.objects[*index], record);
            touched.insert(*index);
        }
    for (const RegionRecord& record : added) {
        const auto resolved = resolve(ObjectId(m_session, record.object));
        if (!resolved)
            return CommandResult::failure(WorkspaceError::StaleId, record.object_name + " is no longer in the project");
        RegionRecord generated = record;
        generate_region_artifacts(*model.objects[resolved->index], generated);
        touched.insert(resolved->index);
    }
    refresh_objects(m_plater, touched);
    return CommandResult::success();
}

CommandResult OrcaWorkspaceAdapter::apply_regions(const std::vector<RegionRecord>& planned, const std::vector<RegionRecord>& replaced,
                                                  std::vector<RegionRecord>& applied)
{
    wxASSERT(wxIsMainThread());
    const CommandResult result = change_regions(replaced, planned, L("Annotate regions"));
    if (result.succeeded())
        applied = planned;
    return result;
}

CommandResult OrcaWorkspaceAdapter::remove_regions(const std::vector<RegionRecord>& records)
{
    wxASSERT(wxIsMainThread());
    return change_regions(records, {}, L("Remove regions"));
}

CommandResult OrcaWorkspaceAdapter::add_shapes(ObjectId id, const std::vector<ShapeRequest>& shapes, std::vector<AddedPart>& added)
{
    wxASSERT(wxIsMainThread());
    added.clear();
    if (shapes.empty() || shapes.size() > kShapeLimit)
        return CommandResult::failure(WorkspaceError::InvalidArgument, "Add 1 to 16 shapes at a time");
    const auto resolved = resolve(id);
    if (!resolved)
        return id_error(id);
    ModelObject& object = *m_plater.model().objects[resolved->index];
    const auto   parts  = model_parts(object);
    if (parts.empty() || object.instances.empty())
        return CommandResult::failure(WorkspaceError::Refused, object.name + " has no solid part to add to");

    // The world frame is the first copy's, as the object stands now. A shape
    // is built there and carried into the object's frame whole, so a box stays
    // the box asked for however the object is turned or scaled.
    const Transform3d instance = object.instances.front()->get_matrix();
    BoundingBoxf3     solid;
    for (const ModelVolume* part : parts)
        solid.merge(part->mesh().transformed_bounding_box(instance * part->get_matrix()));
    const std::array<Vec3, 2> span{vec3(solid.min), vec3(solid.max)};
    struct Planned
    {
        TriangleMesh    mesh;
        ModelVolumeType type;
        std::string     name, label;
    };
    std::vector<Planned> planned;
    for (const ShapeRequest& shape : shapes) {
        const RegionGeometry& asked = shape.shape;
        std::string problem = shape_problem(shape);
        if (problem.empty() && shape.type == "negative_part")
            problem = negative_part_outside(asked, span, object.name);
        if (!problem.empty())
            return CommandResult::failure(WorkspaceError::InvalidArgument, std::move(problem));
        const bool box = asked.type == "box";
        planned.push_back({primitive_mesh(asked, instance.inverse()), volume_type(shape.type),
                           // The object list's own name for the shape it adds.
                           into_u8(_L("Generic") + "-" + (box ? _L("Cube") : _L("Cylinder"))), region_geometry_words(asked)});
    }

    m_plater.canvas3D()->get_gizmos_manager().reset_all_states();
    const ProjectStateTransaction transaction = m_plater.project_state_transaction();
    Plater::TakeSnapshot          snapshot(&m_plater, L("Add primitive"));
    // A solid part prints with the object's extruder, as in the object list.
    const int extruder = object.config.has("extruder") ? object.config.opt_int("extruder") : 0;
    for (Planned& shape : planned) {
        ModelVolume& volume = add_primitive_volume(object, std::move(shape.mesh), shape.type, shape.name,
                                                   shape.type == ModelVolumeType::MODEL_PART ? extruder : 0);
        // Not from a file, so the object list offers no reload from disk.
        volume.source.is_from_builtin_objects = true;
        added.push_back({volume.id().id, shape.type == ModelVolumeType::MODEL_PART ? "part" : "negative_part", shape.label});    }
    refresh_objects(m_plater, {resolved->index});
    return CommandResult::success();
}

std::vector<RegionStatus> OrcaWorkspaceAdapter::region_status(const std::vector<RegionRecord>& records) const
{
    wxASSERT(wxIsMainThread());
    std::vector<RegionStatus> statuses;
    const Model& model = m_plater.model();
    for (const RegionRecord& record : records) {
        RegionStatus status{record, std::nullopt, true, true};
        const auto   index = region_object(record);
        if (index) {
            const ModelObject& object = *model.objects[*index];
            const auto         parts  = model_parts(object);
            // A matching object has the recorded parts, so at least one.
            status.object             = ObjectId(m_session, object.id().id);
            const indexed_triangle_set& its = parts[std::min(record.part, parts.size() - 1)]->mesh().its;
            status.binding_lost = record.geometry.type == "face" ? match_face(its, record.geometry).empty() :
                                  record.geometry.type == "hole" ? !same_hole(its, record.geometry) : false;
            status.artifacts_missing = std::any_of(record.artifacts.begin(), record.artifacts.end(), [&](const RegionArtifact& artifact) {
                if (artifact.type == "volume")
                    return find_volume(object, artifact) < 0;
                if (artifact.type == "paint") {
                    if (artifact.part >= parts.size())
                        return true;
                    ModelVolume& part = *parts[artifact.part];
                    PaintReader  paint(part.mesh());
                    paint.deserialize(paint_layer(part, artifact.target).get_data(), false);
                    const EnforcerBlockerType state = paint_state(artifact.state);
                    return !std::all_of(artifact.facets.begin(), artifact.facets.end(),
                                        [&](int facet) { return paint.painted(facet, state); });
                }
                return !object.config.has(artifact.target) || object.config.option(artifact.target)->serialize() != artifact.state;
            });
        }
        statuses.push_back(std::move(status));
    }
    return statuses;
}

} // namespace Slic3r::GUI::JusPrin::Workspace
