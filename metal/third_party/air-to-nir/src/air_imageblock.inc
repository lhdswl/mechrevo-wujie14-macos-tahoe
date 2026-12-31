// SPDX-License-Identifier: BSD-2-Clause-Patent
// Explicit and implicit single-sample compute imageblocks share the workgroup's
// local memory (LDS). Dispatch constants give them a disjoint range after static
// and dynamically-sized threadgroup allocations.
nir_def *imageblock_parameter(unsigned field) {
    if (opts_.bindless) {
        nir_def *table = make_bindless_handle(stage_desc_set(), 31);
        struct _nir_load_ubo_indices idx{};
        idx.align_mul = 4;
        idx.range = 400;
        return _nir_build_load_ubo(&b_, 1, 32, table, nir_imm_int(&b_, 384 + 4 * field), idx);
    }
    // Non-bindless AMD GFX11 unified resource table:
    // NINPIA_RES_TABLE_IMAGEBLOCK_OFF (5616) - NINPIA_RES_TABLE_VTX_STRIDE_OFF (5440) = 176.
    // Fields: [0]=width, [1]=height, [2]=dyn_shared_base, [3]=stride.
    struct _nir_load_push_constant_indices pc{};
    pc.base = 176u + 4u * field;
    pc.range = 16u;
    return _nir_build_load_push_constant(&b_, 1, 32, nir_imm_int(&b_, 0), pc);
}

bool lower_imageblock_call(const std::string &name, const AirInst &inst,
                           const std::vector<AirVal> &args, AirVal &out) {
    if (!imageblock_stride_) {
        return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC,
                    "imageblock operation without compute imageblock layout");
    }
    auto zero = [&](unsigned i) {
        uint64_t value = 0;
        return i < args.size() && eval_const_u64(args[i].ssa, value) && value == 0;
    };
    auto vec2 = [&](unsigned i) {
        return i < args.size() && args[i].ssa && args[i].ssa->num_components == 2;
    };
    if (name == "air.get_imageblock_width" || name == "air.get_imageblock_height") {
        out.ssa = nir_u2uN(&b_, imageblock_parameter(name == "air.get_imageblock_height"),
                           nir_bit_size_for_scalar(cur_mod_->types[inst.type_id]));
        return true;
    }
    if (name == "air.get_imageblock_samples" || name == "air.get_imageblock_num_samples") {
        out.ssa = nir_imm_intN_t(&b_, 1, nir_bit_size_for_scalar(cur_mod_->types[inst.type_id]));
        return true;
    }
    if (name == "air.imageblock_data") {
        if (args.size() != 3 || !vec2(0) || !zero(1) || !zero(2))
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported imageblock sample or slice");
        nir_def *xy = nir_u2u32(&b_, args[0].ssa);
        nir_def *w = imageblock_parameter(0);
        nir_def *h = imageblock_parameter(1);
        nir_def *x = nir_umin(&b_, nir_channel(&b_, xy, 0), nir_iadd_imm(&b_, w, -1));
        nir_def *y = nir_umin(&b_, nir_channel(&b_, xy, 1), nir_iadd_imm(&b_, h, -1));
        out.is_ptr = true;
        out.ptr.kind = PtrKind::ThreadgroupBuffer;
        out.ptr.address_space = 4;
        out.ptr.dyn_shared_base = imageblock_parameter(2);
        out.ptr.byte_offset = nir_imul_imm(&b_, nir_iadd(&b_, x, nir_imul(&b_, y, w)), imageblock_stride_);
        return true;
    }
    if (starts_with(name, "air.load.implicit_imageblock.")) {
        uint64_t color_idx = 0;
        if (args.size() < 4 || !eval_const_u64(args[0].ssa, color_idx) ||
            !vec2(1) || !zero(2) || !zero(3)) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported implicit imageblock load " + name);
        }
        uint32_t field_off = 0u;
        auto fit = imageblock_color_offsets_.find(static_cast<uint32_t>(color_idx));
        if (fit != imageblock_color_offsets_.end()) {
            field_off = fit->second;
        } else if (color_idx != 0u) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unknown implicit imageblock color index in " + name);
        }
        uint32_t nc = 1u, bs = 32u;
        bool fp = false;
        if (!get_vec_info(inst.type_id, nc, bs, fp) || nc == 0u || nc > 4u ||
            (bs != 8u && bs != 16u && bs != 32u)) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported implicit imageblock load type " + name);
        }
        const uint32_t elem_bytes = bs / 8u;
        if (field_off + nc * elem_bytes > imageblock_stride_) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "implicit imageblock load exceeds pixel stride");
        }
        nir_def *xy = nir_u2u32(&b_, args[1].ssa);
        nir_def *w = imageblock_parameter(0);
        nir_def *h = imageblock_parameter(1);
        nir_def *base = imageblock_parameter(2);
        nir_def *x = nir_umin(&b_, nir_channel(&b_, xy, 0), nir_iadd_imm(&b_, w, -1));
        nir_def *y = nir_umin(&b_, nir_channel(&b_, xy, 1), nir_iadd_imm(&b_, h, -1));
        nir_def *pix_off = nir_imul_imm(&b_, nir_iadd(&b_, x, nir_imul(&b_, y, w)), imageblock_stride_);
        nir_def *addr = nir_iadd(&b_, base, field_off ? nir_iadd_imm(&b_, pix_off, static_cast<int>(field_off)) : pix_off);
        struct _nir_load_shared_indices load{};
        load.align_mul = elem_bytes;
        out.ssa = _nir_build_load_shared(&b_, nc, bs, addr, load);
        return true;
    }
    if (starts_with(name, "air.store.implicit_imageblock.")) {
        uint64_t color_idx = 0;
        if (args.size() < 5 || !args[0].ssa || !eval_const_u64(args[1].ssa, color_idx) ||
            !vec2(2) || !zero(3) || !zero(4)) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported implicit imageblock store " + name);
        }
        uint32_t field_off = 0u;
        auto fit = imageblock_color_offsets_.find(static_cast<uint32_t>(color_idx));
        if (fit != imageblock_color_offsets_.end()) {
            field_off = fit->second;
        } else if (color_idx != 0u) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unknown implicit imageblock color index in " + name);
        }
        nir_def *val = args[0].ssa;
        const uint32_t nc = val->num_components;
        const uint32_t bs = val->bit_size;
        if (nc == 0u || nc > 4u || (bs != 8u && bs != 16u && bs != 32u)) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported implicit imageblock store type " + name);
        }
        const uint32_t elem_bytes = bs / 8u;
        if (field_off + nc * elem_bytes > imageblock_stride_) {
            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "implicit imageblock store exceeds pixel stride");
        }
        nir_def *xy = nir_u2u32(&b_, args[2].ssa);
        nir_def *w = imageblock_parameter(0);
        nir_def *h = imageblock_parameter(1);
        nir_def *base = imageblock_parameter(2);
        nir_def *x = nir_umin(&b_, nir_channel(&b_, xy, 0), nir_iadd_imm(&b_, w, -1));
        nir_def *y = nir_umin(&b_, nir_channel(&b_, xy, 1), nir_iadd_imm(&b_, h, -1));
        nir_def *pix_off = nir_imul_imm(&b_, nir_iadd(&b_, x, nir_imul(&b_, y, w)), imageblock_stride_);
        nir_def *addr = nir_iadd(&b_, base, field_off ? nir_iadd_imm(&b_, pix_off, static_cast<int>(field_off)) : pix_off);
        struct _nir_store_shared_indices store{};
        store.write_mask = (1u << nc) - 1u;
        store.align_mul = elem_bytes;
        _nir_build_store_shared(&b_, val, addr, store);
        meta_.has_imageblock_write = true;
        return true;
    }
    // The slice copy is issued by the invoking shader lane, after the
    // shader's own workgroup barrier. Do not insert a subgroup barrier in
    // divergent control flow and do not assume one lane per output pixel.
    if (!starts_with(name, "air.write_imageblock_slice_to_texture_2d.") ||
        args.size() != 9 || !args[0].is_ptr || args[0].ptr.kind != PtrKind::Texture ||
        args[0].ptr.tex_dim != 2 || args[0].ptr.tex_array ||
        !args[1].is_ptr || args[1].ptr.kind != PtrKind::ThreadgroupBuffer ||
        args[1].ptr.address_space != 4 || !vec2(3) || !vec2(5) || !args[6].ssa ||
        !zero(7)) {
        return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "unsupported imageblock operation " + name);
    }
    const size_t last_dot = name.rfind('.');
    const std::string pix_tok = (last_dot != std::string::npos) ? name.substr(last_dot + 1) : std::string();
    bool is_float = false;
    bool is_signed = contains(name, ".s.");
    unsigned count = 0u;
    unsigned elem_bytes = 0u;
    if (pix_tok == "v4f32")      { is_float = true;  count = 4u; elem_bytes = 4u; }
    else if (pix_tok == "v2f32") { is_float = true;  count = 2u; elem_bytes = 4u; }
    else if (pix_tok == "f32")   { is_float = true;  count = 1u; elem_bytes = 4u; }
    else if (pix_tok == "v4f16") { is_float = true;  count = 4u; elem_bytes = 2u; }
    else if (pix_tok == "v2f16") { is_float = true;  count = 2u; elem_bytes = 2u; }
    else if (pix_tok == "f16")   { is_float = true;  count = 1u; elem_bytes = 2u; }
    else if (pix_tok == "v4i32") { is_float = false; count = 4u; elem_bytes = 4u; }
    else if (pix_tok == "v2i32") { is_float = false; count = 2u; elem_bytes = 4u; }
    else if (pix_tok == "i32")   { is_float = false; count = 1u; elem_bytes = 4u; }
    else if (pix_tok == "v4i16") { is_float = false; count = 4u; elem_bytes = 2u; }
    else if (pix_tok == "v2i16") { is_float = false; count = 2u; elem_bytes = 2u; }
    else if (pix_tok == "i16")   { is_float = false; count = 1u; elem_bytes = 2u; }
    else if (pix_tok == "v4i8")  { is_float = false; count = 4u; elem_bytes = 1u; }
    else if (pix_tok == "v2i8")  { is_float = false; count = 2u; elem_bytes = 1u; }
    else if (pix_tok == "i8")    { is_float = false; count = 1u; elem_bytes = 1u; }

    uint64_t region = 0;
    if (!count || count * elem_bytes > imageblock_stride_ || !eval_const_u64(args[2].ssa, region) ||
        (region && !vec2(4))) {
        return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "invalid imageblock copy type or extent");
    }
    nir_def *w = imageblock_parameter(0);
    nir_def *h = imageblock_parameter(1);
    nir_def *dims = nir_vec2(&b_, w, h);
    nir_def *origin = nir_umin(&b_, nir_u2u32(&b_, args[3].ssa), dims);
    nir_def *extent = nir_isub(&b_, dims, origin);
    if (region) extent = nir_umin(&b_, extent, nir_u2u32(&b_, args[4].ssa));
    nir_def *dst = nir_u2u32(&b_, args[5].ssa);
    nir_def *lod = nir_u2u32(&b_, args[6].ssa);
    const auto &ptr = args[1].ptr;
    nir_def *base = threadgroup_offset(ptr, ptr.byte_offset ? ptr.byte_offset : nir_imm_int(&b_, 0));
    nir_def *bindless_tex = nullptr;
    if (opts_.bindless) {
        bindless_tex = make_tex_mip_write_bindless_handle(args[0].ptr, lod);
        if (!bindless_tex) return false;
    } else if (args[0].ptr.kind == PtrKind::GlobalAddr) {
        bindless_tex = effective_global_va(args[0].ptr);
    }
    meta_.has_imageblock_write = true;
    auto begin_axis = [&](unsigned axis) {
        auto *var = create_temp_var(glsl_uint_type(), "imageblock_index");
        nir_store_var(&b_, var, nir_imm_int(&b_, 0), 1);
        auto *loop = nir_push_loop(&b_);
        auto *i = nir_load_var(&b_, var);
        auto *test = nir_push_if(&b_, nir_uge(&b_, i, nir_channel(&b_, extent, axis)));
        nir_jump(&b_, nir_jump_break);
        nir_pop_if(&b_, test);
        nir_store_var(&b_, var, nir_iadd_imm(&b_, i, 1), 1);
        return std::make_pair(loop, i);
    };
    const auto y = begin_axis(1);
    const auto x = begin_axis(0);
    nir_def *delta = nir_vec2(&b_, x.second, y.second);
    nir_def *src = nir_iadd(&b_, origin, delta);
    nir_def *index = nir_iadd(&b_, nir_channel(&b_, src, 0), nir_imul(&b_, nir_channel(&b_, src, 1), w));
    nir_def *address = nir_iadd(&b_, base, nir_imul_imm(&b_, index, imageblock_stride_));
    struct _nir_load_shared_indices load{};
    load.align_mul = elem_bytes;
    nir_def *v = _nir_build_load_shared(&b_, count, elem_bytes * 8u, address, load);
    nir_def *color32 = nullptr;
    nir_alu_type src_type = nir_type_float32;
    if (is_float) {
        color32 = (elem_bytes == 4u) ? v : nir_f2f32(&b_, v);
        src_type = nir_type_float32;
    } else {
        color32 = (elem_bytes == 4u) ? v : (is_signed ? nir_i2i32(&b_, v) : nir_u2u32(&b_, v));
        src_type = is_signed ? nir_type_int32 : nir_type_uint32;
    }
    nir_def *color = resize_vec(color32, 4);
    nir_def *coord = resize_vec(nir_iadd(&b_, dst, delta), 4);
    if (opts_.bindless) {
        struct _nir_bindless_image_store_indices write{};
        write.image_dim = GLSL_SAMPLER_DIM_2D;
        write.format = PIPE_FORMAT_NONE;
        write.src_type = src_type;
        _nir_build_bindless_image_store(&b_, bindless_tex, coord, nir_imm_int(&b_, 0),
                                        color, nir_imm_int(&b_, 0), write);
    } else if (bindless_tex) {
        struct _nir_bindless_image_store_indices write{};
        write.image_dim = GLSL_SAMPLER_DIM_2D;
        write.format = PIPE_FORMAT_NONE;
        write.src_type = src_type;
        _nir_build_bindless_image_store(&b_, bindless_tex, coord, nir_imm_int(&b_, 0),
                                        color, lod, write);
    } else {
        struct _nir_image_store_indices write{};
        write.image_dim = GLSL_SAMPLER_DIM_2D;
        write.format = PIPE_FORMAT_NONE;
        write.src_type = src_type;
        _nir_build_image_store(&b_, nir_imm_int(&b_, static_cast<int>(args[0].ptr.metal_index)),
                               coord, nir_imm_int(&b_, 0), color, lod, write);
    }
    nir_pop_loop(&b_, x.first);
    nir_pop_loop(&b_, y.first);
    return true;
}
