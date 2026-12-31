// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "air_to_nir/bitcode_reader.hpp"

#include <cstring>
#include <unordered_set>

namespace nm::air {

namespace {

const AirMetadata *get_md(const AirModule &mod, uint32_t id) {
    if (id == 0 || id >= mod.metadata.size()) return nullptr;
    return &mod.metadata[id];
}

bool md_is_string(const AirModule &mod, uint32_t id, std::string &out) {
    const AirMetadata *m = get_md(mod, id);
    if (!m || m->kind != MdKind::String) return false;
    out = m->str;
    return true;
}

bool md_is_uint(const AirModule &mod, uint32_t id, uint64_t &out) {
    const AirMetadata *m = get_md(mod, id);
    if (!m || m->kind != MdKind::Value) return false;
    const AirConstant *c = mod.lookup_constant(nullptr, m->val_id);
    if (!c) return false;
    if (c->kind == ValueKind::ConstInt) { out = c->int_val; return true; }
    if (c->kind == ValueKind::ConstNull) { out = 0; return true; }
    return false;
}

bool md_is_global(const AirModule &mod, uint32_t id, uint32_t &out_val_id) {
    const AirMetadata *m = get_md(mod, id);
    if (!m || m->kind != MdKind::Value) return false;
    if (!mod.lookup_global(m->val_id)) return false;
    out_val_id = m->val_id;
    return true;
}

bool md_is_fc_pred_global(const AirModule &mod, uint32_t id, uint32_t &out_val_id) {
    const AirMetadata *m = get_md(mod, id);
    if (!m) return false;
    if (m->kind == MdKind::Node && !m->operands.empty()) {
        return md_is_global(mod, m->operands[0], out_val_id);
    }
    return md_is_global(mod, id, out_val_id);
}

void parse_texture_type_name(const std::string &tn, AirArgMeta &arg) {
    arg.tex_depth = (tn.find("depth") != std::string::npos);
    arg.tex_array = (tn.find("_array") != std::string::npos);
    if (tn.find("texture_buffer") != std::string::npos) {
        arg.tex_dim = 5;
    } else if (tn.find("2d_ms") != std::string::npos) {
        arg.tex_dim = 6;
    } else if (tn.find("cube") != std::string::npos) {
        arg.tex_dim = 4;
    } else if (tn.find("3d") != std::string::npos) {
        arg.tex_dim = 3;
    } else if (tn.find("1d") != std::string::npos) {
        arg.tex_dim = 1;
    } else {
        arg.tex_dim = 2;
    }
}

AirArgMeta parse_arg_node(const AirModule &mod, const AirMetadata &node);

void parse_struct_type_info(const AirModule &mod,
                            const AirMetadata &sti,
                            uint32_t base_offset,
                            std::vector<AirArgBufField> &out_fields,
                            int depth = 0) {
    if (depth > 8 || sti.kind != MdKind::Node) return;
    const auto &ops = sti.operands;
    size_t j = 0;
    while (j < ops.size()) {
        uint64_t bo = 0, bs = 0, fl = 0;
        std::string tn, fn;
        if (j + 4 < ops.size() &&
            md_is_uint(mod, ops[j], bo) &&
            md_is_uint(mod, ops[j + 1], bs) &&
            md_is_uint(mod, ops[j + 2], fl) &&
            md_is_string(mod, ops[j + 3], tn) &&
            md_is_string(mod, ops[j + 4], fn)) {
            j += 5;
            AirArgBufField f;
            f.byte_offset = base_offset + static_cast<uint32_t>(bo);
            f.byte_size = static_cast<uint32_t>(bs);
            f.type_name = tn;
            f.field_name = fn;
            bool nested_only = false;
            while (j < ops.size()) {
                std::string tag;
                if (!md_is_string(mod, ops[j], tag)) break;
                if (tag == "air.indirect_argument" && j + 1 < ops.size()) {
                    const AirMetadata *fmd = get_md(mod, ops[j + 1]);
                    j += 2;
                    if (fmd && fmd->kind == MdKind::Node) {
                        AirArgMeta sub = parse_arg_node(mod, *fmd);
                        f.kind = sub.kind;
                        f.location_index = sub.location_index;
                        f.array_length = sub.array_length;
                        f.address_space = sub.address_space;
                        f.access = sub.access;
                        f.type_size = sub.type_size;
                        f.buffer_size = sub.buffer_size;
                        f.tex_dim = sub.tex_dim;
                        f.tex_array = sub.tex_array;
                        f.tex_depth = sub.tex_depth;
                    }
                } else if (tag == "air.struct_type_info" && j + 1 < ops.size()) {
                    const AirMetadata *sub_sti = get_md(mod, ops[j + 1]);
                    j += 2;
                    if (sub_sti && sub_sti->kind == MdKind::Node) {
                        parse_struct_type_info(mod, *sub_sti, f.byte_offset, out_fields, depth + 1);
                        nested_only = true;
                    }
                } else if (tag == "air.render_target" && j + 1 < ops.size()) {
                    uint64_t rti = 0;
                    if (md_is_uint(mod, ops[j + 1], rti)) {
                        f.location_index = static_cast<uint32_t>(rti);
                    }
                    j += 2;
                } else {
                    // Unrecognized metadata pair or flag
                    ++j;
                }
            }
            if (!nested_only) {
                out_fields.push_back(std::move(f));
            }
        } else {
            ++j;
        }
    }
}

AirArgMeta parse_arg_node(const AirModule &mod, const AirMetadata &node) {
    AirArgMeta arg;
    if (node.operands.empty()) return arg;
    uint64_t v = 0;
    size_t i = 0;
    if (md_is_uint(mod, node.operands[0], v)) {
        arg.arg_index = static_cast<uint32_t>(v);
        i = 1;
    }
    bool saw_air_sample = false;
    while (i < node.operands.size()) {
        std::string key;
        if (!md_is_string(mod, node.operands[i], key)) { ++i; continue; }
        ++i;
        if (key == "air.buffer") {
            arg.kind = AirArgKind::Buffer;
        } else if (key == "air.primitive_acceleration_structure" ||
                   key == "air.instance_acceleration_structure" ||
                   key == "air.intersection_function_table") {
            arg.kind = AirArgKind::Buffer;
            arg.address_space = 1u;
            arg.access |= 1u;
        } else if (key == "air.constant") {
            arg.kind = AirArgKind::Buffer;
            arg.address_space = 2u;
            arg.access |= 1u;
            arg.is_by_val_constant = true;
        } else if (key == "air.indirect_buffer") {
            arg.kind = AirArgKind::ArgumentBuffer;
        } else if (key == "air.visible_function_table") {
            arg.kind = AirArgKind::VisibleFunctionTable;
        } else if (key == "air.struct_type_info") {
            if (i < node.operands.size()) {
                const uint32_t md_id = node.operands[i++];
                arg.struct_type_info_md_id = md_id;
                const AirMetadata *sti = get_md(mod, md_id);
                if (sti && sti->kind == MdKind::Node) {
                    parse_struct_type_info(mod, *sti, 0, arg.argbuf_fields);
                }
            }
        } else if (key == "air.array_type_info") {
            if (i < node.operands.size()) {
                arg.array_type_info_md_id = node.operands[i++];
            }
        } else if (key == "air.imageblock") {
            arg.kind = AirArgKind::Imageblock;
        } else if (key == "air.imageblock_data_size") {
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.type_size = v <= 32768 ? static_cast<uint32_t>(v) : 0u;
                ++i;
            }
        } else if (key == "air.texture") {
            arg.kind = AirArgKind::Texture;
        } else if (key == "air.sampler") {
            arg.kind = AirArgKind::Sampler;
        } else if (key == "air.vertex_id") {
            arg.kind = AirArgKind::VertexId;
        } else if (key == "air.instance_id") {
            arg.kind = AirArgKind::InstanceId;
        } else if (key == "air.base_vertex") {
            arg.kind = AirArgKind::BaseVertex;
        } else if (key == "air.base_instance") {
            arg.kind = AirArgKind::BaseInstance;
        } else if (key == "air.amplification_id") {
            arg.kind = AirArgKind::AmplificationId;
        } else if (key == "air.amplification_count") {
            arg.kind = AirArgKind::AmplificationCount;
        } else if (key == "air.position") {
            arg.kind = AirArgKind::Position;
        } else if (key == "air.vertex_input" || key == "air.stage_in") {
            arg.kind = AirArgKind::VertexInput;
            uint32_t gvid = UINT32_MAX;
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.location_index = static_cast<uint32_t>(v);
                arg.has_location_index = true;
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                arg.location_index_global_val_id = gvid;
                arg.has_location_index = true;
                ++i;
            }
        } else if (key == "air.fragment_input") {
            arg.kind = AirArgKind::FragmentInput;
            std::string tag;
            uint32_t gvid = UINT32_MAX;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], tag)) {
                arg.stage_io_tag = tag;
                ++i;
            } else if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.location_index = static_cast<uint32_t>(v);
                arg.has_location_index = true;
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                arg.location_index_global_val_id = gvid;
                arg.has_location_index = true;
                ++i;
            }
        } else if (key == "air.front_facing") {
            arg.kind = AirArgKind::FrontFacing;
        } else if (key == "air.sample_id") {
            arg.kind = AirArgKind::SampleId;
        } else if (key == "air.sample_mask" || key == "air.sample_mask_in") {
            arg.kind = AirArgKind::SampleMask;
        } else if (key == "air.point_coord") {
            arg.kind = AirArgKind::PointCoord;
        } else if (key == "air.thread_position_in_grid") {
            arg.kind = AirArgKind::ThreadPosInGrid;
        } else if (key == "air.thread_position_in_threadgroup") {
            arg.kind = AirArgKind::ThreadPosInThreadgroup;
        } else if (key == "air.threadgroup_position_in_grid") {
            arg.kind = AirArgKind::ThreadgroupPosInGrid;
        } else if (key == "air.threads_per_threadgroup") {
            arg.kind = AirArgKind::ThreadsPerThreadgroup;
        } else if (key == "air.dispatch_threads_per_threadgroup") {
            arg.kind = AirArgKind::DispatchThreadsPerThreadgroup;
        } else if (key == "air.threadgroups_per_grid") {
            arg.kind = AirArgKind::ThreadgroupsPerGrid;
        } else if (key == "air.thread_index_in_threadgroup") {
            arg.kind = AirArgKind::ThreadIndexInThreadgroup;
        } else if (key == "air.thread_index_in_simdgroup") {
            arg.kind = AirArgKind::ThreadIndexInSimdgroup;
        } else if (key == "air.simdgroup_index_in_threadgroup") {
            arg.kind = AirArgKind::SimdgroupIndexInThreadgroup;
        } else if (key == "air.threads_per_simdgroup") {
            arg.kind = AirArgKind::ThreadsPerSimdgroup;
        } else if (key == "air.simdgroups_per_threadgroup") {
            arg.kind = AirArgKind::SimdgroupsPerThreadgroup;
        } else if (key == "air.thread_index_in_quadgroup") {
            arg.kind = AirArgKind::ThreadIndexInQuadgroup;
        } else if (key == "air.quadgroup_index_in_threadgroup") {
            arg.kind = AirArgKind::QuadgroupIndexInThreadgroup;
        } else if (key == "air.threads_per_quadgroup") {
            arg.kind = AirArgKind::ThreadsPerQuadgroup;
        } else if (key == "air.quadgroups_per_threadgroup") {
            arg.kind = AirArgKind::QuadgroupsPerThreadgroup;
        } else if (key == "air.threads_per_grid") {
            arg.kind = AirArgKind::GridSize;
        } else if (key == "air.render_target_array_index") {
            arg.kind = AirArgKind::LayerId;
        } else if (key == "air.viewport_array_index") {
            arg.kind = AirArgKind::ViewportIndex;
        } else if (key == "air.primitive_id") {
            arg.kind = AirArgKind::PrimitiveId;
        } else if (key == "air.user_instance_id") {
            arg.kind = AirArgKind::UserInstanceId;
        } else if (key == "air.geometry_id") {
            arg.kind = AirArgKind::GeometryId;
        } else if (key == "air.barycentric_coord") {
            arg.kind = AirArgKind::BarycentricCoord;
        } else if (key == "air.distance") {
            arg.kind = AirArgKind::Distance;
        } else if (key == "air.origin") {
            arg.kind = AirArgKind::RayOrigin;
        } else if (key == "air.direction") {
            arg.kind = AirArgKind::RayDirection;
        } else if (key == "air.world_space_origin") {
            arg.kind = AirArgKind::WorldSpaceOrigin;
        } else if (key == "air.world_space_direction") {
            arg.kind = AirArgKind::WorldSpaceDirection;
        } else if (key == "air.min_distance") {
            arg.kind = AirArgKind::RayMinDistance;
        } else if (key == "air.max_distance") {
            arg.kind = AirArgKind::RayMaxDistance;
        } else if (key == "air.time") {
            arg.kind = AirArgKind::RayTime;
        } else if (key == "air.curve_parameter") {
            arg.kind = AirArgKind::CurveParameter;
        } else if (key == "air.mesh") {
            arg.kind = AirArgKind::Mesh;
            if (i < node.operands.size()) {
                const AirMetadata *mti = get_md(mod, node.operands[i]);
                if (mti && mti->kind == MdKind::Node && mti->operands.size() >= 6) {
                    std::string tag;
                    if (md_is_string(mod, mti->operands[0], tag) && tag == "air.mesh_type_info") {
                        auto parse_fields = [&](uint32_t list_id, std::vector<AirArgMeta::MeshField> &dst) {
                            const AirMetadata *fl = get_md(mod, list_id);
                            if (!fl || fl->kind != MdKind::Node) return;
                            for (uint32_t fid : fl->operands) {
                                const AirMetadata *fm = get_md(mod, fid);
                                if (!fm || fm->kind != MdKind::Node || fm->operands.empty()) continue;
                                AirArgMeta::MeshField mf{};
                                if (!md_is_string(mod, fm->operands[0], mf.kind)) continue;
                                size_t fi = 1;
                                if (mf.kind == "air.mesh_vertex_data" || mf.kind == "air.mesh_primitive_data") {
                                    uint64_t didx = 0;
                                    if (fi < fm->operands.size() && md_is_uint(mod, fm->operands[fi], didx)) {
                                        mf.data_idx = static_cast<uint32_t>(didx);
                                        ++fi;
                                    }
                                    if (fi < fm->operands.size()) {
                                        std::string iotag;
                                        if (md_is_string(mod, fm->operands[fi], iotag)) {
                                            mf.stage_io_tag = iotag;
                                            ++fi;
                                        }
                                    }
                                }
                                while (fi + 1 < fm->operands.size()) {
                                    std::string fk, fv;
                                    if (md_is_string(mod, fm->operands[fi], fk)) {
                                        if (fk == "air.arg_type_name" && md_is_string(mod, fm->operands[fi + 1], fv)) {
                                            mf.type_name = fv;
                                            fi += 2;
                                            continue;
                                        } else if (fk == "air.arg_name" && md_is_string(mod, fm->operands[fi + 1], fv)) {
                                            mf.arg_name = fv;
                                            fi += 2;
                                            continue;
                                        }
                                    }
                                    ++fi;
                                }
                                dst.push_back(std::move(mf));
                            }
                        };
                        parse_fields(mti->operands[1], arg.mesh_vertex_fields);
                        parse_fields(mti->operands[2], arg.mesh_primitive_fields);
                        uint64_t mv = 0, mp = 0;
                        if (md_is_uint(mod, mti->operands[3], mv)) arg.mesh_max_vertices = static_cast<uint32_t>(mv);
                        if (md_is_uint(mod, mti->operands[4], mp)) arg.mesh_max_primitives = static_cast<uint32_t>(mp);
                        std::string topo;
                        if (md_is_string(mod, mti->operands[5], topo)) {
                            if (topo == "air.point") arg.mesh_topology = 1u;
                            else if (topo == "air.line") arg.mesh_topology = 2u;
                            else arg.mesh_topology = 3u;
                        }
                        ++i;
                    }
                }
            }
        } else if (key == "air.payload") {
            arg.kind = AirArgKind::Payload;
        } else if (key == "air.mesh_grid_properties") {
            arg.kind = AirArgKind::MeshGridProperties;
        } else if (key == "air.object_threadgroup_position_in_grid") {
            arg.kind = AirArgKind::ObjectThreadgroupPosInGrid;
        } else if (key == "air.position_in_patch") {
            arg.kind = AirArgKind::PositionInPatch;
        } else if (key == "air.patch_id") {
            arg.kind = AirArgKind::PatchId;
        } else if (key == "air.patch_input") {
            arg.kind = AirArgKind::PatchInput;
        } else if (key == "air.patch_control_point_input") {
            arg.kind = AirArgKind::PatchControlPointInput;
            while (i < node.operands.size()) {
                const AirMetadata *sub = get_md(mod, node.operands[i]);
                if (!sub || sub->kind != MdKind::Node || sub->operands.empty()) break;
                std::string subtag;
                if (!md_is_string(mod, sub->operands[0], subtag)) break;
                if (subtag == "air.patch_control_point_function" && sub->operands.size() >= 2) {
                    const AirMetadata *fmd = get_md(mod, sub->operands[1]);
                    if (fmd && fmd->kind == MdKind::Value) {
                        const AirFunction *cfn = mod.lookup_function(fmd->val_id);
                        if (cfn) arg.cp_func_name = cfn->name;
                    }
                    ++i;
                } else if (subtag == "air.location_index") {
                    uint64_t locv = 0;
                    std::string tn;
                    if (sub->operands.size() >= 2 && md_is_uint(mod, sub->operands[1], locv)) {
                        for (size_t si = 2; si + 1 < sub->operands.size(); ++si) {
                            std::string sk;
                            if (md_is_string(mod, sub->operands[si], sk) && sk == "air.arg_type_name") {
                                md_is_string(mod, sub->operands[si + 1], tn);
                                break;
                            }
                        }
                        arg.cp_locations.push_back(static_cast<uint32_t>(locv));
                        arg.cp_type_names.push_back(tn);
                    }
                    ++i;
                } else {
                    break;
                }
            }
        } else if (key == "air.render_target") {
            arg.kind = AirArgKind::RenderTargetInput;
            uint32_t gvid = UINT32_MAX;
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.location_index = static_cast<uint32_t>(v);
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                arg.location_index_global_val_id = gvid;
                ++i;
            }
        } else if (key == "air.location_index") {
            uint32_t gvid = UINT32_MAX;
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.location_index = static_cast<uint32_t>(v);
                arg.has_location_index = true;
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                arg.location_index_global_val_id = gvid;
                arg.has_location_index = true;
                ++i;
            }
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.array_length = static_cast<uint32_t>(v);
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                arg.array_length_global_val_id = gvid;
                ++i;
            }
        } else if (key == "air.function_constant") {
            if (i < node.operands.size()) {
                uint32_t gvid = UINT32_MAX;
                if (md_is_fc_pred_global(mod, node.operands[i], gvid)) {
                    arg.fc_pred_global_val_id = gvid;
                    ++i;
                } else {
                    const AirMetadata *fcmd = get_md(mod, node.operands[i]);
                    if (fcmd && fcmd->kind == MdKind::Node) ++i;
                }
            }
        } else if (key == "air.address_space") {
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.address_space = static_cast<uint32_t>(v);
                ++i;
            }
        } else if (key == "air.buffer_size") {
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.buffer_size = static_cast<uint32_t>(v);
                ++i;
            }
        } else if (key == "air.arg_type_size") {
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.type_size = static_cast<uint32_t>(v);
                ++i;
            }
        } else if (key == "air.arg_type_align_size") {
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                arg.type_align = static_cast<uint32_t>(v);
                ++i;
            }
        } else if (key == "air.read") {
            arg.access |= 1u;
        } else if (key == "air.sample") {
            saw_air_sample = true;
        } else if (key == "air.write") {
            arg.access |= 2u;
        } else if (key == "air.read_write") {
            arg.access |= 3u;
        } else if (key == "air.arg_unused") {
            arg.unused = true;
        } else if (key == "air.flat") {
            arg.interp = AirInterpMode::Flat;
        } else if (key == "air.no_perspective" || key == "air.center_no_perspective") {
            arg.interp = AirInterpMode::NoPerspective;
        } else if (key == "air.perspective" || key == "air.center_perspective") {
            arg.interp = AirInterpMode::Smooth;
        } else if (key == "air.sample_perspective" || key == "air.sample_no_perspective") {
            arg.sample_interp = true;
            if (key == "air.sample_no_perspective") arg.interp = AirInterpMode::NoPerspective;
        } else if (key == "air.centroid" || key == "air.centroid_perspective" ||
                   key == "air.centroid_no_perspective") {
            arg.centroid_interp = true;
            if (key == "air.centroid_no_perspective") arg.interp = AirInterpMode::NoPerspective;
        } else if (key == "air.arg_type_name") {
            std::string s;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], s)) {
                arg.type_name = s;
                ++i;
            }
        } else if (key == "air.arg_name") {
            std::string s;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], s)) {
                arg.arg_name = s;
                ++i;
            }
        }
    }
    if (saw_air_sample) {
        if (arg.kind == AirArgKind::FragmentInput || arg.kind == AirArgKind::Position ||
            arg.kind == AirArgKind::RenderTargetInput || arg.kind == AirArgKind::BarycentricCoord) {
            arg.sample_interp = true;
        } else {
            arg.access |= 1u;
        }
    }
    if (arg.kind == AirArgKind::Buffer && arg.address_space == 2u &&
        arg.is_by_val_constant && arg.buffer_size == 0u && arg.type_size > 0u) {
        arg.buffer_size = arg.type_size;
    }
    if (arg.kind == AirArgKind::Imageblock && arg.type_size == 0u && !arg.argbuf_fields.empty()) {
        uint64_t end = 0;
        for (const auto &f : arg.argbuf_fields) {
            const uint64_t fe = static_cast<uint64_t>(f.byte_offset) + f.byte_size;
            if (fe > end) end = fe;
        }
        const uint64_t align = (arg.type_align > 0u) ? arg.type_align : 1u;
        end = (end + align - 1u) & ~(align - 1u);
        if (end > 0u && end <= 32768u) {
            arg.type_size = static_cast<uint32_t>(end);
        }
    }
    if (arg.kind == AirArgKind::Texture) {
        parse_texture_type_name(arg.type_name, arg);
    }
    return arg;
}

AirOutputMeta parse_output_node(const AirModule &mod, const AirMetadata &node, uint32_t elem_idx) {
    AirOutputMeta out;
    out.struct_elem_index = elem_idx;
    size_t i = 0;
    uint64_t v = 0;
    while (i < node.operands.size()) {
        std::string key;
        if (!md_is_string(mod, node.operands[i], key)) { ++i; continue; }
        ++i;
        if (key == "air.position") {
            out.kind = AirOutputKind::Position;
        } else if (key == "air.vertex_output") {
            out.kind = AirOutputKind::VertexOutput;
            std::string tag;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], tag)) {
                out.stage_io_tag = tag;
                ++i;
            }
        } else if (key == "air.render_target") {
            out.kind = AirOutputKind::RenderTarget;
            uint32_t gvid = UINT32_MAX;
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                out.rt_index = static_cast<uint32_t>(v);
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                out.rt_index_global_val_id = gvid;
                ++i;
            }
            if (i < node.operands.size() && md_is_uint(mod, node.operands[i], v)) {
                out.rt_color_idx = static_cast<uint32_t>(v);
                ++i;
            } else if (i < node.operands.size() && md_is_global(mod, node.operands[i], gvid)) {
                out.rt_color_idx_global_val_id = gvid;
                ++i;
            }
        } else if (key == "air.function_constant") {
            if (i < node.operands.size()) {
                uint32_t gvid = UINT32_MAX;
                if (md_is_fc_pred_global(mod, node.operands[i], gvid)) {
                    out.fc_pred_global_val_id = gvid;
                    ++i;
                } else {
                    const AirMetadata *fcmd = get_md(mod, node.operands[i]);
                    if (fcmd && fcmd->kind == MdKind::Node) ++i;
                }
            }
        } else if (key == "air.depth") {
            out.kind = AirOutputKind::Depth;
        } else if (key == "air.stencil") {
            out.kind = AirOutputKind::Stencil;
        } else if (key == "air.sample_mask") {
            out.kind = AirOutputKind::SampleMask;
        } else if (key == "air.point_size") {
            out.kind = AirOutputKind::PointSize;
        } else if (key == "air.render_target_array_index") {
            out.kind = AirOutputKind::Layer;
        } else if (key == "air.viewport_array_index") {
            out.kind = AirOutputKind::ViewportIndex;
        } else if (key == "air.clip_distance") {
            out.kind = AirOutputKind::ClipDistance;
        } else if (key == "air.accept_intersection") {
            out.kind = AirOutputKind::AcceptIntersection;
        } else if (key == "air.continue_search") {
            out.kind = AirOutputKind::ContinueSearch;
        } else if (key == "air.distance") {
            out.kind = AirOutputKind::IntersectionDistance;
        } else if (key == "air.arg_type_name") {
            std::string s;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], s)) {
                out.type_name = s;
                ++i;
            }
        } else if (key == "air.arg_name") {
            std::string s;
            if (i < node.operands.size() && md_is_string(mod, node.operands[i], s)) {
                out.arg_name = s;
                ++i;
            }
        }
    }
    return out;
}

void parse_entry_list(AirModule &mod, const std::string &named_key, AirStage stage) {
    auto it = mod.named_metadata.find(named_key);
    if (it == mod.named_metadata.end()) return;
    for (uint32_t nid : it->second) {
        const AirMetadata *entry_md = get_md(mod, nid);
        if (!entry_md || entry_md->kind != MdKind::Node || entry_md->operands.empty()) continue;

        const AirMetadata *fn_md = get_md(mod, entry_md->operands[0]);
        if (!fn_md || fn_md->kind != MdKind::Value) continue;
        const AirFunction *fn = mod.lookup_function(fn_md->val_id);
        if (!fn) continue;

        AirEntryPointMeta ep;
        ep.stage = stage;
        ep.func_val_id = fn->value_id;
        ep.func_name = fn->name;

        if (entry_md->operands.size() >= 2) {
            const AirMetadata *outs_md = get_md(mod, entry_md->operands[1]);
            if (outs_md && outs_md->kind == MdKind::Node) {
                for (uint32_t oi = 0; oi < outs_md->operands.size(); ++oi) {
                    const AirMetadata *om = get_md(mod, outs_md->operands[oi]);
                    if (om && om->kind == MdKind::Node) {
                        ep.outputs.push_back(parse_output_node(mod, *om, oi));
                    }
                }
            }
        }
        if (entry_md->operands.size() >= 3) {
            const AirMetadata *ins_md = get_md(mod, entry_md->operands[2]);
            if (ins_md && ins_md->kind == MdKind::Node) {
                for (uint32_t iid : ins_md->operands) {
                    const AirMetadata *im = get_md(mod, iid);
                    if (im && im->kind == MdKind::Node) {
                        AirArgMeta am = parse_arg_node(mod, *im);
                        if (am.kind == AirArgKind::Mesh) {
                            ep.mesh_max_vertices = am.mesh_max_vertices;
                            ep.mesh_max_primitives = am.mesh_max_primitives;
                            ep.mesh_topology = am.mesh_topology;
                        } else if (am.kind == AirArgKind::Payload && am.type_size > 0) {
                            ep.payload_size = am.type_size;
                        }
                        ep.inputs.push_back(std::move(am));
                    }
                }
            }
        }
        // Check extra entry tags (e.g. air.max_total_threads_per_threadgroup / reqd_workgroup_size / air.triangle)
        for (size_t k = 3; k < entry_md->operands.size(); ++k) {
            std::string direct_tag;
            if (md_is_string(mod, entry_md->operands[k], direct_tag)) {
                if (direct_tag == "air.triangle") ep.intersection_geom = 1u;
                else if (direct_tag == "air.bounding_box") ep.intersection_geom = 2u;
                else if (direct_tag == "air.curve") ep.intersection_geom = 3u;
                else if (direct_tag == "air.instancing" || direct_tag == "air.multi_level_instancing") {
                    ep.intersection_instancing = true;
                }
                continue;
            }
            const AirMetadata *extra = get_md(mod, entry_md->operands[k]);
            if (!extra || extra->kind != MdKind::Node || extra->operands.empty()) continue;
            std::string tag;
            if (md_is_string(mod, extra->operands[0], tag)) {
                if (tag == "air.reqd_workgroup_size" && extra->operands.size() >= 4) {
                    uint64_t x = 0, y = 0, z = 0;
                    if (md_is_uint(mod, extra->operands[1], x) &&
                        md_is_uint(mod, extra->operands[2], y) &&
                        md_is_uint(mod, extra->operands[3], z)) {
                        ep.reqd_workgroup_size[0] = static_cast<uint32_t>(x);
                        ep.reqd_workgroup_size[1] = static_cast<uint32_t>(y);
                        ep.reqd_workgroup_size[2] = static_cast<uint32_t>(z);
                    }
                } else if (tag == "air.max_total_threads_per_threadgroup" && extra->operands.size() >= 2) {
                    uint64_t max_t = 0;
                    if (md_is_uint(mod, extra->operands[1], max_t) && max_t > 0 && max_t <= 1024) {
                        ep.max_total_threads_per_threadgroup = static_cast<uint32_t>(max_t);
                    }
                } else if (tag == "air.patch" && extra->operands.size() >= 2) {
                    std::string pkind;
                    if (md_is_string(mod, extra->operands[1], pkind)) {
                        if (pkind == "quad") ep.patch_type = 1u;
                        else if (pkind == "triangle") ep.patch_type = 2u;
                    }
                    for (size_t pi = 2; pi + 1 < extra->operands.size(); ++pi) {
                        std::string pk;
                        uint64_t ncp = 0;
                        if (md_is_string(mod, extra->operands[pi], pk) &&
                            pk == "air.patch_control_point" &&
                            md_is_uint(mod, extra->operands[pi + 1], ncp)) {
                            ep.patch_control_points = static_cast<uint32_t>(ncp);
                            break;
                        }
                    }
                }
            }
        }
        mod.entries.push_back(std::move(ep));
    }
}

} // namespace

bool parse_air_metadata(AirModule &mod, std::string &err) {
    (void)err;
    mod.entries.clear();
    mod.func_constants.clear();
    mod.global_to_fc_index.clear();

    if (auto it = mod.named_metadata.find("air.version"); it != mod.named_metadata.end() && !it->second.empty()) {
        const AirMetadata *m = get_md(mod, it->second[0]);
        if (m && m->kind == MdKind::Node) {
            for (size_t i = 0; i < 3 && i < m->operands.size(); ++i) {
                uint64_t v = 0;
                if (md_is_uint(mod, m->operands[i], v)) mod.air_version[i] = static_cast<uint32_t>(v);
            }
        }
    }

    if (auto it = mod.named_metadata.find("air.language_version"); it != mod.named_metadata.end() && !it->second.empty()) {
        const AirMetadata *m = get_md(mod, it->second[0]);
        if (m && m->kind == MdKind::Node && m->operands.size() >= 4) {
            for (size_t i = 0; i < 3; ++i) {
                uint64_t v = 0;
                if (md_is_uint(mod, m->operands[i + 1], v)) mod.lang_version[i] = static_cast<uint32_t>(v);
            }
        }
    }

    if (auto it = mod.named_metadata.find("air.compile_options"); it != mod.named_metadata.end()) {
        for (uint32_t nid : it->second) {
            const AirMetadata *m = get_md(mod, nid);
            if (!m || m->kind != MdKind::Node || m->operands.empty()) continue;
            std::string opt;
            if (!md_is_string(mod, m->operands[0], opt)) continue;
            if (opt == "air.compile.fast_math_enable") mod.fast_math_enabled = true;
            else if (opt == "air.compile.fast_math_disable") mod.fast_math_enabled = false;
            else if (opt == "air.compile.denorms_disable") mod.denorms_disabled = true;
        }
    }

    // Parse !air.function_constants: !{ptr @fc_init, !"uint", !"kMode", i32 0, i1 false}
    if (auto it = mod.named_metadata.find("air.function_constants"); it != mod.named_metadata.end()) {
        for (uint32_t nid : it->second) {
            const AirMetadata *m = get_md(mod, nid);
            if (!m || m->kind != MdKind::Node || m->operands.size() < 4) continue;
            const AirMetadata *gv_md = get_md(mod, m->operands[0]);
            if (!gv_md || gv_md->kind != MdKind::Value) continue;
            const AirGlobalVar *gv = mod.lookup_global(gv_md->val_id);
            AirFuncConstMeta fc;
            fc.global_val_id = gv_md->val_id;
            if (gv) fc.global_name = gv->name;
            md_is_string(mod, m->operands[1], fc.type_name);
            md_is_string(mod, m->operands[2], fc.user_name);
            uint64_t idx_v = 0, req_v = 0;
            if (md_is_uint(mod, m->operands[3], idx_v)) fc.index = static_cast<uint32_t>(idx_v);
            if (m->operands.size() >= 5 && md_is_uint(mod, m->operands[4], req_v)) fc.required = (req_v != 0);
            mod.global_to_fc_index[fc.global_val_id] = fc.index;
            mod.func_constants.push_back(std::move(fc));
        }
    }

    // Trace air.static_init constructors (e.g. @_GLOBAL__sub_I_*) to map runtime globals (@_ZL5kMode)
    // directly back to their .MTL_FC_INIT_* function constant indices — ONLY for unconditional
    // single-store copies in the entry basic block (BB0) so conditional constructors never clobber
    // a global's default initializer with an unconditional FC alias!
    for (const auto &fn : mod.functions) {
        if (fn.is_declaration || fn.blocks.empty()) continue;
        const bool is_ctor = (fn.section == "air.static_init") ||
                             (fn.name.rfind("_GLOBAL__sub_I_", 0) == 0);
        if (!is_ctor) continue;
        std::unordered_map<uint32_t, uint32_t> store_count;
        std::unordered_set<uint32_t> stored_non_entry;
        for (size_t bi = 0; bi < fn.blocks.size(); ++bi) {
            for (const auto &inst : fn.blocks[bi].insts) {
                if (inst.kind == InstKind::Store && inst.operands.size() >= 2) {
                    const uint32_t dst_ptr = inst.operands[0];
                    store_count[dst_ptr]++;
                    if (bi != 0) stored_non_entry.insert(dst_ptr);
                }
            }
        }
        std::unordered_map<uint32_t, uint32_t> val_to_fc;
        for (const auto &inst : fn.blocks[0].insts) {
            if (inst.kind == InstKind::Load && !inst.operands.empty()) {
                const uint32_t src_ptr = inst.operands[0];
                auto it = mod.global_to_fc_index.find(src_ptr);
                if (it != mod.global_to_fc_index.end()) {
                    val_to_fc[inst.value_id] = it->second;
                }
            } else if (inst.kind == InstKind::Store && inst.operands.size() >= 2) {
                const uint32_t dst_ptr = inst.operands[0];
                const uint32_t val = inst.operands[1];
                if (store_count[dst_ptr] == 1u && !stored_non_entry.count(dst_ptr)) {
                    auto it = val_to_fc.find(val);
                    if (it != val_to_fc.end()) {
                        mod.global_to_fc_index[dst_ptr] = it->second;
                    }
                }
            }
        }
    }

    // Parse !air.sampler_states: !{!"air.sampler_state", ptr @__air_sampler_state}
    if (auto it = mod.named_metadata.find("air.sampler_states"); it != mod.named_metadata.end()) {
        uint32_t next_idx = 0;
        for (uint32_t nid : it->second) {
            const AirMetadata *m = get_md(mod, nid);
            if (!m || m->kind != MdKind::Node || m->operands.size() < 2) continue;
            const AirMetadata *gv_md = get_md(mod, m->operands[1]);
            if (gv_md && gv_md->kind == MdKind::Value && mod.lookup_global(gv_md->val_id)) {
                if (!mod.inline_sampler_global_idx.count(gv_md->val_id)) {
                    mod.inline_sampler_global_idx[gv_md->val_id] = next_idx++;
                }
            }
        }
    }

    parse_entry_list(mod, "air.vertex", AirStage::Vertex);
    parse_entry_list(mod, "air.fragment", AirStage::Fragment);
    parse_entry_list(mod, "air.kernel", AirStage::Compute);
    parse_entry_list(mod, "air.visible", AirStage::Visible);
    parse_entry_list(mod, "air.object", AirStage::Object);
    parse_entry_list(mod, "air.mesh", AirStage::Mesh);
    parse_entry_list(mod, "air.intersection", AirStage::Intersection);

    return true;
}

} // namespace nm::air
