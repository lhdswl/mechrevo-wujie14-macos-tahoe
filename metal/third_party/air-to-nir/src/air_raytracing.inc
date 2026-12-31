// SPDX-License-Identifier: BSD-2-Clause-Patent
// air_raytracing.inc — Apple Metal 3.2 Ray Tracing AIR -> RDNA3 (GFX11.0.3)
//                      Hardware BVH4 (`nir_bvh64_intersect_ray_amd`) lowering.
// Included inside AirToNirLowerer in air_to_nir.cpp.

    nir_def *rt_load_global(nir_def *addr, unsigned comps, unsigned align) {
        struct _nir_load_global_indices gidx{};
        gidx.access = static_cast<enum gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
        gidx.align_mul = align;
        gidx.align_offset = 0;
        return _nir_build_load_global(&b_, comps, 32, addr, gidx);
    }

    nir_def *rt_va_to_bvh_base(nir_def *va) {
        return nir_iand_imm(&b_, nir_ushr_imm(&b_, va, 3), 0x1FFFFFFFFFF8ull);
    }

    nir_def *rt_node_to_va(nir_def *global_node) {
        nir_def *a48 = nir_ishl_imm(&b_, nir_iand_imm(&b_, global_node, ~7ull), 3);
        return nir_ishr_imm(&b_, nir_ishl_imm(&b_, a48, 16), 16);
    }

    nir_def *rt_dot3(nir_def *a, nir_def *b) {
        nir_def *m = nir_fmul(&b_, a, b);
        return nir_fadd(&b_, nir_fadd(&b_, nir_channel(&b_, m, 0), nir_channel(&b_, m, 1)),
                        nir_channel(&b_, m, 2));
    }

    nir_def *rt_is_finite(nir_def *v) {
        return nir_ine_imm(&b_, nir_iand_imm(&b_, v, 0x7F800000), 0x7F800000);
    }

    bool lower_raytracing_call(const std::string &name,
                               const AirInst &inst,
                               const std::vector<AirVal> &args,
                               AirVal &out) {
        out.type_id = inst.type_id;
        /* Preserve IEEE inf/NaN/signed-zero on all synthesized traversal math:
         * axis-aligned rays produce frcp(0)=inf and users pass tmax=INFINITY,
         * which Mesa's nir_opt_algebraic mis-folds under nir_fp_fast_math
         * (e.g. is_not_positive(+inf)==true -> flt(thit, +inf) folded to false). */
        static constexpr unsigned kRtFpMathCtrl = nir_fp_preserve_sz_inf_nan;
        const unsigned saved_fp_math_ctrl = b_.fp_math_ctrl;
        struct RtFpCtrlGuard {
            unsigned &slot;
            unsigned saved;
            ~RtFpCtrlGuard() { slot = saved; }
        } fp_ctrl_guard{b_.fp_math_ctrl, saved_fp_math_ctrl};
        b_.fp_math_ctrl = kRtFpMathCtrl;

        if (name == "air.get_null_intersection_function_table") {
            out.is_ptr = true;
            out.ptr.kind = PtrKind::GlobalAddr;
            out.ptr.global_va = nir_imm_int64(&b_, 0);
            out.ptr.byte_offset = nir_imm_int(&b_, 0);
            return true;
        }
        if (name == "air.is_null_intersection_function_table") {
            nir_def *va = (!args.empty() && args[0].is_ptr) ? eval_icb_arg_va(args[0]) : nullptr;
            out.ssa = va ? nir_ieq_imm(&b_, va, 0) : nir_imm_true(&b_);
            return true;
        }

        if (name != "air.intersect" && !starts_with(name, "air.intersect.")) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported raytracing intrinsic: " + name);
        }

        if (args.size() < 5 || !args[0].ssa || !args[1].ssa || !args[2].ssa || !args[3].ssa ||
            !args[4].is_ptr) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, name + " missing ray or acceleration structure");
        }

        const bool has_instancing = contains(name, ".instancing") || contains(name, ".multi_level_instancing");
        const bool has_multi_level = contains(name, ".multi_level_instancing");
        if (has_multi_level && inst.type_id < cur_mod_->types.size() &&
            cur_mod_->types[inst.type_id].kind == TypeKind::Struct) {
            const AirType &chk_st = cur_mod_->types[inst.type_id];
            for (uint32_t ftid : chk_st.fields) {
                if (ftid < cur_mod_->types.size() && cur_mod_->types[ftid].kind == TypeKind::Array) {
                    return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC,
                                "multi-level instancing (>2 levels) not yet supported: " + name);
                }
            }
        }
        const bool has_tri_data = contains(name, ".triangle_data");
        const bool has_curve_data = contains(name, ".curve_data");
        const bool has_world_space = contains(name, ".world_space_data");
        const bool has_motion = contains(name, ".motion");
        const bool has_extended_limits = contains(name, ".extended_limits");

        nir_def *origin = resize_vec(args[0].ssa, 3);
        nir_def *dir = resize_vec(args[1].ssa, 3);
        if (origin->bit_size == 16) origin = nir_f2f32(&b_, origin);
        if (dir->bit_size == 16) dir = nir_f2f32(&b_, dir);
        nir_def *tmin = args[2].ssa;
        nir_def *tmax = args[3].ssa;
        if (tmin->bit_size == 16) tmin = nir_f2f32(&b_, tmin);
        if (tmax->bit_size == 16) tmax = nir_f2f32(&b_, tmax);

        nir_def *as_va = eval_icb_arg_va(args[4]);
        if (!as_va) as_va = nir_imm_int64(&b_, 0);

        size_t aidx = 5;
        nir_def *ray_mask = has_extended_limits
                                ? nir_imm_int(&b_, static_cast<int>(0xFFFFFFFFu))
                                : nir_imm_int(&b_, 0xFF);
        if (has_instancing && aidx < args.size() && !args[aidx].is_ptr && args[aidx].ssa) {
            ray_mask = as_u32(args[aidx++].ssa);
        }
        nir_def *motion_time = nir_imm_float(&b_, 0.0f);
        if (has_motion && aidx < args.size() && !args[aidx].is_ptr && args[aidx].ssa) {
            motion_time = args[aidx++].ssa;
            if (motion_time->bit_size == 16) motion_time = nir_f2f32(&b_, motion_time);
        }

        nir_def *ift_va = nir_imm_int64(&b_, 0);
        if (aidx < args.size() && args[aidx].is_ptr) {
            if (nir_def *v = eval_icb_arg_va(args[aidx])) ift_va = v;
            ++aidx;
        }
        /* Capture optional payload pointer (LocalAlloca / GlobalAddr) + i64 payload byte size */
        AirVal payload_arg{};
        bool has_payload_ptr = false;
        if (aidx < args.size() && args[aidx].is_ptr) {
            payload_arg = args[aidx++];
            has_payload_ptr = (payload_arg.ptr.kind != PtrKind::Invalid &&
                               payload_arg.ptr.kind != PtrKind::PredicatedOff &&
                               !payload_arg.ptr.is_null_or_dead_const);
        }
        bool has_const_payload_sz = false;
        uint64_t caller_payload_sz = 0u;
        if (aidx < args.size() && !args[aidx].is_ptr && args[aidx].ssa && args[aidx].ssa->bit_size == 64) {
            has_const_payload_sz = eval_const_u64(args[aidx].ssa, caller_payload_sz);
            if (has_const_payload_sz && caller_payload_sz == 0u) {
                has_payload_ptr = false;
            }
            ++aidx;
        }

        auto next_u32 = [&](uint32_t def_val) -> nir_def * {
            if (aidx < args.size() && !args[aidx].is_ptr && args[aidx].ssa && args[aidx].ssa->bit_size >= 16) {
                return as_u32(args[aidx++].ssa);
            }
            return nir_imm_int(&b_, static_cast<int>(def_val));
        };
        nir_def *winding    = next_u32(0u); /* 0=CW (Metal default), 1=CCW */
        nir_def *tri_cull   = next_u32(0u); /* 0=none, 1=front, 2=back */
        nir_def *geom_cull  = next_u32(0u); /* 0=none, 1=triangle, 2=bbox */
        nir_def *op_cull    = next_u32(0u); /* 0=none, 1=opaque, 2=non_opaque */
        nir_def *forced_op  = next_u32(0u); /* 0=none, 1=opaque, 2=non_opaque */
        nir_def *geom_type  = next_u32(3u); /* bit0=triangle, bit1=bbox */

        nir_def *accept_any = nir_imm_false(&b_);
        if (!args.empty() && !args.back().is_ptr && args.back().ssa) {
            accept_any = (args.back().ssa->bit_size == 1u)
                             ? args.back().ssa
                             : nir_ine_imm(&b_, args.back().ssa, 0);
        }

        /* M10B-2: Collect linked [[intersection(triangle/bounding_box)]] callbacks compatible
         * with this air.intersect.* call site (geometry kind, instancing, payload size). */
        struct RtIsectCand {
            std::string link_name;
            uint32_t fn_id = 0u;
            const LinkedFunctionTarget *target = nullptr;
            const AirModule *mod = nullptr;
            const AirFunction *fn = nullptr;
            const AirEntryPointMeta *ep = nullptr;
        };
        std::vector<RtIsectCand> tri_cands;
        std::vector<RtIsectCand> bbox_cands;
        if (!opts_.linked_functions.empty()) {
            std::vector<std::string> sorted_names;
            sorted_names.reserve(opts_.linked_functions.size());
            for (const auto &kv : opts_.linked_functions) {
                sorted_names.push_back(kv.first);
            }
            std::sort(sorted_names.begin(), sorted_names.end());

            std::unordered_set<uint32_t> seen_tri_ids;
            std::unordered_set<uint32_t> seen_bbox_ids;
            for (const std::string &lname : sorted_names) {
                const auto &tgt = opts_.linked_functions.at(lname);
                if (!tgt.module) continue;
                const AirEntryPointMeta *ep = nullptr;
                for (const auto &e : tgt.module->entries) {
                    if (e.stage == AirStage::Intersection && e.func_name == tgt.entry_name) {
                        ep = &e;
                        break;
                    }
                }
                if (!ep) continue;
                if (ep->intersection_geom != 1u && ep->intersection_geom != 2u) continue;
                if (ep->intersection_instancing && !has_instancing) continue;
                bool callee_needs_payload = false;
                for (const auto &am : ep->inputs) {
                    if (am.kind == AirArgKind::Payload) {
                        callee_needs_payload = true;
                        break;
                    }
                }
                if (callee_needs_payload) {
                    if (!has_payload_ptr) continue;
                    if (has_const_payload_sz && ep->payload_size > 0u &&
                        ep->payload_size != caller_payload_sz) {
                        continue;
                    }
                }
                const AirFunction *cfn = tgt.module->find_function_by_name(tgt.entry_name);
                if (!cfn || cfn->is_declaration) continue;
                const uint32_t fid = ninpia_rt_fn_name_id(lname.c_str());
                if (fid == NINPIA_IFT_ENTRY_NONE || fid == NINPIA_IFT_ENTRY_OPAQUE_TRI) continue;

                RtIsectCand c;
                c.link_name = lname;
                c.fn_id = fid;
                c.target = &tgt;
                c.mod = tgt.module.get();
                c.fn = cfn;
                c.ep = ep;
                if (ep->intersection_geom == 1u) {
                    if (seen_tri_ids.insert(fid).second) tri_cands.push_back(std::move(c));
                } else if (ep->intersection_geom == 2u) {
                    if (seen_bbox_ids.insert(fid).second) bbox_cands.push_back(std::move(c));
                }
            }
            /* Hoist air.static_init constructors for candidate modules above the BVH loop
             * so initialized globals dominate every conditional switch(fid) branch. */
            for (const auto &c : tri_cands) {
                if (!ensure_module_initialized(*c.mod, &c.target->func_constants)) return false;
            }
            for (const auto &c : bbox_cands) {
                if (!ensure_module_initialized(*c.mod, &c.target->func_constants)) return false;
            }
            b_.fp_math_ctrl = kRtFpMathCtrl;
        }

        auto emit_isect_callback = [&](const RtIsectCand &cand,
                                       nir_def *cb_prim_id,
                                       nir_def *cb_geom_id,
                                       nir_def *cb_inst_id,
                                       nir_def *cb_user_id,
                                       nir_def *cb_bary_v2,
                                       nir_def *cb_dist,
                                       nir_def *cb_front,
                                       nir_def *cb_cur_o,
                                       nir_def *cb_cur_d,
                                       nir_def *cb_cur_tmax,
                                       nir_variable *out_accept_var,
                                       nir_variable *out_cont_var,
                                       nir_variable *out_dist_var) -> bool {
            std::unordered_map<uint32_t, const AirArgMeta *> arg_meta;
            for (const auto &am : cand.ep->inputs) {
                arg_meta[am.arg_index] = &am;
            }
            const size_t nargs = cand.fn->arg_value_ids.size();
            std::vector<AirVal> cargs(nargs);
            const AirModule *saved_mod = cur_mod_;
            cur_mod_ = cand.mod;

            auto coerce_val = [&](nir_def *d, uint32_t atid) -> nir_def * {
                uint32_t nc = 1u, bs = 32u;
                bool fp = false;
                if (!d || !get_vec_info(atid, nc, bs, fp)) return d;
                if (d->num_components != nc) d = resize_vec(d, nc);
                if (fp) {
                    if (d->bit_size != bs) {
                        d = (bs == 16u) ? nir_f2f16(&b_, d) : nir_f2f32(&b_, d);
                    }
                } else {
                    if (d->bit_size != bs) {
                        if (bs == 1u) d = nir_ine_imm(&b_, d, 0);
                        else if (d->bit_size == 1u) d = nir_b2iN(&b_, d, bs);
                        else d = nir_u2uN(&b_, d, bs);
                    }
                }
                return d;
            };

            for (size_t ai = 0; ai < nargs; ++ai) {
                const uint32_t atid = (ai < cand.fn->arg_type_ids.size()) ? cand.fn->arg_type_ids[ai] : 0u;
                auto mit = arg_meta.find(static_cast<uint32_t>(ai));
                if (mit == arg_meta.end() || !mit->second) {
                    cargs[ai] = make_zero_val(atid);
                    continue;
                }
                const AirArgMeta &am = *mit->second;
                AirVal av{};
                av.type_id = atid;
                switch (am.kind) {
                    case AirArgKind::Buffer:
                    case AirArgKind::ArgumentBuffer: {
                        const uint32_t slot = am.location_index;
                        if (slot < NINPIA_IFT_MAX_BUFFERS) {
                            nir_def *va_pair = rt_load_global(
                                nir_iadd_imm(&b_, ift_va,
                                             static_cast<int64_t>(NINPIA_IFT_BUF_VA_OFFSET + slot * 8u)),
                                2, 8);
                            PointerRef p{};
                            p.kind = PtrKind::GlobalAddr;
                            p.global_va = nir_pack_64_2x32(&b_, va_pair);
                            p.byte_offset = nir_imm_int(&b_, 0);
                            p.is_constant_space = (am.address_space == 2u);
                            p.access = am.access ? am.access : 1u;
                            if (atid < cand.mod->types.size() &&
                                cand.mod->types[atid].kind == TypeKind::Pointer) {
                                p.pointee_tid = cand.mod->types[atid].elem_type;
                                av.is_ptr = true;
                                av.ptr = std::move(p);
                            } else {
                                if (!lower_load(p, atid, am.type_align ? am.type_align : 4u, av)) {
                                    cur_mod_ = saved_mod;
                                    return false;
                                }
                            }
                        } else {
                            av = make_zero_val(atid);
                        }
                        break;
                    }
                    case AirArgKind::Payload:
                        av = payload_arg;
                        break;
                    case AirArgKind::InstanceId:
                        av.ssa = coerce_val(cb_inst_id, atid);
                        break;
                    case AirArgKind::UserInstanceId:
                        av.ssa = coerce_val(cb_user_id, atid);
                        break;
                    case AirArgKind::PrimitiveId:
                        av.ssa = coerce_val(cb_prim_id, atid);
                        break;
                    case AirArgKind::GeometryId:
                        av.ssa = coerce_val(cb_geom_id, atid);
                        break;
                    case AirArgKind::BarycentricCoord:
                        av.ssa = coerce_val(cb_bary_v2, atid);
                        break;
                    case AirArgKind::Distance:
                        av.ssa = coerce_val(cb_dist, atid);
                        break;
                    case AirArgKind::FrontFacing:
                        av.ssa = coerce_val(cb_front, atid);
                        break;
                    case AirArgKind::RayOrigin:
                        av.ssa = coerce_val(cb_cur_o, atid);
                        break;
                    case AirArgKind::RayDirection:
                        av.ssa = coerce_val(cb_cur_d, atid);
                        break;
                    case AirArgKind::WorldSpaceOrigin:
                        av.ssa = coerce_val(origin, atid);
                        break;
                    case AirArgKind::WorldSpaceDirection:
                        av.ssa = coerce_val(dir, atid);
                        break;
                    case AirArgKind::RayMinDistance:
                        av.ssa = coerce_val(tmin, atid);
                        break;
                    case AirArgKind::RayMaxDistance:
                        av.ssa = coerce_val(cb_cur_tmax, atid);
                        break;
                    case AirArgKind::RayTime:
                        av.ssa = coerce_val(motion_time, atid);
                        break;
                    case AirArgKind::CurveParameter:
                        av.ssa = coerce_val(nir_imm_float(&b_, 0.0f), atid);
                        break;
                    default:
                        av = make_zero_val(atid);
                        break;
                }
                cargs[ai] = std::move(av);
            }
            cur_mod_ = saved_mod;

            AirVal cb_ret{};
            if (!inline_call_target(*cand.mod, *cand.fn, cargs, UINT32_MAX, cb_ret,
                                    &cand.target->func_constants)) {
                return false;
            }
            b_.fp_math_ctrl = kRtFpMathCtrl;

            auto as_i1 = [&](nir_def *d) -> nir_def * {
                if (!d) return nir_imm_false(&b_);
                return (d->bit_size == 1u) ? d : nir_ine_imm(&b_, d, 0);
            };
            nir_def *acc = nir_imm_false(&b_);
            nir_def *cont = nir_imm_true(&b_);
            nir_def *ret_dist = cb_dist;
            if (cb_ret.is_agg) {
                for (const auto &om : cand.ep->outputs) {
                    if (om.struct_elem_index >= cb_ret.agg.size()) continue;
                    nir_def *fv = cb_ret.agg[om.struct_elem_index].ssa;
                    if (!fv) continue;
                    if (om.kind == AirOutputKind::AcceptIntersection) {
                        acc = as_i1(fv);
                    } else if (om.kind == AirOutputKind::ContinueSearch) {
                        cont = as_i1(fv);
                    } else if (om.kind == AirOutputKind::IntersectionDistance) {
                        ret_dist = (fv->bit_size == 16u) ? nir_f2f32(&b_, fv) : fv;
                    }
                }
            } else if (cb_ret.ssa) {
                if (cand.ep->outputs.size() == 1u &&
                    cand.ep->outputs[0].kind == AirOutputKind::ContinueSearch) {
                    cont = as_i1(cb_ret.ssa);
                } else {
                    acc = as_i1(cb_ret.ssa);
                }
            }
            nir_store_var(&b_, out_accept_var, acc, 0x1);
            nir_store_var(&b_, out_cont_var, cont, 0x1);
            if (out_dist_var) {
                nir_store_var(&b_, out_dist_var, ret_dist, 0x1);
            }
            return true;
        };

        /* GFX11 hardware BVH4 descriptor covering full 48-bit VA space:
         *   bvh_size = 1ull << 42 (64B blocks -> 2^48 bytes)
         *   box_sort_enable = BIT(63-32) = 0x80000000 in dword1
         *   triangle_return_mode = BIT(120-96) = BIT(24) in dword3
         *   pointer_flags_en = 0 (cull/winding/opacity evaluated in NIR for exact Metal semantics) */
        nir_def *bvh_desc = nir_imm_ivec4(&b_,
                                          0,
                                          static_cast<int>(0x80000000u),
                                          static_cast<int>(0xFFFFFFFFu),
                                          static_cast<int>(0x810003FFu));

        /* Traversal stack & state (48 x u32 = 192B < 256B -> pure VGPRs, 0B scratch;
         * handles up to depth 16 = 8-level TLAS + 8-level BLAS = 65K x 65K!). */
        constexpr uint32_t kRtStackCap = 48u;
        nir_variable *stack_var         = create_temp_var(glsl_array_type(glsl_uint_type(), kRtStackCap, 0), "rt_stk");
        nir_variable *sp_var            = create_temp_var(glsl_uint_type(), "rt_sp");
        nir_variable *top_stack_var     = create_temp_var(glsl_uint_type(), "rt_top");
        nir_variable *cur_node_var      = create_temp_var(glsl_uint_type(), "rt_node");
        nir_variable *bvh_base_var      = create_temp_var(glsl_uint64_t_type(), "rt_base");
        nir_variable *cur_o_var         = create_temp_var(glsl_vec_type(3), "rt_co");
        nir_variable *cur_d_var         = create_temp_var(glsl_vec_type(3), "rt_cd");
        nir_variable *cur_inv_d_var     = create_temp_var(glsl_vec_type(3), "rt_cid");
        nir_variable *cur_tmax_var      = create_temp_var(glsl_float_type(), "rt_tmax");
        nir_variable *cur_inst_id_var   = create_temp_var(glsl_uint_type(), "rt_cid_i");
        nir_variable *cur_user_id_var   = create_temp_var(glsl_uint_type(), "rt_cuid_i");
        nir_variable *cur_inst_flg_var  = create_temp_var(glsl_uint_type(), "rt_ciflg");
        nir_variable *cur_inst_va_var   = create_temp_var(glsl_uint64_t_type(), "rt_civa");

        nir_variable *hit_type_var      = create_temp_var(glsl_uint_type(), "rt_htype");
        nir_variable *hit_dist_var      = create_temp_var(glsl_float_type(), "rt_hdist");
        nir_variable *hit_prim_var      = create_temp_var(glsl_uint_type(), "rt_hprim");
        nir_variable *hit_geom_var      = create_temp_var(glsl_uint_type(), "rt_hgeom");
        nir_variable *hit_inst_var      = create_temp_var(glsl_uint_type(), "rt_hinst");
        nir_variable *hit_user_var      = create_temp_var(glsl_uint_type(), "rt_huser");
        nir_variable *hit_bary_var      = create_temp_var(glsl_vec_type(2), "rt_hbary");
        nir_variable *hit_front_var     = create_temp_var(glsl_bool_type(), "rt_hfront");
        nir_variable *hit_inst_va_var   = create_temp_var(glsl_uint64_t_type(), "rt_hiva");

        nir_store_var(&b_, hit_type_var,    nir_imm_int(&b_, 0), 0x1);
        nir_store_var(&b_, hit_dist_var,    tmax, 0x1);
        nir_store_var(&b_, hit_prim_var,    nir_imm_int(&b_, 0), 0x1);
        nir_store_var(&b_, hit_geom_var,    nir_imm_int(&b_, 0), 0x1);
        nir_store_var(&b_, hit_inst_var,    nir_imm_int(&b_, 0), 0x1);
        nir_store_var(&b_, hit_user_var,    nir_imm_int(&b_, 0), 0x1);
        nir_store_var(&b_, hit_bary_var,    nir_imm_vec2(&b_, 0.0f, 0.0f), 0x3);
        nir_store_var(&b_, hit_front_var,   nir_imm_false(&b_), 0x1);
        nir_store_var(&b_, hit_inst_va_var, nir_imm_int64(&b_, 0), 0x1);

        nir_def *root_inv_dir = nir_frcp(&b_, dir);
        nir_def *valid_ray = nir_iand(&b_, nir_ine_imm(&b_, as_va, 0), nir_fge(&b_, tmax, tmin));

        nir_push_if(&b_, valid_ray);
        {
            /* Load header.bvh_offset (+8) and header.root_node_id (+12) */
            nir_def *hdr_off_root = rt_load_global(nir_iadd_imm(&b_, as_va, 8), 2, 8);
            nir_def *bvh_off      = nir_channel(&b_, hdr_off_root, 0);
            nir_def *root_node    = nir_channel(&b_, hdr_off_root, 1);

            nir_push_if(&b_, nir_ine_imm(&b_, root_node, static_cast<int>(0xFFFFFFFFu)));
            {
                nir_def *root_bvh_base = rt_va_to_bvh_base(nir_iadd(&b_, as_va, nir_u2u64(&b_, bvh_off)));

                nir_store_var(&b_, sp_var,           nir_imm_int(&b_, 0), 0x1);
                nir_store_var(&b_, top_stack_var,    nir_imm_int(&b_, static_cast<int>(0xFFFFFFFFu)), 0x1);
                nir_store_var(&b_, cur_node_var,     root_node, 0x1);
                nir_store_var(&b_, bvh_base_var,     root_bvh_base, 0x1);
                nir_store_var(&b_, cur_o_var,        origin, 0x7);
                nir_store_var(&b_, cur_d_var,        dir, 0x7);
                nir_store_var(&b_, cur_inv_d_var,    root_inv_dir, 0x7);
                nir_store_var(&b_, cur_tmax_var,     tmax, 0x1);
                nir_store_var(&b_, cur_inst_id_var,  nir_imm_int(&b_, 0), 0x1);
                nir_store_var(&b_, cur_user_id_var,  nir_imm_int(&b_, 0), 0x1);
                nir_store_var(&b_, cur_inst_flg_var, nir_imm_int(&b_, 0), 0x1);
                nir_store_var(&b_, cur_inst_va_var,  nir_imm_int64(&b_, 0), 0x1);

                nir_def *winding_ccw = nir_ine_imm(&b_, winding, 0);
                nir_def *allow_tri = nir_iand(&b_,
                                              nir_ieq_imm(&b_, nir_iand_imm(&b_, geom_cull, 1), 0),
                                              nir_ine_imm(&b_, nir_iand_imm(&b_, geom_type, 1), 0));
                nir_def *allow_aabb = nir_iand(&b_,
                                               nir_ieq_imm(&b_, nir_iand_imm(&b_, geom_cull, 2), 0),
                                               nir_ine_imm(&b_, nir_iand_imm(&b_, geom_type, 2), 0));

                nir_push_loop(&b_);
                {
                    nir_def *cnode = nir_load_var(&b_, cur_node_var);
                    nir_push_if(&b_, nir_ieq_imm(&b_, cnode, static_cast<int>(0xFFFFFFFFu)));
                    {
                        nir_def *sp = nir_load_var(&b_, sp_var);
                        nir_def *top_sp = nir_load_var(&b_, top_stack_var);
                        if (has_instancing) {
                            nir_push_if(&b_, nir_ieq(&b_, sp, top_sp));
                            {
                                nir_store_var(&b_, top_stack_var,    nir_imm_int(&b_, static_cast<int>(0xFFFFFFFFu)), 0x1);
                                nir_store_var(&b_, bvh_base_var,     root_bvh_base, 0x1);
                                nir_store_var(&b_, cur_o_var,        origin, 0x7);
                                nir_store_var(&b_, cur_d_var,        dir, 0x7);
                                nir_store_var(&b_, cur_inv_d_var,    root_inv_dir, 0x7);
                                nir_store_var(&b_, cur_inst_id_var,  nir_imm_int(&b_, 0), 0x1);
                                nir_store_var(&b_, cur_user_id_var,  nir_imm_int(&b_, 0), 0x1);
                                nir_store_var(&b_, cur_inst_flg_var, nir_imm_int(&b_, 0), 0x1);
                                nir_store_var(&b_, cur_inst_va_var,  nir_imm_int64(&b_, 0), 0x1);
                            }
                            nir_pop_if(&b_, nullptr);
                        }
                        nir_push_if(&b_, nir_ieq_imm(&b_, sp, 0));
                        {
                            nir_jump(&b_, nir_jump_break);
                        }
                        nir_pop_if(&b_, nullptr);

                        nir_def *sp_dec = nir_iadd_imm(&b_, sp, -1);
                        nir_store_var(&b_, sp_var, sp_dec, 0x1);
                        nir_deref_instr *sd = nir_build_deref_array(&b_, nir_build_deref_var(&b_, stack_var), sp_dec);
                        nir_store_var(&b_, cur_node_var, nir_load_deref(&b_, sd), 0x1);
                    }
                    nir_pop_if(&b_, nullptr);

                    nir_def *node = nir_load_var(&b_, cur_node_var);
                    /* Default next node is INVALID (pop on next iter) unless overridden below */
                    nir_store_var(&b_, cur_node_var, nir_imm_int(&b_, static_cast<int>(0xFFFFFFFFu)), 0x1);

                    nir_def *ntype = nir_iand_imm(&b_, node, 7);
                    nir_def *gnode = nir_iadd(&b_, nir_load_var(&b_, bvh_base_var), nir_u2u64(&b_, node));

                    nir_def *is_box = nir_ieq_imm(&b_, ntype, 5);
                    nir_def *is_tri = nir_ieq_imm(&b_, ntype, 0);

                    /* Unified hardware image_bvh64_intersect_ray for BOX32 (5) & TRIANGLE (0) */
                    nir_push_if(&b_, nir_ior(&b_, is_box, is_tri));
                    {
                        nir_def *hw_res = _nir_build_bvh64_intersect_ray_amd(
                            &b_, 32,
                            bvh_desc,
                            nir_unpack_64_2x32(&b_, gnode),
                            nir_load_var(&b_, cur_tmax_var),
                            nir_load_var(&b_, cur_o_var),
                            nir_load_var(&b_, cur_d_var),
                            nir_load_var(&b_, cur_inv_d_var));

                        nir_push_if(&b_, is_box);
                        {
                            /* Push children 3, 2, 1 (reverse order so closest is popped first);
                             * descend directly into child 0 without touching the stack. */
                            for (int ci = 3; ci >= 1; --ci) {
                                nir_def *ch = nir_channel(&b_, hw_res, static_cast<unsigned>(ci));
                                nir_def *sp = nir_load_var(&b_, sp_var);
                                nir_def *do_push = nir_iand(&b_,
                                                            nir_ine_imm(&b_, ch, static_cast<int>(0xFFFFFFFFu)),
                                                            nir_ult_imm(&b_, sp, kRtStackCap));
                                nir_push_if(&b_, do_push);
                                {
                                    nir_deref_instr *sd = nir_build_deref_array(
                                        &b_, nir_build_deref_var(&b_, stack_var), sp);
                                    nir_store_deref(&b_, sd, ch, 0x1);
                                    nir_store_var(&b_, sp_var, nir_iadd_imm(&b_, sp, 1), 0x1);
                                }
                                nir_pop_if(&b_, nullptr);
                            }
                            nir_store_var(&b_, cur_node_var, nir_channel(&b_, hw_res, 0), 0x1);
                        }
                        nir_push_else(&b_, nullptr);
                        {
                            /* Hardware TRIANGLE hit decoding (triangle_return_mode=1):
                             *   hw_res = (t_num, t_den, u_num, v_num) */
                            nir_push_if(&b_, allow_tri);
                            {
                                nir_def *t_num = nir_channel(&b_, hw_res, 0);
                                nir_def *t_den = nir_channel(&b_, hw_res, 1);
                                nir_def *t_val = nir_fdiv(&b_, t_num, t_den);

                                nir_def *cur_tm = nir_load_var(&b_, cur_tmax_var);
                                nir_def *has_hit = nir_ine_imm(&b_, nir_load_var(&b_, hit_type_var), 0);
                                nir_def *better_t = nir_bcsel(&b_, has_hit,
                                                              nir_flt(&b_, t_val, cur_tm),
                                                              nir_fge(&b_, cur_tm, t_val));
                                nir_def *t_ok = nir_iand(&b_,
                                                         nir_iand(&b_, nir_fge(&b_, t_val, tmin),
                                                                  rt_is_finite(t_val)),
                                                         better_t);
                                nir_push_if(&b_, t_ok);
                                {
                                    nir_def *iflg = nir_load_var(&b_, cur_inst_flg_var);
                                    nir_def *inst_no_cull = nir_ine_imm(&b_, nir_iand_imm(&b_, iflg, 1), 0);
                                    nir_def *inst_ccw     = nir_ine_imm(&b_, nir_iand_imm(&b_, iflg, 2), 0);
                                    nir_def *eff_ccw      = nir_ior(&b_, inst_ccw, winding_ccw);
                                    nir_def *front        = nir_bcsel(&b_, eff_ccw,
                                                                      nir_fgt_imm(&b_, t_den, 0.0f),
                                                                      nir_flt_imm(&b_, t_den, 0.0f));
                                    nir_def *cull_f = nir_iand(&b_, nir_ieq_imm(&b_, tri_cull, 1), front);
                                    nir_def *cull_b = nir_iand(&b_, nir_ieq_imm(&b_, tri_cull, 2), nir_inot(&b_, front));
                                    nir_def *face_ok = nir_ior(&b_, inst_no_cull,
                                                               nir_inot(&b_, nir_ior(&b_, cull_f, cull_b)));
                                    nir_push_if(&b_, face_ok);
                                    {
                                        nir_def *nva = rt_node_to_va(gnode);
                                        nir_def *tmeta = rt_load_global(nir_iadd_imm(&b_, nva, 48), 3, 16);
                                        nir_def *prim_id = nir_channel(&b_, tmeta, 0);
                                        nir_def *gid_flg = nir_channel(&b_, tmeta, 1);
                                        nir_def *geom_id = nir_iand_imm(&b_, gid_flg, 0x0FFFFFFF);
                                        nir_def *is_op   = nir_ine_imm(&b_, nir_iand_imm(&b_, gid_flg, static_cast<int>(1u << 31)), 0);
                                        is_op = nir_bcsel(&b_, nir_ine_imm(&b_, nir_iand_imm(&b_, iflg, 4), 0),
                                                          nir_imm_true(&b_), is_op);
                                        is_op = nir_bcsel(&b_, nir_ine_imm(&b_, nir_iand_imm(&b_, iflg, 8), 0),
                                                          nir_imm_false(&b_), is_op);
                                        is_op = nir_bcsel(&b_, nir_ieq_imm(&b_, forced_op, 1), nir_imm_true(&b_), is_op);
                                        is_op = nir_bcsel(&b_, nir_ieq_imm(&b_, forced_op, 2), nir_imm_false(&b_), is_op);

                                        nir_def *op_culled = nir_ior(
                                            &b_,
                                            nir_iand(&b_, nir_ieq_imm(&b_, op_cull, 1), is_op),
                                            nir_iand(&b_, nir_ieq_imm(&b_, op_cull, 2), nir_inot(&b_, is_op)));

                                        nir_push_if(&b_, nir_inot(&b_, op_culled));
                                        {
                                            nir_def *bary_u = nir_fdiv(&b_, nir_channel(&b_, hw_res, 2), t_den);
                                            nir_def *bary_v = nir_fdiv(&b_, nir_channel(&b_, hw_res, 3), t_den);
                                            nir_def *bary_v2 = nir_vec2(&b_, bary_u, bary_v);

                                            /* If non-opaque and IFT is bound, dispatch opaque-tri or dynamic callback */
                                            nir_variable *ift_ok_var = create_temp_var(glsl_bool_type(), "rt_iftok");
                                            nir_variable *ift_cont_var = create_temp_var(glsl_bool_type(), "rt_iftcont");
                                            nir_store_var(&b_, ift_ok_var, nir_imm_true(&b_), 0x1);
                                            nir_store_var(&b_, ift_cont_var, nir_imm_true(&b_), 0x1);

                                            nir_def *check_ift = nir_iand(&b_, nir_ine_imm(&b_, ift_va, 0), nir_inot(&b_, is_op));
                                            nir_push_if(&b_, check_ift);
                                            {
                                                nir_def *g_ift = nir_channel(&b_, tmeta, 2);
                                                nir_def *i_ift = nir_ushr_imm(&b_, iflg, 8);
                                                nir_def *idx_ift = nir_iadd(&b_, g_ift, i_ift);
                                                nir_def *ift_cnt = rt_load_global(ift_va, 1, 4);
                                                nir_store_var(&b_, ift_ok_var, nir_imm_false(&b_), 0x1);
                                                nir_push_if(&b_, nir_ult(&b_, idx_ift, ift_cnt));
                                                {
                                                    nir_def *eaddr = nir_iadd(&b_,
                                                                              nir_iadd_imm(&b_, ift_va, NINPIA_IFT_ENTRIES_OFFSET),
                                                                              nir_u2u64(&b_, nir_ishl_imm(&b_, idx_ift, 2)));
                                                    nir_def *fid = rt_load_global(eaddr, 1, 4);
                                                    nir_push_if(&b_, nir_ieq_imm(&b_, fid, static_cast<int>(NINPIA_IFT_ENTRY_OPAQUE_TRI)));
                                                    {
                                                        nir_store_var(&b_, ift_ok_var, nir_imm_true(&b_), 0x1);
                                                    }
                                                    if (!tri_cands.empty()) {
                                                        nir_push_else(&b_, nullptr);
                                                        {
                                                            std::vector<nir_if *> cifs;
                                                            cifs.reserve(tri_cands.size());
                                                            for (size_t ci = 0; ci < tri_cands.size(); ++ci) {
                                                                nir_if *cif = nir_push_if(
                                                                    &b_, nir_ieq_imm(&b_, fid, static_cast<int>(tri_cands[ci].fn_id)));
                                                                cifs.push_back(cif);
                                                                if (!emit_isect_callback(
                                                                        tri_cands[ci],
                                                                        prim_id, geom_id,
                                                                        nir_load_var(&b_, cur_inst_id_var),
                                                                        nir_load_var(&b_, cur_user_id_var),
                                                                        bary_v2, t_val, front,
                                                                        nir_load_var(&b_, cur_o_var),
                                                                        nir_load_var(&b_, cur_d_var),
                                                                        nir_load_var(&b_, cur_tmax_var),
                                                                        ift_ok_var, ift_cont_var, nullptr)) {
                                                                    return false;
                                                                }
                                                                if (ci + 1u < tri_cands.size()) {
                                                                    nir_push_else(&b_, cif);
                                                                }
                                                            }
                                                            for (auto it = cifs.rbegin(); it != cifs.rend(); ++it) {
                                                                nir_pop_if(&b_, *it);
                                                            }
                                                        }
                                                    }
                                                    nir_pop_if(&b_, nullptr);
                                                }
                                                nir_pop_if(&b_, nullptr);
                                            }
                                            nir_pop_if(&b_, nullptr);

                                            nir_push_if(&b_, nir_load_var(&b_, ift_ok_var));
                                            {
                                                nir_store_var(&b_, hit_type_var,    nir_imm_int(&b_, 1), 0x1);
                                                nir_store_var(&b_, hit_dist_var,    t_val, 0x1);
                                                nir_store_var(&b_, cur_tmax_var,    t_val, 0x1);
                                                nir_store_var(&b_, hit_prim_var,    prim_id, 0x1);
                                                nir_store_var(&b_, hit_geom_var,    geom_id, 0x1);
                                                nir_store_var(&b_, hit_inst_var,    nir_load_var(&b_, cur_inst_id_var), 0x1);
                                                nir_store_var(&b_, hit_user_var,    nir_load_var(&b_, cur_user_id_var), 0x1);
                                                nir_store_var(&b_, hit_bary_var,    bary_v2, 0x3);
                                                nir_store_var(&b_, hit_front_var,   front, 0x1);
                                                nir_store_var(&b_, hit_inst_va_var, nir_load_var(&b_, cur_inst_va_var), 0x1);
                                                nir_push_if(&b_, accept_any);
                                                {
                                                    nir_jump(&b_, nir_jump_break);
                                                }
                                                nir_pop_if(&b_, nullptr);
                                            }
                                            nir_pop_if(&b_, nullptr);

                                            nir_push_if(&b_, nir_inot(&b_, nir_load_var(&b_, ift_cont_var)));
                                            {
                                                nir_jump(&b_, nir_jump_break);
                                            }
                                            nir_pop_if(&b_, nullptr);
                                        }
                                        nir_pop_if(&b_, nullptr);
                                    }
                                    nir_pop_if(&b_, nullptr);
                                }
                                nir_pop_if(&b_, nullptr);
                            }
                            nir_pop_if(&b_, nullptr);
                        }
                        nir_pop_if(&b_, nullptr);
                    }
                    nir_push_else(&b_, nullptr);
                    {
                        if (has_instancing) {
                            nir_push_if(&b_, nir_ieq_imm(&b_, ntype, 6));
                            {
                                /* TLAS Instance Node (128B) */
                                nir_def *iva = rt_node_to_va(gnode);
                                nir_def *iw0 = rt_load_global(iva, 4, 16);
                                nir_def *blas_base = nir_pack_64_2x32(&b_, nir_channels(&b_, iw0, 0x3));
                                nir_def *user_id = nir_channel(&b_, iw0, 2);
                                nir_def *mflags  = nir_channel(&b_, iw0, 3);
                                nir_def *iopts   = nir_iand_imm(&b_, nir_ushr_imm(&b_, mflags, 8), 0xFF);
                                nir_def *iift    = nir_ushr_imm(&b_, mflags, 16);

                                nir_def *iw4 = rt_load_global(nir_iadd_imm(&b_, iva, 64), 4, 16);
                                nir_def *inst_id   = nir_channel(&b_, iw4, 0);
                                nir_def *blas_root = nir_channel(&b_, iw4, 2);
                                nir_def *imask     = has_extended_limits
                                                         ? nir_channel(&b_, iw4, 3)
                                                         : nir_iand_imm(&b_, mflags, 0xFF);
                                nir_def *rmask     = has_extended_limits
                                                         ? ray_mask
                                                         : nir_iand_imm(&b_, ray_mask, 0xFF);

                                nir_def *enter = nir_iand(&b_,
                                                          nir_ine_imm(&b_, nir_iand(&b_, imask, rmask), 0),
                                                          nir_ine_imm(&b_, blas_root, static_cast<int>(0xFFFFFFFFu)));
                                nir_push_if(&b_, enter);
                                {
                                    nir_def *r0 = rt_load_global(nir_iadd_imm(&b_, iva, 16), 4, 16);
                                    nir_def *r1 = rt_load_global(nir_iadd_imm(&b_, iva, 32), 4, 16);
                                    nir_def *r2 = rt_load_global(nir_iadd_imm(&b_, iva, 48), 4, 16);
                                    nir_def *r0v = nir_channels(&b_, r0, 0x7);
                                    nir_def *r1v = nir_channels(&b_, r1, 0x7);
                                    nir_def *r2v = nir_channels(&b_, r2, 0x7);
                                    nir_def *obj_o = nir_vec3(&b_,
                                                              nir_fadd(&b_, rt_dot3(r0v, origin), nir_channel(&b_, r0, 3)),
                                                              nir_fadd(&b_, rt_dot3(r1v, origin), nir_channel(&b_, r1, 3)),
                                                              nir_fadd(&b_, rt_dot3(r2v, origin), nir_channel(&b_, r2, 3)));
                                    nir_def *obj_d = nir_vec3(&b_,
                                                              rt_dot3(r0v, dir),
                                                              rt_dot3(r1v, dir),
                                                              rt_dot3(r2v, dir));
                                    nir_store_var(&b_, top_stack_var,    nir_load_var(&b_, sp_var), 0x1);
                                    nir_store_var(&b_, bvh_base_var,     blas_base, 0x1);
                                    nir_store_var(&b_, cur_o_var,        obj_o, 0x7);
                                    nir_store_var(&b_, cur_d_var,        obj_d, 0x7);
                                    nir_store_var(&b_, cur_inv_d_var,    nir_frcp(&b_, obj_d), 0x7);
                                    nir_store_var(&b_, cur_inst_id_var,  inst_id, 0x1);
                                    nir_store_var(&b_, cur_user_id_var,  user_id, 0x1);
                                    nir_store_var(&b_, cur_inst_flg_var, nir_ior(&b_, iopts, nir_ishl_imm(&b_, iift, 8)), 0x1);
                                    nir_store_var(&b_, cur_inst_va_var,  iva, 0x1);
                                    nir_store_var(&b_, cur_node_var,     blas_root, 0x1);
                                }
                                nir_pop_if(&b_, nullptr);
                            }
                            nir_pop_if(&b_, nullptr);
                        }
                        /* Procedural AABB Leaf Node (7) */
                        nir_push_if(&b_, nir_iand(&b_, nir_ieq_imm(&b_, ntype, 7), allow_aabb));
                        {
                            nir_def *ava = rt_node_to_va(gnode);
                            nir_def *bmin = rt_load_global(nir_iadd_imm(&b_, ava, 16), 3, 4);
                            nir_def *bmax = rt_load_global(nir_iadd_imm(&b_, ava, 28), 3, 4);
                            nir_def *co = nir_load_var(&b_, cur_o_var);
                            nir_def *cid = nir_load_var(&b_, cur_inv_d_var);
                            nir_def *t0 = nir_fmul(&b_, nir_fsub(&b_, bmin, co), cid);
                            nir_def *t1 = nir_fmul(&b_, nir_fsub(&b_, bmax, co), cid);
                            nir_def *tmin_v = nir_fmin(&b_, t0, t1);
                            nir_def *tmax_v = nir_fmax(&b_, t0, t1);
                            nir_def *tnear = nir_fmax(&b_, nir_fmax(&b_, nir_channel(&b_, tmin_v, 0),
                                                                    nir_channel(&b_, tmin_v, 1)),
                                                      nir_channel(&b_, tmin_v, 2));
                            nir_def *tfar  = nir_fmin(&b_, nir_fmin(&b_, nir_channel(&b_, tmax_v, 0),
                                                                    nir_channel(&b_, tmax_v, 1)),
                                                      nir_channel(&b_, tmax_v, 2));
                            nir_def *thit = nir_fmax(&b_, tnear, tmin);
                            nir_def *cur_tm = nir_load_var(&b_, cur_tmax_var);
                            nir_def *has_hit_a = nir_ine_imm(&b_, nir_load_var(&b_, hit_type_var), 0);
                            nir_def *better_ta = nir_bcsel(&b_, has_hit_a,
                                                           nir_flt(&b_, thit, cur_tm),
                                                           nir_fge(&b_, cur_tm, thit));
                            nir_def *aabb_hit = nir_iand(&b_,
                                                         nir_iand(&b_, nir_fge(&b_, tfar, tnear),
                                                                  rt_is_finite(thit)),
                                                         nir_iand(&b_, nir_fge(&b_, tfar, thit),
                                                                  better_ta));
                            nir_push_if(&b_, aabb_hit);
                            {
                                nir_def *ameta = rt_load_global(ava, 3, 16);
                                nir_def *prim_id = nir_channel(&b_, ameta, 0);
                                nir_def *gid_flg = nir_channel(&b_, ameta, 1);
                                nir_def *geom_id = nir_iand_imm(&b_, gid_flg, 0x0FFFFFFF);
                                nir_def *iflg_a  = nir_load_var(&b_, cur_inst_flg_var);
                                nir_def *is_op_a = nir_ine_imm(&b_, nir_iand_imm(&b_, gid_flg, static_cast<int>(1u << 31)), 0);
                                is_op_a = nir_bcsel(&b_, nir_ine_imm(&b_, nir_iand_imm(&b_, iflg_a, 4), 0),
                                                    nir_imm_true(&b_), is_op_a);
                                is_op_a = nir_bcsel(&b_, nir_ine_imm(&b_, nir_iand_imm(&b_, iflg_a, 8), 0),
                                                    nir_imm_false(&b_), is_op_a);
                                is_op_a = nir_bcsel(&b_, nir_ieq_imm(&b_, forced_op, 1), nir_imm_true(&b_), is_op_a);
                                is_op_a = nir_bcsel(&b_, nir_ieq_imm(&b_, forced_op, 2), nir_imm_false(&b_), is_op_a);
                                nir_def *op_culled_a = nir_ior(
                                    &b_,
                                    nir_iand(&b_, nir_ieq_imm(&b_, op_cull, 1), is_op_a),
                                    nir_iand(&b_, nir_ieq_imm(&b_, op_cull, 2), nir_inot(&b_, is_op_a)));

                                nir_push_if(&b_, nir_inot(&b_, op_culled_a));
                                {
                                    nir_variable *a_ift_ok = create_temp_var(glsl_bool_type(), "rt_aiftok");
                                    nir_variable *a_ift_cont = create_temp_var(glsl_bool_type(), "rt_aiftcont");
                                    nir_variable *a_hit_t = create_temp_var(glsl_float_type(), "rt_ahitt");
                                    nir_store_var(&b_, a_ift_ok, nir_imm_true(&b_), 0x1);
                                    nir_store_var(&b_, a_ift_cont, nir_imm_true(&b_), 0x1);
                                    nir_store_var(&b_, a_hit_t, thit, 0x1);

                                    nir_push_if(&b_, nir_ine_imm(&b_, ift_va, 0));
                                    {
                                        nir_def *idx_ift = nir_iadd(&b_, nir_channel(&b_, ameta, 2),
                                                                    nir_ushr_imm(&b_, iflg_a, 8));
                                        nir_def *ift_cnt = rt_load_global(ift_va, 1, 4);
                                        nir_store_var(&b_, a_ift_ok, nir_imm_false(&b_), 0x1);
                                        nir_push_if(&b_, nir_ult(&b_, idx_ift, ift_cnt));
                                        {
                                            nir_def *eaddr = nir_iadd(&b_,
                                                                      nir_iadd_imm(&b_, ift_va, NINPIA_IFT_ENTRIES_OFFSET),
                                                                      nir_u2u64(&b_, nir_ishl_imm(&b_, idx_ift, 2)));
                                            nir_def *fid = rt_load_global(eaddr, 1, 4);
                                            nir_push_if(&b_, nir_ieq_imm(&b_, fid, static_cast<int>(NINPIA_IFT_ENTRY_OPAQUE_TRI)));
                                            {
                                                nir_store_var(&b_, a_ift_ok, nir_imm_true(&b_), 0x1);
                                            }
                                            if (!bbox_cands.empty()) {
                                                nir_push_else(&b_, nullptr);
                                                {
                                                    std::vector<nir_if *> bifs;
                                                    bifs.reserve(bbox_cands.size());
                                                    for (size_t bi = 0; bi < bbox_cands.size(); ++bi) {
                                                        nir_if *bif = nir_push_if(
                                                            &b_, nir_ieq_imm(&b_, fid, static_cast<int>(bbox_cands[bi].fn_id)));
                                                        bifs.push_back(bif);
                                                        if (!emit_isect_callback(
                                                                bbox_cands[bi],
                                                                prim_id, geom_id,
                                                                nir_load_var(&b_, cur_inst_id_var),
                                                                nir_load_var(&b_, cur_user_id_var),
                                                                nir_imm_vec2(&b_, 0.0f, 0.0f), thit,
                                                                nir_imm_true(&b_),
                                                                nir_load_var(&b_, cur_o_var),
                                                                nir_load_var(&b_, cur_d_var),
                                                                nir_load_var(&b_, cur_tmax_var),
                                                                a_ift_ok, a_ift_cont, a_hit_t)) {
                                                            return false;
                                                        }
                                                        if (bi + 1u < bbox_cands.size()) {
                                                            nir_push_else(&b_, bif);
                                                        }
                                                    }
                                                    for (auto it = bifs.rbegin(); it != bifs.rend(); ++it) {
                                                        nir_pop_if(&b_, *it);
                                                    }
                                                }
                                            }
                                            nir_pop_if(&b_, nullptr);
                                        }
                                        nir_pop_if(&b_, nullptr);
                                    }
                                    nir_pop_if(&b_, nullptr);

                                    nir_def *fin_t = nir_load_var(&b_, a_hit_t);
                                    nir_def *cur_tm_post = nir_load_var(&b_, cur_tmax_var);
                                    nir_def *has_hit_post = nir_ine_imm(&b_, nir_load_var(&b_, hit_type_var), 0);
                                    nir_def *better_fin = nir_bcsel(&b_, has_hit_post,
                                                                    nir_flt(&b_, fin_t, cur_tm_post),
                                                                    nir_fge(&b_, cur_tm_post, fin_t));
                                    nir_def *fin_ok = nir_iand(&b_,
                                                               nir_load_var(&b_, a_ift_ok),
                                                               nir_iand(&b_, nir_fge(&b_, fin_t, tmin),
                                                                        nir_iand(&b_, rt_is_finite(fin_t), better_fin)));
                                    nir_push_if(&b_, fin_ok);
                                    {
                                        nir_store_var(&b_, hit_type_var,    nir_imm_int(&b_, 2), 0x1);
                                        nir_store_var(&b_, hit_dist_var,    fin_t, 0x1);
                                        nir_store_var(&b_, cur_tmax_var,    fin_t, 0x1);
                                        nir_store_var(&b_, hit_prim_var,    prim_id, 0x1);
                                        nir_store_var(&b_, hit_geom_var,    geom_id, 0x1);
                                        nir_store_var(&b_, hit_inst_var,    nir_load_var(&b_, cur_inst_id_var), 0x1);
                                        nir_store_var(&b_, hit_user_var,    nir_load_var(&b_, cur_user_id_var), 0x1);
                                        nir_store_var(&b_, hit_inst_va_var, nir_load_var(&b_, cur_inst_va_var), 0x1);
                                        nir_push_if(&b_, accept_any);
                                        {
                                            nir_jump(&b_, nir_jump_break);
                                        }
                                        nir_pop_if(&b_, nullptr);
                                    }
                                    nir_pop_if(&b_, nullptr);

                                    nir_push_if(&b_, nir_inot(&b_, nir_load_var(&b_, a_ift_cont)));
                                    {
                                        nir_jump(&b_, nir_jump_break);
                                    }
                                    nir_pop_if(&b_, nullptr);
                                }
                                nir_pop_if(&b_, nullptr);
                            }
                            nir_pop_if(&b_, nullptr);
                        }
                        nir_pop_if(&b_, nullptr);
                    }
                    nir_pop_if(&b_, nullptr);
                }
                nir_pop_loop(&b_, nullptr);
            }
            nir_pop_if(&b_, nullptr);
        }
        nir_pop_if(&b_, nullptr);

        /* Load world-space 4x3 column matrices ONCE after traversal if requested */
        nir_variable *w2o_cols[4] = {nullptr, nullptr, nullptr, nullptr};
        nir_variable *o2w_cols[4] = {nullptr, nullptr, nullptr, nullptr};
        if (has_world_space) {
            nir_def *id_cols[4] = {
                nir_imm_vec3(&b_, 1.0f, 0.0f, 0.0f),
                nir_imm_vec3(&b_, 0.0f, 1.0f, 0.0f),
                nir_imm_vec3(&b_, 0.0f, 0.0f, 1.0f),
                nir_imm_vec3(&b_, 0.0f, 0.0f, 0.0f),
            };
            for (int c = 0; c < 4; ++c) {
                w2o_cols[c] = create_temp_var(glsl_vec_type(3), "rt_w2o");
                o2w_cols[c] = create_temp_var(glsl_vec_type(3), "rt_o2w");
                nir_store_var(&b_, w2o_cols[c], id_cols[c], 0x7);
                nir_store_var(&b_, o2w_cols[c], id_cols[c], 0x7);
            }
            nir_def *hiva = nir_load_var(&b_, hit_inst_va_var);
            nir_def *has_mat = nir_iand(&b_, nir_ine_imm(&b_, nir_load_var(&b_, hit_type_var), 0),
                                        nir_ine_imm(&b_, hiva, 0));
            nir_push_if(&b_, has_mat);
            {
                nir_def *wr0 = rt_load_global(nir_iadd_imm(&b_, hiva, 16), 4, 16);
                nir_def *wr1 = rt_load_global(nir_iadd_imm(&b_, hiva, 32), 4, 16);
                nir_def *wr2 = rt_load_global(nir_iadd_imm(&b_, hiva, 48), 4, 16);
                nir_def *or0 = rt_load_global(nir_iadd_imm(&b_, hiva, 80), 4, 16);
                nir_def *or1 = rt_load_global(nir_iadd_imm(&b_, hiva, 96), 4, 16);
                nir_def *or2 = rt_load_global(nir_iadd_imm(&b_, hiva, 112), 4, 16);
                for (unsigned c = 0; c < 4; ++c) {
                    nir_store_var(&b_, w2o_cols[c],
                                  nir_vec3(&b_, nir_channel(&b_, wr0, c),
                                           nir_channel(&b_, wr1, c), nir_channel(&b_, wr2, c)), 0x7);
                    nir_store_var(&b_, o2w_cols[c],
                                  nir_vec3(&b_, nir_channel(&b_, or0, c),
                                           nir_channel(&b_, or1, c), nir_channel(&b_, or2, c)), 0x7);
                }
            }
            nir_pop_if(&b_, nullptr);
        }

        /* Pack return aggregate matching Apple Metal 3.2 AIR intersection_result layout:
         * [0] i32 type, [1] float dist, [2] i32 prim_id, [3] i32 geom_id, [4] i8* prim_data
         * (+ [multi_level] i32 inst_count)
         * (+ [instancing] i32 inst_id, i32 user_inst_id)
         * (+ [triangle_data] <2 x float> bary, i1 front_facing)
         * (+ [curve_data] float curve_param)
         * (+ [world_space_data] 4x<3 x float> w2o_cols, 4x<3 x float> o2w_cols) */
        if (inst.type_id >= cur_mod_->types.size() ||
            cur_mod_->types[inst.type_id].kind != TypeKind::Struct) {
            out.ssa = nir_load_var(&b_, hit_type_var);
            return true;
        }

        const AirType &ret_st = cur_mod_->types[inst.type_id];
        out.is_agg = true;
        out.agg.clear();

        auto push_ssa = [&](nir_def *v) {
            AirVal fv;
            const size_t fi = out.agg.size();
            fv.type_id = (fi < ret_st.fields.size()) ? ret_st.fields[fi] : 0u;
            fv.ssa = v;
            out.agg.push_back(std::move(fv));
        };
        auto push_null_ptr = [&]() {
            AirVal fv;
            const size_t fi = out.agg.size();
            fv.type_id = (fi < ret_st.fields.size()) ? ret_st.fields[fi] : 0u;
            fv.is_ptr = true;
            fv.ptr.kind = PtrKind::GlobalAddr;
            fv.ptr.global_va = nir_imm_int64(&b_, 0);
            fv.ptr.byte_offset = nir_imm_int(&b_, 0);
            out.agg.push_back(std::move(fv));
        };

        nir_def *htype = nir_load_var(&b_, hit_type_var);
        push_ssa(htype);
        push_ssa(nir_load_var(&b_, hit_dist_var));
        push_ssa(nir_load_var(&b_, hit_prim_var));
        push_ssa(nir_load_var(&b_, hit_geom_var));
        push_null_ptr();

        if (has_multi_level) {
            push_ssa(nir_b2i32(&b_, nir_ine_imm(&b_, htype, 0)));
        }
        if (has_instancing) {
            push_ssa(nir_load_var(&b_, hit_inst_var));
            push_ssa(nir_load_var(&b_, hit_user_var));
        }
        if (has_tri_data) {
            push_ssa(nir_load_var(&b_, hit_bary_var));
            push_ssa(nir_load_var(&b_, hit_front_var));
        }
        if (has_curve_data) {
            push_ssa(nir_imm_float(&b_, 0.0f));
        }
        if (has_world_space) {
            for (int c = 0; c < 4; ++c) push_ssa(nir_load_var(&b_, w2o_cols[c]));
            for (int c = 0; c < 4; ++c) push_ssa(nir_load_var(&b_, o2w_cols[c]));
        }
        while (out.agg.size() < ret_st.fields.size()) {
            out.agg.push_back(make_zero_val(ret_st.fields[out.agg.size()]));
        }
        return true;
    }
