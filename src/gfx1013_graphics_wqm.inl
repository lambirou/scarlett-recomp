// CMPX selects lanes to remove from a saved live mask. Once the mask is
// narrowed, only invocation-local work may observe its surviving lanes.
struct PixelLiveMaskKill {
    unsigned save = UINT_MAX;
    unsigned mask = UINT_MAX;
    std::set<unsigned> compares, filters;
    std::map<unsigned, unsigned> restores; // PC -> coverage pair, or the live pair itself.

    static bool pair(unsigned reg) { return reg <= 104 && !(reg & 1); }
    static bool clobbers(const Inst &i, unsigned reg) {
        auto overlaps = [reg](unsigned dst, unsigned width) {
            return width && dst < reg + 2 && reg < dst + width;
        };
        const auto carry = carry_destination(i);
        return overlaps(i.dst, GraphicsMaskRegions::scalar_width(i)) ||
               (carry && overlaps(*carry, 2)) ||
               (reg == 126 && (i.name.find("saveexec") != Name::npos || i.name.substr(0, 7) == "v_cmpx_"));
    }
    static std::optional<unsigned> restored_coverage(const Inst &i, unsigned live) {
        if (i.dst != 126) return {};
        if (i.name == "s_mov_b64" && i.src[0] == live) return live;
        if (i.name == "s_and_b64" && pair(i.src[0]) && pair(i.src[1])) {
            if (i.src[0] == live) return i.src[1];
            if (i.src[1] == live) return i.src[0];
        }
        return {};
    }
    static bool local_tail(const Inst &i, bool exact) {
        if (GraphicsMaskRegions::local_alu(i) && !clobbers(i, 126)) return true;
        if (i.enc == Encoding::Sopp)
            return i.name == "s_waitcnt" || i.name == "s_nop" || i.name == "s_clause";
        if (!exact) return false;
        if (i.enc == Encoding::Smem) return i.dst + memory_count(i) <= 106;
        if (i.enc == Encoding::Image) return i.op == 0 || i.op == 0x27; // Load or explicit LOD.
        if (i.enc == Encoding::Mubuf)
            return i.name.substr(0, 12) == "buffer_load_" || i.name == "buffer_atomic_add";
        return i.enc == Encoding::Sopc ||
               ((i.enc == Encoding::Sop1 || i.enc == Encoding::Sop2 || i.enc == Encoding::Sopk) &&
                i.dst < 106 && i.name.find("exec") == Name::npos);
    }
    void find(Program &p) {
        auto &code = p.code;
        const auto first = std::find_if(code.begin(), code.end(), [](const Inst &i) { return i.branch(); });
        if (first == code.end() || first - code.begin() < 3 || first->op != 4) return;
        const auto tail = p.at.at(first->target());
        const auto guard = static_cast<size_t>(first - code.begin());
        if (tail <= guard + 2 || tail + 2 > code.size() || code[tail - 1].name != "s_endpgm" ||
            code[tail - 1].next != code[tail].pc ||
            code.back().name != "s_endpgm") return;

        const unsigned live = code[guard - 1].dst;
        if (!pair(live)) return;
        const size_t null = code.size() - 2;
        if ((tail != null && (tail + 1 != null || !restored_coverage(code[tail], live))) ||
            code[null].enc != Encoding::Export || (code[null].a & 0x1fff) != 0x1890) return;

        size_t saved = guard - 2;
        while (saved > 0) {
            const auto &i = code[--saved];
            if (clobbers(i, live) || clobbers(i, 126)) break;
        }
        const auto &entry = code[saved];
        if (entry.name != "s_mov_b64" || entry.dst != live || entry.src[0] != 126 ||
            std::any_of(code.begin(), code.begin() + guard - 2, [](const Inst &i) {
                return i.enc == Encoding::Export || i.name == "s_endpgm";
            })) return;

        std::vector<size_t> guards;
        PixelLiveMaskKill proof;
        for (size_t n = saved + 1; n < tail - 1;) {
            const auto &cmp = code[n];
            if (n + 4 < tail && code[n + 2].branch()) {
                const auto &filter = code[n + 1], &skip = code[n + 2], &restore = code[n + 3];
                const auto coverage = restored_coverage(restore, live);
                if (cmp.enc != Encoding::Vopc || cmp.dst != 126 || cmp.name.substr(0, 7) != "v_cmpx_" ||
                    cmp.name.substr(cmp.name.size() - 4) != "_f32" || cmp.name.find("class") != Name::npos ||
                    cmp.dpp_control || cmp.subword || cmp.clamp || cmp.scale ||
                    filter.name != "s_andn2_b64" || filter.dst != live ||
                    filter.src[0] != live || filter.src[1] != 126 ||
                    skip.op != 4 || skip.target() != code[tail].pc || !coverage) return;
                if (*coverage != live) {
                    // The reaching pair has to be a save. Emission checks its exact-entry tag.
                    auto reaching = std::find_if(std::make_reverse_iterator(code.begin() + n),
                        code.rend(), [&](const Inst &i) { return clobbers(i, *coverage); });
                    if (reaching == code.rend() || reaching->name != "s_mov_b64" ||
                        reaching->dst != *coverage || reaching->src[0] != 126 ||
                        reaching->pc >= code[guard - 2].pc) return;
                }
                proof.compares.insert(cmp.pc);
                proof.filters.insert(filter.pc);
                proof.restores.emplace(restore.pc, *coverage);
                guards.push_back(n + 2);
                n += 4;
                continue;
            }
            if (cmp.branch() || clobbers(cmp, live) || clobbers(cmp, 126)) return;
            if (!guards.empty()) {
                if (cmp.enc == Encoding::Export) {
                    // Exports form the final group, with DONE only on the last.
                    if (((cmp.a >> 4) & 63) > 8 ||
                        (n != tail - 2 && ((cmp.a & 0x800) || code[n + 1].enc != Encoding::Export))) return;
                } else if (!local_tail(cmp, true)) {
                    refuse(cmp.pc, "unsupported live-mask kill suffix");
                }
            }
            ++n;
        }
        const auto &output = code[tail - 2];
        if (guards.empty() || output.enc != Encoding::Export || ((output.a >> 4) & 63) > 8 ||
            !(output.a & 0x800)) return;
        proof.save = entry.pc;
        proof.mask = live;
        *this = std::move(proof);
        for (auto n : guards) GraphicsMaskRegions::skip_proven(code[n]);
        for (size_t n = tail; n < code.size(); ++n) p.at.erase(code[n].pc);
        code.resize(tail);
    }
};

// A numeric SGPR mask contains every guest lane, independently of the
// desktop wave size. A raster coverage mask instead has one known bit per
// invocation. Keep these two representations distinct.
// See victory-shader 9376fd6, structure.rs (Atom::Quad) and emit/lower.rs
// (wave_wide). The raster path below requires a quad-local live arm.
struct PixelWqm {
    std::set<unsigned> packed, packed_reads, packed_restores;
    std::set<unsigned> filters, quad_guards;
    unsigned exact_restore = UINT_MAX;
    // Cross-quad EXECZ (#2907): each write of the branch mask, taken from the
    // filtered coverage or the whole-quad EXEC, or narrowing the mask again.
    enum class MaskSource { survivors, whole_quad, narrowed };
    std::map<unsigned, MaskSource> vote_masks;
    unsigned vote_wqm = UINT_MAX, vote_skip = UINT_MAX;
    unsigned filter_gate_compare = UINT_MAX, filter_gate_skip = UINT_MAX;
    unsigned kill_save = UINT_MAX, kill_compare = UINT_MAX, kill_filter = UINT_MAX;
    unsigned kill_expand = UINT_MAX, kill_apply = UINT_MAX, kill_restore = UINT_MAX;
    unsigned kill_coverage = UINT_MAX;
    struct EntryFilter {
        unsigned compare, update, skip, expand, apply, coverage;
        unsigned finish = UINT_MAX, finish_end = UINT_MAX;
    };
    std::optional<EntryFilter> entry_filter;
    struct MaterialFilter {
        unsigned first_compare, second_compare, combine, save, update, empty_branch;
        unsigned first_expand, first_apply, second_expand, apply;
        std::set<unsigned> texture_loads;
    };
    std::optional<MaterialFilter> material_filter;
    struct SelectedMaterialFilter {
        unsigned save_exec, index_compare, index_branch, select, depth_compare, combine, save_kill, update, empty_branch;
        unsigned expand, apply;
        std::set<unsigned> dead_mask_ops, raw_loads, texture_loads;
    };
    std::optional<SelectedMaterialFilter> selected_material_filter;
    struct SharedExecArm {
        std::array<unsigned, 2> saves, compares, branches;
        unsigned body, combine, select, restore;
    };
    std::optional<SharedExecArm> shared_exec_arm;
    struct ComplementCoverageFilter {
        unsigned compare, invert, save, update, empty_branch;
        std::array<unsigned, 3> dead_mask_ops;
        unsigned apply;
    };
    std::optional<ComplementCoverageFilter> complement_filter;
    struct ScalarVccBranch {
        unsigned compare;
        unsigned intersect;
        unsigned second_compare = UINT_MAX;
        unsigned combine = UINT_MAX;
        unsigned exec_select = UINT_MAX;
    };
    std::vector<ScalarVccBranch> scalar_vcc_branches;
    std::set<unsigned> scalar_quad_joins, scalar_quad_samples, scalar_quad_swizzles;
    struct ExactCoverageTail {
        unsigned begin, compare, save, skip, restore, output;
        std::set<unsigned> arm_scalars;
    };
    std::optional<ExactCoverageTail> exact_tail;
    struct LocalExec {
        enum class Action { save, compare, outer_compare, intersect, intersect_compare, unite, and_vcc, negate_mask, inverse, restore };
        struct Step { Action action; unsigned input = 0; bool outer = false; };
        std::map<unsigned, Step> steps;
        std::map<unsigned, unsigned> combined_inputs;
        std::map<unsigned, std::pair<unsigned, bool>> branches;
        std::multimap<unsigned, unsigned> merges;
        std::map<unsigned, std::set<unsigned>> expire;
        std::map<unsigned, unsigned> masked_writes;
        std::set<unsigned> entry_buffer_reads;
        std::set<unsigned> body;
        std::set<unsigned> quad_restores;
        std::map<unsigned, unsigned> unproven_instructions;
    } local_exec;
    struct WaveReduction {
        enum class Op { min, max, bit_or };
        Op op;
        unsigned restore, input, result, saved, mask, accumulator, peer;
        Word identity;
    };
    std::map<unsigned, WaveReduction> wave_reductions;
    std::set<unsigned> wave_reduction_steps;
    struct WaveBitfield {
        unsigned width, offset, vector, scalar;
    };
    std::map<unsigned, WaveBitfield> wave_bitfields;
    std::set<unsigned> wave_bitfield_steps;

    void find_wave_bitfields(const Program &p) {
        if (!entry_filter) return;
        const auto &code = p.code;
        std::set<unsigned> targets;
        for (const auto &op : code)
            if (op.branch()) targets.insert(op.target());
        auto plain = [](const Inst &op) {
            return !op.subword && !op.dpp_control && !op.dpp8_selectors &&
                !op.abs && !op.neg && !op.scale && !op.clamp && (!op.wide || !(op.a & 0x7800u));
        };
        for (size_t k = p.at.at(entry_filter->apply) + 1; k + 5 < code.size(); ++k) {
            const auto &width = code[k], &bfm = code[k + 1], &compare = code[k + 2],
                       &select = code[k + 3], &pick = code[k + 4], &read = code[k + 5];
            if (width.pc >= entry_filter->finish) break;
            const unsigned scalar = width.dst, vector = bfm.dst;
            if (width.name != "v_readfirstlane_b32" || scalar >= 106 || width.src[0] < 256 ||
                bfm.name != "v_bfm_b32" || bfm.src[0] != scalar || bfm.src[1] != vector || vector < 256 ||
                compare.name != "s_cmp_lg_u32" || compare.src[0] != scalar || constant32(compare, compare.src[1]) != 32 ||
                select.name != "s_cselect_b32" || select.dst != scalar || select.src[0] != 126 || select.src[1] != 128 ||
                pick.name != "v_cndmask_b32" || !pick.wide || pick.dst != vector ||
                constant32(pick, pick.src[0]) != ~Word{} || pick.src[1] != vector || pick.src[2] != scalar ||
                read.name != "v_readfirstlane_b32" || read.dst != scalar || read.src[0] != vector ||
                read.pc >= entry_filter->finish || scalar == entry_filter->coverage ||
                !plain(width) || !plain(bfm) || !plain(pick) || !plain(read) ||
                std::any_of(code.begin() + k + 1, code.begin() + k + 6,
                    [&](const Inst &op) { return targets.contains(op.pc); })) continue;
            wave_bitfields.emplace(width.pc, WaveBitfield{width.src[0], bfm.src[1], vector, scalar});
            for (size_t j = k + 1; j <= k + 5; ++j) wave_bitfield_steps.insert(code[j].pc);
            k += 5;
        }
    }

    enum class ParkValue { numeric, selected_exec, saved_exec };
    struct ParkMove {
        unsigned save, producer;
        ParkValue value;
        bool write;
    };
    std::map<unsigned, ParkMove> scalar_parks;
    std::map<unsigned, ParkValue> park_mask_producers;
    std::set<unsigned> parked_vectors, parked_mask_uses;
    static unsigned parked_mask(unsigned pc) { return 0x40000000u + pc; }

    struct ScalarFlow {
        const Program &program;
        std::vector<std::vector<size_t>> preds;

        explicit ScalarFlow(const Program &p) : program(p), preds(p.code.size()) {
            for (size_t k = 0; k < p.code.size(); ++k) {
                const auto &op = p.code[k];
                if (!p.reached[k] || op.name == "s_endpgm") continue;
                if (op.branch()) preds[p.at.at(op.target())].push_back(k);
                if (k + 1 < p.code.size() && (!op.branch() || op.op != 2)) preds[k + 1].push_back(k);
            }
        }

        template<class Stop>
        std::set<size_t> reaching(size_t at, const Stop &stop) const {
            const size_t size = program.code.size();
            std::vector<bool> seen(size);
            std::vector<size_t> pending = preds[at];
            std::set<size_t> defs;
            if (!at) defs.insert(size);
            while (!pending.empty()) {
                const size_t k = pending.back();
                pending.pop_back();
                if (seen[k]) continue;
                seen[k] = true;
                if (stop(k)) defs.insert(k);
                else if (!k) defs.insert(size);
                else pending.insert(pending.end(), preds[k].begin(), preds[k].end());
            }
            return defs;
        }

        std::set<size_t> scalar_defs(size_t at, unsigned reg) const {
            return reaching(at, [&](size_t k) {
                const auto &op = program.code[k];
                return (op.dst <= reg && reg - op.dst < GraphicsMaskRegions::scalar_width(op)) ||
                    carry_destination(op) == reg;
            });
        }
    };

    void find_scalar_parking(const Program &p) {
        const auto &code = p.code;
        struct LaneMove { size_t index; unsigned lane; bool write; };
        std::map<unsigned, std::vector<LaneMove>> vectors;
        for (size_t k = 0; k < code.size(); ++k) {
            const auto &op = code[k];
            const bool write = op.name == "v_writelane_b32";
            if (!write && op.name != "v_readlane_b32") continue;
            const auto lane = constant32(op, op.src[1]);
            const unsigned v = write ? op.dst : op.src[0], s = write ? op.src[0] : op.dst;
            if (v < 256 || v >= 512) continue;
            const bool plain = op.wide && !op.subword && !op.dpp_control && !op.dpp8_selectors &&
                !op.abs && !op.neg && !op.scale && !op.clamp && !(op.a & 0x7800u);
            vectors[v].push_back({k, plain && s < 106 && lane && *lane < 32 ? *lane : UINT_MAX, write});
        }
        if (vectors.empty()) return;

        const ScalarFlow flow(p);
        for (const auto &[v, moves] : vectors) {
            if (std::any_of(moves.begin(), moves.end(), [&](const LaneMove &m) {
                    return m.lane == UINT_MAX || !p.reached[m.index]; })) continue;
            // Only dedicated carriers. Normal graphics register access also
            // rejects these carriers during emission, including vector spans.
            if (std::any_of(code.begin(), code.end(), [&](const Inst &op) {
                    if (op.name.find("movrel") != Name::npos) return true;
                    if (op.name == "v_writelane_b32" || op.name == "v_readlane_b32") return false;
                    // Packed interpolation's source zero is an attribute,
                    // channel and half selector. Its high-half bit can make
                    // this immediate look like an encoded VGPR (e.g. v128).
                    const bool packed_interp = op.name == "v_interp_p1ll_f16" || op.name == "v_interp_p2_f16";
                    const auto first = op.src.begin() + packed_interp;
                    return op.dst == v || std::find(first, op.src.end(), v) != op.src.end();
                })) continue;
            std::map<unsigned, size_t> saves;
            std::set<unsigned> loaded;
            bool valid = true;
            for (const auto &m : moves) {
                if (m.write) valid &= saves.emplace(m.lane, m.index).second;
                else loaded.insert(m.lane);
            }
            if (!valid || loaded.size() != saves.size()) continue;
            for (const auto &m : moves) {
                if (m.write) continue;
                const auto save = saves.find(m.lane);
                if (save == saves.end() || flow.reaching(m.index, [&](size_t k) { return k == save->second; }) !=
                    std::set<size_t>{save->second}) valid = false;
            }
            if (!valid) continue;
            parked_vectors.insert(v);
            for (const auto &m : moves) {
                const auto at = saves.at(m.lane);
                const auto defs = flow.scalar_defs(at, code[at].src[0]);
                unsigned producer = UINT_MAX;
                auto kind = ParkValue::numeric;
                if (defs.size() == 1 && *defs.begin() < code.size()) {
                    const auto &def = code[*defs.begin()];
                    if (std::any_of(scalar_vcc_branches.begin(), scalar_vcc_branches.end(),
                            [&](const ScalarVccBranch &branch) { return branch.exec_select == def.pc; }))
                        kind = ParkValue::selected_exec;
                    else if (def.name == "s_and_saveexec_b32" ||
                             (def.name == "s_mov_b32" && def.src[0] == 126))
                        kind = ParkValue::saved_exec;
                    if (kind != ParkValue::numeric) {
                        producer = def.pc;
                        park_mask_producers.emplace(producer, kind);
                    }
                }
                scalar_parks.emplace(code[m.index].pc, ParkMove{code[at].pc, producer, kind, m.write});
            }
        }
        if (park_mask_producers.empty()) return;
        // This mask is still available as a logical lane bit after reload.
        // A later full-wave VCC consumer needs its own membership proof.
        for (size_t k = 0; k < code.size(); ++k) {
            const auto &op = code[k];
            if (op.name != "s_and_b32" || op.dst != 106 || op.src[0] != 126 || op.src[1] >= 106) continue;
            const auto defs = flow.scalar_defs(k, op.src[1]);
            if (std::any_of(defs.begin(), defs.end(), [&](size_t def) {
                    if (def == code.size()) return false;
                    const auto move = scalar_parks.find(code[def].pc);
                    return move != scalar_parks.end() && !move->second.write && move->second.value != ParkValue::numeric;
                })) parked_mask_uses.insert(op.pc);
        }
    }

    void find_wave_reductions(const Program &p) {
        if (!entry_filter) return;
        const auto &code = p.code;
        std::set<unsigned> targets;
        for (const auto &op : code)
            if (op.branch()) targets.insert(op.target());
        auto plain = [](const Inst &i) {
            return !i.subword && !i.abs && !i.neg && !i.scale && !i.clamp &&
                (!i.wide || !(i.a & 0x7800u));
        };
        using Op = WaveReduction::Op;
        for (size_t k = p.at.at(entry_filter->apply) + 1; k + 10 < code.size(); ++k) {
            const auto &save = code[k], &mask = code[k + 1];
            if (save.pc >= entry_filter->finish) break;
            if (save.name != "s_or_saveexec_b32" || constant32(save, save.src[0]) != ~Word{} ||
                save.dst >= 106 || save.dst == entry_filter->coverage ||
                mask.name != "s_and_b32" || mask.dst >= 106 || mask.dst == save.dst ||
                mask.dst == entry_filter->coverage || mask.src[0] != entry_filter->coverage ||
                mask.src[1] != save.dst) continue;
            const size_t first = k + 2 + (code[k + 2].name == "s_waitcnt");
            if (first + 8 >= code.size()) continue;
            const auto &select = code[first], &step = code[first + 1], &permute = code[first + 5],
                       &combine = code[first + 6], &read = code[first + 7], &restore = code[first + 8];
            const auto name = step.name;
            if (name != "v_min_u32" && name != "v_max_u32" && name != "v_or_b32") continue;
            const Op op = name == "v_min_u32" ? Op::min : name == "v_max_u32" ? Op::max : Op::bit_or;
            const Word identity = op == Op::min ? ~Word{} : 0;
            const unsigned acc = select.dst, peer = permute.dst;
            if (select.name != "v_cndmask_b32" || select.enc != Encoding::Vop2 || !select.wide || !plain(select) ||
                constant32(select, select.src[0]) != identity || select.src[1] < 256 || select.src[2] != mask.dst ||
                acc < 256 || peer < 256 || acc == peer ||
                permute.name != "v_permlanex16_b32" || !plain(permute) || permute.src[0] != acc ||
                constant32(permute, permute.src[1]) != 0 || constant32(permute, permute.src[2]) != 0 ||
                combine.name != name || combine.enc != Encoding::Vop2 || !plain(combine) ||
                combine.dpp_control || combine.dpp8_selectors || combine.dst != acc ||
                combine.src[0] != peer || combine.src[1] != acc ||
                read.name != "v_readlane_b32" || !plain(read) || read.dst >= 106 ||
                read.dst == save.dst || read.dst == entry_filter->coverage || read.src[0] != acc ||
                constant32(read, read.src[1]) != 0 || restore.name != "s_mov_b32" || restore.dst != 126 ||
                restore.src[0] != save.dst || restore.pc >= entry_filter->finish) continue;

            // The first two DPP8 exchanges decode to repeated quad selectors.
            // Only the tree that brings each row's eight-lane result to lane zero is admitted.
            constexpr unsigned quad_selectors[] = {0xb1, 0x0a};
            bool tree = true;
            for (size_t j = 0; j < 4; ++j) {
                const auto &node = code[first + 1 + j];
                tree &= node.name == name && node.enc == Encoding::Vop2 && plain(node) &&
                    node.dst == acc && node.src[0] == acc && node.src[1] == acc && !node.dpp_fetch_inactive;
                if (j < 2)
                    tree &= (node.a & 511u) == 233 && node.dpp_control == quad_selectors[j];
                else if (j == 2)
                    tree &= (node.a & 511u) == 233 && node.dpp8_selectors == 0x000924u;
                else
                    tree &= node.mirror_mask() == 15 && node.dpp_row_mask == 15 && node.dpp_bank_mask == 15 &&
                        node.dpp_bound_zero;
            }
            if (!tree || std::any_of(code.begin() + k + 1, code.begin() + first + 9,
                    [&](const Inst &i) { return targets.contains(i.pc); })) continue;
            wave_reductions.emplace(save.pc, WaveReduction{op, restore.pc, select.src[1], read.dst,
                                                          save.dst, mask.dst, acc, peer, identity});
            for (size_t j = k + 1; j <= first + 8; ++j) wave_reduction_steps.insert(code[j].pc);
            k = first + 8;
        }
    }

    static bool local(const Inst &i) {
        return GraphicsMaskRegions::local_alu(i) || i.name == "s_waitcnt" || i.name == "s_nop" ||
               (i.dpp_control && !i.mirror_mask() && i.dst >= gfx1013::operand::vgpr_base);
    }
    static bool is_wqm(const Inst &i, bool narrow) { return i.name == (narrow ? "s_wqm_b32" : "s_wqm_b64"); }
    static bool implicit_sample_2d(const Inst &i) {
        return i.enc == Encoding::Image && i.op == 32 && ((i.a >> 3) & 7) == 1 && !(i.b >> 31);
    }
    static bool quad_arm_sample(const Inst &i) {
        const unsigned dim = (i.a >> 3) & 7;
        return i.enc == Encoding::Image && (dim == 1 || dim == 5) && !(i.b >> 31) &&
            (i.op == 0x20 || i.op == 0x22 || i.op == 0x27);
    }

    void find_local_exec(const Program &p, bool narrow, bool deferred_masks) {
        if (!narrow || !entry_filter || (!selected_material_filter && !complement_filter)) return;
        const auto &code = p.code;
        const unsigned coverage = entry_filter->coverage;
        const auto after_filter = (std::max)(selected_material_filter ? selected_material_filter->apply : 0u,
                                             complement_filter ? complement_filter->apply : 0u);
        const auto limit = entry_filter->finish == UINT_MAX ? code.size() : p.at.at(entry_filter->finish);
        using Action = LocalExec::Action;
        auto mov_save = [](const Inst &i) { return i.name == "s_mov_b32" && i.src[0] == 126 && i.dst < 106; };
        auto cmpx = [](const Inst &i) {
            return i.enc == Encoding::Vopc && i.dst == 126 && i.name.starts_with("v_cmpx_") &&
                !i.dpp_control && !i.dpp8_selectors && !i.subword && !i.scale && !i.clamp;
        };
        auto overlaps = [](const Inst &i, unsigned reg) {
            const unsigned width = i.enc == Encoding::Vopc ? 1 : GraphicsMaskRegions::scalar_width(i);
            return i.dst <= reg && reg - i.dst < width;
        };
        auto remember_writes = [](const Inst &i, std::set<unsigned> &writes) {
            const unsigned width = i.enc == Encoding::Vopc ? 1 : GraphicsMaskRegions::scalar_width(i);
            for (unsigned r = i.dst; r < i.dst + width && r <= 106; ++r) writes.insert(r);
        };
        auto typed_table_load = [&](size_t k) {
            const auto &i = code[k];
            if (i.enc != Encoding::Mubuf || i.name != "buffer_load_format" || i.op > 1 ||
                (i.a & 0x3ffffu) != 0x2000 || (i.b >> 24) != 128) return false;
            const unsigned base = ((i.b >> 16) & 31) * 4;
            if (base + 4 > 106) return false;
            const auto &state = p.before[k];
            auto word = state[base];
            if (word.type != Symbol::Type::descriptor) return false;
            for (unsigned r = base + 1; r < base + 4; ++r) {
                word.offset += 4;
                if (!(state[r] == word)) return false;
            }
            return true;
        };
        auto readonly = [&](size_t k) {
            const auto &i = code[k];
            if (overlaps(i, coverage) || carry_destination(i)) return false;
            // A constant sampler-table lookup has no cross-lane effect.
            // The regular SMEM lowering still validates its address and range.
            const bool fixed_sampler = i.enc == Encoding::Smem && i.op == 2 && (i.b >> 25) == 125 &&
                p.before[k][i.src[0]].type == Symbol::Type::sampler_heap;
            return scalar_parks.contains(i.pc) || wave_bitfield_steps.contains(i.pc) ||
                GraphicsMaskRegions::local_alu(i) || plain_scalar(i) ||
                !graphics_mask_logic_32(i, p.before[k]).empty() ||
                GraphicsMaskRegions::fixed_scalar_load(i, p.before[k]) || fixed_sampler || typed_table_load(k) ||
                (i.enc == Encoding::Image && (i.op == 0 || i.op == 0x24 || i.op == 0x27)) ||
                (i.enc == Encoding::Vopc && i.dst <= 106 && !i.dpp_control && !i.dpp8_selectors) ||
                (i.name == "v_readfirstlane_b32" && i.dst < 106 && i.src[0] >= 256 &&
                 !i.dpp_control && !i.dpp8_selectors && !i.subword && !i.scale && !i.clamp && !i.abs && !i.neg) ||
                i.name == "s_waitcnt" || i.name == "s_nop" || i.name == "s_clause" || i.name == "v_nop";
        };
        auto skip_to = [&](size_t k, size_t last) -> std::optional<size_t> {
            const auto &i = code[k];
            if (!i.branch() || i.op != 8 || i.target() <= i.next) return {};
            const size_t target = p.at.at(i.target());
            return target <= last ? std::optional<size_t>{target} : std::nullopt;
        };
        std::set<unsigned> targets;
        for (const auto &i : code)
            if (i.branch()) targets.insert(i.target());
        auto after_local_alu = [&](size_t k, size_t end) {
            while (k < end && !targets.contains(code[k].pc) &&
                   GraphicsMaskRegions::local_alu(code[k]) && !carry_destination(code[k])) ++k;
            return k;
        };
        auto reaching_vcc_compare = [&](size_t k, size_t begin) {
            while (k > begin && !targets.contains(code[k].pc)) {
                const auto &op = code[--k];
                if (op.enc == Encoding::Vopc && op.dst == 106)
                    return op.name.starts_with("v_cmp_") && !op.dpp_control && !op.dpp8_selectors &&
                        !op.scale && !op.clamp;
                const auto carry = carry_destination(op);
                if (op.branch() || overlaps(op, 106) || (carry && *carry == 106)) return false;
            }
            return false;
        };
        std::optional<ScalarFlow> scalar_flow;
        auto deferred_save = [&](size_t def, size_t end) -> size_t {
            if (!deferred_masks || def + 1 >= end || targets.contains(code[def + 1].pc)) return end;
            const auto &scc = code[def + 1];
            const bool replaces_scc = scc.enc == Encoding::Sopc || scc.name == "s_and_b32" ||
                scc.name == "s_or_b32" || scc.name == "s_xor_b32";
            if (!replaces_scc || std::find(scc.src.begin(), scc.src.end(), 253) != scc.src.end()) return end;

            // A delayed save may be in a different block or inside a loop.
            // Keep the mask as the AND's SSA bit only when every incoming
            // path carries this definition and exactly one save reads it.
            const unsigned mask = code[def].dst;
            size_t save = end;
            for (size_t k = def + 1; k < end; ++k) {
                const auto &op = code[k];
                if (op.name != "s_and_saveexec_b32" || op.src[0] != mask) continue;
                if (!scalar_flow) scalar_flow.emplace(p);
                const auto defs = scalar_flow->scalar_defs(k, mask);
                if (!defs.contains(def)) continue;
                if (save != end || defs.size() != 1) return end;
                save = k;
            }
            return save;
        };

        // A lane can bypass a read-only arm if it loses EXEC. No instruction
        // in the arm may need another lane's value or publish a side effect.
        // Each recursive range also proves that no branch enters past its gate.
        struct EnclosingRestore { size_t index; unsigned branch; };
        std::optional<unsigned> unproven_instruction;
        std::function<bool(size_t, size_t, unsigned, std::optional<EnclosingRestore>,
                           LocalExec &, std::set<unsigned> &)> scan;
        auto arm = [&](size_t begin, size_t end, unsigned depth, LocalExec &plan,
                       std::set<unsigned> &writes, std::optional<EnclosingRestore> enclosing) -> std::optional<size_t> {
            if (depth >= 8 || begin + 2 >= end) return {};
            const auto &save = code[begin];
            if (save.dst == coverage || save.dst >= 106) return {};
            size_t gate = begin;
            if (mov_save(save)) {
                ++gate;
                while (gate < end && !cmpx(code[gate])) {
                    const bool buffer = typed_table_load(gate);
                    if (!buffer && (!readonly(gate) || overlaps(code[gate], save.dst))) break;
                    // A typed load writes a VGPR, even when its encoded index equals the saved SGPR.
                    if (buffer && !depth) plan.entry_buffer_reads.insert(code[gate].pc);
                    ++gate;
                }
                if (gate + 1 >= end || !cmpx(code[gate])) {
                    if (gate < end) unproven_instruction = code[gate].pc;
                    return {};
                }
                plan.steps.emplace(save.pc, LocalExec::Step{Action::save});
                plan.steps.emplace(code[gate].pc, LocalExec::Step{depth ? Action::compare : Action::outer_compare});
            } else if (save.name == "s_and_saveexec_b32") {
                const unsigned src = save.src[0];
                if (src == 106) {
                    plan.steps.emplace(save.pc, LocalExec::Step{Action::intersect, src, !depth});
                } else if (auto input = plan.combined_inputs.find(save.pc); input != plan.combined_inputs.end()) {
                    plan.steps.emplace(save.pc, LocalExec::Step{Action::intersect, input->second, !depth});
                } else if (begin && plan.steps.contains(code[begin - 1].pc) &&
                           plan.steps.at(code[begin - 1].pc).action == Action::unite &&
                           code[begin - 1].dst == src && !targets.contains(save.pc)) {
                    plan.steps.emplace(save.pc, LocalExec::Step{Action::intersect, 1024 + code[begin - 1].pc, !depth});
                } else if (src < 106 && p.before[begin][src].type == Symbol::Type::lane_mask && !p.before[begin][src].offset) {
                    plan.steps.emplace(save.pc, LocalExec::Step{Action::intersect_compare, src, !depth});
                } else return {};
            } else return {};

            const size_t branch = gate + 1;
            const auto split = skip_to(branch, enclosing && enclosing->index == end ? end : end - 1);
            const unsigned slot = 1024 + code[gate].pc;
            if (!split) {
                if (!depth || branch >= end || code[branch].branch()) return {};
                // Here the scalar instructions execute even when EXEC is zero.
                // Guard only lane-local VGPR writes until the saved mask returns.
                for (size_t k = begin; k <= gate; ++k) {
                    if (k != begin && targets.contains(code[k].pc)) return {};
                    plan.body.insert(code[k].pc);
                    remember_writes(code[k], writes);
                }
                for (size_t k = branch; k < end; ++k) {
                    const auto &op = code[k];
                    if (targets.contains(op.pc)) return {};
                    if (op.name == "s_mov_b32" && op.dst == 126 && op.src[0] == save.dst) {
                        plan.steps.emplace(op.pc, LocalExec::Step{Action::restore});
                        plan.body.insert(op.pc);
                        return k;
                    }
                    if (GraphicsMaskRegions::local_alu(op) && !carry_destination(op)) {
                        plan.masked_writes.emplace(op.pc, slot);
                    } else if (!(plain_scalar(op) || op.name == "s_waitcnt" || op.name == "s_nop") ||
                               overlaps(op, coverage) || overlaps(op, save.dst)) return {};
                    remember_writes(op, writes);
                    plan.body.insert(op.pc);
                }
                return {};
            }
            plan.branches.emplace(code[branch].pc, std::pair{slot, false});
            size_t restore = *split;
            const auto &inverse = code[*split];
            const bool has_else = inverse.name == "s_andn2_b32" && inverse.dst == 126 &&
                                  inverse.src[0] == save.dst && inverse.src[1] == 126;
            if (has_else) {
                if (*split + 2 >= end) return {};
                const auto join = skip_to(*split + 1, enclosing && enclosing->index == end ? end : end - 1);
                if (!join) return {};
                restore = *join;
                plan.steps.emplace(inverse.pc, LocalExec::Step{Action::inverse});
                plan.branches.emplace(code[*split + 1].pc, std::pair{slot, true});
                plan.merges.emplace(inverse.pc, slot);
                plan.body.insert(inverse.pc);
                plan.body.insert(code[*split + 1].pc);
            }
            const auto &resume = code[restore];
            const bool shares_restore = restore == end;
            if (!shares_restore) {
                if (resume.name != "s_mov_b32" || resume.dst != 126 || resume.src[0] != save.dst) return {};
                plan.steps.emplace(resume.pc, LocalExec::Step{Action::restore});
            }
            plan.merges.emplace(resume.pc, slot);
            for (size_t k = begin; k <= branch; ++k) {
                plan.body.insert(code[k].pc);
                remember_writes(code[k], writes);
                if (k != begin && targets.contains(code[k].pc)) return {};
            }
            plan.body.insert(resume.pc);
            std::set<unsigned> then_writes, else_writes;
            const auto then_restore = has_else ? std::nullopt :
                std::optional{EnclosingRestore{restore, code[branch].pc}};
            if (!scan(branch + 1, *split, depth + 1, then_restore, plan, then_writes)) return {};
            if (has_else && !scan(*split + 2, restore, depth + 1,
                                  shares_restore ? std::nullopt : std::optional{EnclosingRestore{restore, code[*split + 1].pc}},
                                  plan, else_writes)) return {};
            // A nested arm can skip straight to the parent's restore. In
            // that form its own saved register may be used as scratch after
            // parking, provided the last arm instruction reloads that save.
            const auto reloaded = restore > branch + 1 ? scalar_parks.find(code[restore - 1].pc) : scalar_parks.end();
            const bool recovered = shares_restore && !has_else && reloaded != scalar_parks.end() &&
                !reloaded->second.write && reloaded->second.value == ParkValue::saved_exec &&
                reloaded->second.producer == save.pc && code[restore - 1].dst == save.dst;
            if ((then_writes.contains(save.dst) && !recovered) || else_writes.contains(save.dst)) return {};
            if (has_else) {
                then_writes.insert(128);
                plan.expire.emplace(inverse.pc, then_writes);
            }
            writes.insert(then_writes.begin(), then_writes.end());
            writes.insert(else_writes.begin(), else_writes.end());
            writes.insert(128);
            plan.expire[resume.pc].insert(writes.begin(), writes.end());
            for (const auto &i : code) {
                // Both arms finish at the enclosing restore. Its own skip
                // edge cannot enter either inner arm.
                if (shares_restore && i.pc == enclosing->branch) continue;
                if (i.branch() && i.target() > save.pc && i.target() <= resume.pc &&
                    plan.body.contains(i.target()) &&
                    (i.pc < save.pc || i.pc >= resume.pc || !plan.body.contains(i.pc))) return {};
            }
            return restore;
        };
        scan = [&](size_t begin, size_t end, unsigned depth, std::optional<EnclosingRestore> enclosing,
                   LocalExec &plan, std::set<unsigned> &writes) {
            std::vector<bool> reachable(end - begin + 1);
            reachable[0] = true;
            std::set<unsigned> branches;
            for (size_t k = begin; k < end; ++k) {
                if (!reachable[k - begin]) continue;
                const auto &i = code[k];
                if (const auto reduction = wave_reductions.find(i.pc); reduction != wave_reductions.end()) {
                    const auto &wave = reduction->second;
                    const auto restore = p.at.at(wave.restore);
                    if (restore >= end) return false;
                    for (size_t j = k; j <= restore; ++j) plan.body.insert(code[j].pc);
                    writes.insert({wave.saved, wave.mask, wave.result, 128});
                    k = restore;
                } else if (mov_save(i) || i.name == "s_and_saveexec_b32") {
                    std::set<unsigned> nested_writes;
                    const auto restore = arm(k, end, depth, plan, nested_writes, enclosing);
                    if (!restore) return false;
                    writes.insert(nested_writes.begin(), nested_writes.end());
                    k = *restore;
                    if (k == end) {
                        reachable.back() = true;
                        break;
                    }
                } else {
                    plan.body.insert(i.pc);
                    if (i.branch()) {
                        if (i.op != 2 && ((i.op != 4 && i.op != 5) || k == begin ||
                            code[k - 1].enc != Encoding::Sopc || targets.contains(i.pc))) return false;
                        const auto target = p.at.at(i.target());
                        if (target <= k || target > end) return false;
                        branches.insert(i.pc);
                        reachable[target - begin] = true;
                        if (i.op == 2) continue;
                    } else if (i.name == "s_and_b32" && i.dst < 106 && i.dst != coverage &&
                               (i.src[0] == 106 || i.src[1] == 106)) {
                        const unsigned other = i.src[i.src[0] == 106 ? 1 : 0];
                        if (other >= 106 || p.before[k][other].type != Symbol::Type::lane_mask ||
                            p.before[k][other].offset || !reaching_vcc_compare(k, begin)) {
                            unproven_instruction = i.pc;
                            return false;
                        }
                        size_t save = after_local_alu(k + 1, end);
                        if (save == end || targets.contains(code[save].pc) ||
                            code[save].name != "s_and_saveexec_b32" || code[save].src[0] != i.dst)
                            save = deferred_save(k, end);
                        if (save == end || plan.combined_inputs.contains(code[save].pc)) {
                            unproven_instruction = i.pc;
                            return false;
                        }
                        plan.steps.emplace(i.pc, LocalExec::Step{Action::and_vcc});
                        plan.combined_inputs.emplace(code[save].pc, 1024 + i.pc);
                    } else if (i.name == "s_or_b32" && i.dst < 106 && i.dst != coverage &&
                               i.src[0] == 106 && i.src[1] < 106 &&
                               p.before[k][i.src[1]].type == Symbol::Type::lane_mask && k + 1 < end) {
                        const auto &next = code[k + 1];
                        if (next.name == "s_and_saveexec_b32" && next.src[0] == i.dst) {
                            plan.steps.emplace(i.pc, LocalExec::Step{Action::unite});
                        } else if (k + 2 < end && !targets.contains(next.pc) && reaching_vcc_compare(k, begin) &&
                                   next.name == "s_or_b32" && next.dst == i.dst && next.src[1] == i.dst &&
                                   next.src[0] < 106 && next.src[0] != i.dst &&
                                   p.before[k + 1][next.src[0]].type == Symbol::Type::lane_mask &&
                                   code[k + 2].name == "s_and_saveexec_b32" && code[k + 2].src[0] == i.dst) {
                            plan.steps.emplace(i.pc, LocalExec::Step{Action::unite});
                            plan.steps.emplace(next.pc, LocalExec::Step{Action::unite, 1024 + i.pc});
                        } else {
                            const size_t invert = after_local_alu(k + 1, end);
                            const size_t save = invert == end ? end : after_local_alu(invert + 1, end);
                            if (!reaching_vcc_compare(k, begin) || p.before[k][i.src[1]].offset ||
                                invert == end || targets.contains(code[invert].pc) ||
                                code[invert].name != "s_xor_b32" || code[invert].dst != i.dst ||
                                code[invert].src[0] != i.dst || constant32(code[invert], code[invert].src[1]) != ~Word{} ||
                                save == end || targets.contains(code[save].pc) ||
                                code[save].name != "s_and_saveexec_b32" || code[save].src[0] != i.dst) {
                                unproven_instruction = i.pc;
                                return false;
                            }
                            plan.steps.emplace(i.pc, LocalExec::Step{Action::unite});
                            plan.steps.emplace(code[invert].pc, LocalExec::Step{Action::negate_mask, 1024 + i.pc});
                            plan.combined_inputs.emplace(code[save].pc, 1024 + code[invert].pc);
                        }
                    } else if (auto step = plan.steps.find(i.pc); step != plan.steps.end() &&
                               (step->second.action == Action::unite || step->second.action == Action::negate_mask)) {
                        // The preceding VCC union proved the input to this operation.
                    } else if (!readonly(k)) {
                        unproven_instruction = i.pc;
                        return false;
                    }
                    remember_writes(i, writes);
                }
                reachable[k + 1 - begin] = true;
            }
            // From this range, a scalar branch can reach its exit or a
            // scanned instruction. A nested arm is atomic to its parent.
            for (const auto &op : code) {
                if (!op.branch()) continue;
                const auto dest = p.at.at(op.target());
                if (dest >= begin && dest < end && plan.body.contains(op.target()) &&
                    !branches.contains(op.pc) && (op.pc < code[begin].pc || op.pc >= code[end].pc)) return false;
                if (branches.contains(op.pc) && dest < end && !reachable[dest - begin]) return false;
            }
            return static_cast<bool>(reachable.back());
        };
        for (size_t k = p.at.at(after_filter) + 1; k < limit; ++k) {
            if (!mov_save(code[k]) && code[k].name != "s_and_saveexec_b32") continue;
            LocalExec candidate;
            std::set<unsigned> writes;
            unproven_instruction.reset();
            const auto restore = arm(k, limit, 0, candidate, writes, std::nullopt);
            if (!restore) {
                if (unproven_instruction) local_exec.unproven_instructions.emplace(code[k].pc, *unproven_instruction);
                continue;
            }
            const bool external_entry = std::any_of(code.begin(), code.end(), [&](const Inst &i) {
                return i.branch() && i.target() != code[k].pc && candidate.body.contains(i.target()) &&
                    !candidate.body.contains(i.pc);
            });
            if (external_entry) continue;
            local_exec.steps.merge(candidate.steps);
            local_exec.branches.merge(candidate.branches);
            local_exec.merges.merge(candidate.merges);
            local_exec.expire.merge(candidate.expire);
            local_exec.masked_writes.merge(candidate.masked_writes);
            local_exec.entry_buffer_reads.merge(candidate.entry_buffer_reads);
            local_exec.body.merge(candidate.body);
            local_exec.quad_restores.insert(code[*restore].pc);
            k = *restore;
        }
    }
    void find_entry_filter(const Program &p, bool narrow) {
        const auto &code = p.code;
        const Name mov = narrow ? "s_mov_b32" : "s_mov_b64";
        const Name and_mask = narrow ? "s_and_b32" : "s_and_b64";
        const Name and_not = narrow ? "s_andn2_b32" : "s_andn2_b64";
        const unsigned words = narrow ? 1 : 2;
        auto aligned = [&](unsigned reg) { return reg < 106 && (narrow || !(reg & 1)); };
        const auto it = std::find_if(code.begin(), code.end(), [](const auto &op) { return op.branch(); });
        const auto n = static_cast<size_t>(it - code.begin());
        if (it == code.end() || n < 5 || n + 2 >= code.size() || it->op != 4) return;
        const auto &cmp = code[n - 2], &update = code[n - 1];
        const auto &expand = code[n + 1], &apply = code[n + 2];
        const unsigned coverage = update.dst, temp = expand.dst, saved = apply.src[0];
        if (!aligned(coverage) || !aligned(temp) || !aligned(saved) || coverage == temp || coverage == saved || temp == saved ||
            cmp.enc != Encoding::Vopc || cmp.dst != 126 || cmp.name.substr(0, 7) != "v_cmpx_" ||
            cmp.name.find("class") != Name::npos || cmp.dpp_control || cmp.dpp8_selectors || cmp.subword ||
            update.name != and_not || update.src[0] != coverage || update.src[1] != 126 ||
            !is_wqm(expand, narrow) || expand.src[0] != coverage ||
            apply.name != and_mask || apply.dst != 126 || apply.src[1] != temp) return;

        const auto target = p.at.find(it->target());
        if (target == p.at.end() || target->second <= n + 2 || target->second + 3 >= code.size()) return;
        const size_t end = target->second;
        auto intersect_coverage = [&](const Inst &op) {
            return op.name == and_mask && op.dst == 126 && op.src[0] == 126 && op.src[1] == coverage;
        };
        const auto &restore = code[end + 1], &output = code[end + 2];
        if (!intersect_coverage(code[end]) || restore.name != mov || restore.dst != 126 ||
            restore.src[0] != coverage || output.enc != Encoding::Export || (output.a & 0x1fff) != 0x1890 ||
            code[end + 3].name != "s_endpgm") return;

        bool saved_coverage = false, quad = false, saved_quad = false;
        for (size_t k = 0; k < n - 2; ++k) {
            const auto &op = code[k];
            const auto width = GraphicsMaskRegions::scalar_width(op);
            auto overwrites = [&](unsigned reg) {
                auto carry = carry_destination(op);
                return (width && op.dst < reg + words && reg < op.dst + width) ||
                       (carry && *carry < reg + words && reg < *carry + 2);
            };
            if (op.name == mov && op.src[0] == 126 && op.dst == coverage && !quad) {
                saved_coverage = true;
            } else if (is_wqm(op, narrow) && op.src[0] == 126 && op.dst == 126 && !quad && saved_coverage) {
                quad = true;
            } else if (op.name == mov && op.src[0] == 126 && op.dst == saved && quad) {
                saved_quad = true;
            } else {
                if (overwrites(126) || op.name.find("saveexec") != Name::npos || op.enc == Encoding::Export ||
                    op.name == "s_endpgm") return;
                if (overwrites(coverage)) saved_coverage = false;
                if (overwrites(saved)) saved_quad = false;
            }
        }
        if (!saved_coverage || !saved_quad || std::any_of(code.begin() + n + 3, code.end(), [&](const auto &op) {
                return op.branch() && op.target() <= apply.pc;
            })) return;
        entry_filter = EntryFilter{cmp.pc, update.pc, it->pc, expand.pc, apply.pc, coverage};
        for (auto first = code.begin() + n + 3; first != code.end(); ++first) {
            if (first->pc == code[end].pc || !intersect_coverage(*first)) continue;
            auto last = first + 1;
            while (last != code.end() && (GraphicsMaskRegions::local_alu(*last) ||
                   (last->enc == Encoding::Export && ((last->a >> 4) & 63) < 8) || last->name == "s_waitcnt"))
                ++last;
            if (last == code.end() || last->name != "s_endpgm" ||
                std::none_of(first + 1, last, [](const auto &op) { return op.enc == Encoding::Export; }) ||
                std::any_of(code.begin(), code.end(), [&](const auto &op) {
                    return op.branch() && first->pc < op.target() && op.target() <= last->pc;
                })) continue;
            entry_filter->finish = first->pc;
            entry_filter->finish_end = last->pc;
            break;
        }
    }

    void find_material_filter(const Program &p, bool narrow) {
        if (!entry_filter) return;
        const auto &code = p.code;
        const Name and_mask = narrow ? "s_and_b32" : "s_and_b64";
        const Name and_not = narrow ? "s_andn2_b32" : "s_andn2_b64";
        const Name save_mask = narrow ? "s_and_saveexec_b32" : "s_and_saveexec_b64";
        const unsigned coverage = entry_filter->coverage;
        const unsigned empty_target = code[p.at.at(entry_filter->skip)].target();
        auto compare = [](const Inst &op, unsigned dest) {
            auto mask_operand = [](unsigned r) { return r >= 106 && r <= 127; };
            return op.enc == Encoding::Vopc && op.dst == dest && op.name.substr(0, 6) == "v_cmp_" &&
                op.name.find("class") == Name::npos && !op.dpp_control && !op.dpp8_selectors && !op.subword &&
                !mask_operand(op.src[0]) && !mask_operand(op.src[1]);
        };
        for (size_t begin = p.at.at(entry_filter->apply) + 1; begin < code.size(); ++begin) {
            const auto &bypass = code[begin];
            if (!bypass.branch() || (bypass.op != 4 && bypass.op != 5) || bypass.target() <= bypass.next) continue;
            const size_t join = p.at.at(bypass.target());
            if (join - begin < 11) continue;
            const size_t n = join - 10;
            const auto &a = code[n], &b = code[n + 1], &both = code[n + 2], &save = code[n + 3];
            const auto &update = code[n + 4], &empty = code[n + 5];
            const auto &expand_0 = code[n + 6], &apply_0 = code[n + 7];
            const auto &expand_1 = code[n + 8], &apply_1 = code[n + 9];
            const unsigned saved = both.dst, quad = expand_0.dst;
            if (saved >= 106 || quad >= 106 || (!narrow && ((saved | quad) & 1)) ||
                saved == quad || saved == coverage || quad == coverage ||
                !compare(a, 106) || !compare(b, saved) || both.name != and_mask ||
                both.src[0] != 106 || both.src[1] != saved || save.name != save_mask ||
                save.dst != saved || save.src[0] != saved || update.name != and_not ||
                update.dst != coverage || update.src[0] != coverage || update.src[1] != 126 ||
                !empty.branch() || empty.op != 4 || empty.target() != empty_target)
                continue;
            auto expands = [&](const Inst &op) {
                return is_wqm(op, narrow) && op.dst == quad && op.src[0] == coverage;
            };
            auto applies = [&](const Inst &op, unsigned parent) {
                return op.name == and_mask && op.dst == 126 && op.src[0] == parent && op.src[1] == quad;
            };
            // The first expanded EXEC is dead: the last pair reconstructs
            // it from the value saved before narrowing, not from that write.
            if (!expands(expand_0) || !applies(apply_0, 126) || !expands(expand_1) || !applies(apply_1, saved) ||
                std::any_of(code.begin(), code.end(), [&](const auto &op) {
                    return op.branch() && bypass.next <= op.target() && op.target() < bypass.target();
                })) continue;
            std::set<unsigned> loads;
            bool simple = true;
            for (size_t k = begin + 1; k < n; ++k) {
                const auto &op = code[k];
                const unsigned width = GraphicsMaskRegions::scalar_width(op);
                if (width && op.dst < coverage + (narrow ? 1u : 2u) && coverage < op.dst + width) {
                    simple = false;
                    break;
                }
                if (op.enc == Encoding::Image && op.op == 0 && ((op.a >> 3) & 7) == 1 && !(op.b >> 31)) {
                    loads.insert(op.pc);
                } else if (!GraphicsMaskRegions::fixed_scalar_load(op, p.before[k]) &&
                           !GraphicsMaskRegions::local_alu(op) && op.name != "s_waitcnt" &&
                           op.name != "s_nop" && op.name != "s_clause") {
                    simple = false;
                    break;
                }
            }
            if (!simple) continue;
            material_filter = MaterialFilter{a.pc, b.pc, both.pc, save.pc, update.pc, empty.pc,
                expand_0.pc, apply_0.pc, expand_1.pc, apply_1.pc, std::move(loads)};
            return;
        }
    }

    void find_selected_material_filter(Program &p) {
        if (!entry_filter) return;
        auto &code = p.code;
        const unsigned coverage = entry_filter->coverage;
        const unsigned empty_target = code[p.at.at(entry_filter->skip)].target();
        auto no_mask_operand = [](const Inst &op) {
            auto mask = [](unsigned r) { return r >= 106 && r <= 127; };
            return !mask(op.src[0]) && !mask(op.src[1]);
        };
        auto compare = [&](const Inst &op, unsigned dest, Name prefix) {
            return op.enc == Encoding::Vopc && op.dst == dest && op.name.substr(0, prefix.size()) == prefix &&
                op.name.find("class") == Name::npos && !op.dpp_control && !op.dpp8_selectors &&
                !op.subword && no_mask_operand(op);
        };
        for (size_t k = p.at.at(entry_filter->apply) + 1; k + 12 < code.size(); ++k) {
            auto &branch = code[k];
            if (!branch.branch() || branch.op != 8 || branch.target() <= branch.next ||
                !compare(code[k - 1], 126, "v_cmpx_")) continue;
            const size_t join = p.at.at(branch.target());
            if (join - k < 11 || join + 2 >= code.size()) continue;
            const size_t n = join - 10;
            const auto &select = code[n], &test = code[n + 1], &combine = code[n + 2], &save_kill = code[n + 3];
            const auto &update = code[n + 4], &empty = code[n + 5];
            const auto &expand = code[join], &apply = code[join + 1];
            const unsigned mask = select.dst, saved = apply.src[0];
            if (mask >= 106 || saved >= 106 || mask == coverage || saved == coverage || mask == saved ||
                select.name != "s_cselect_b32" || select.src[0] != 126 || select.src[1] != 128 ||
                !compare(test, 106, "v_cmp_") || combine.name != "s_or_b32" || combine.dst != mask ||
                combine.src[0] != mask || combine.src[1] != 106 || save_kill.name != "s_and_saveexec_b32" ||
                save_kill.dst != mask || save_kill.src[0] != mask || update.name != "s_andn2_b32" ||
                update.dst != coverage || update.src[0] != coverage || update.src[1] != 126 ||
                !empty.branch() || empty.op != 4 || empty.target() != empty_target)
                continue;
            auto expands = [&](const Inst &op) {
                return is_wqm(op, true) && op.src[0] == coverage && op.dst < 106 &&
                    op.dst != coverage && op.dst != saved;
            };
            auto applies = [](const Inst &op, unsigned parent, unsigned quad) {
                return op.name == "s_and_b32" && op.dst == 126 && op.src[0] == parent && op.src[1] == quad;
            };
            const auto &first_expand = code[n + 6], &second_expand = code[n + 8];
            if (!expands(expand) || !applies(apply, saved, expand.dst) || !expands(first_expand) || !expands(second_expand) ||
                first_expand.dst == mask || second_expand.dst != first_expand.dst ||
                !applies(code[n + 7], 126, first_expand.dst) || !applies(code[n + 9], mask, second_expand.dst)) continue;

            size_t outer = k;
            while (outer > 0 && !code[--outer].branch()) {}
            const auto &bypass = code[outer];
            if (!bypass.branch() || (bypass.op != 4 && bypass.op != 5) || bypass.target() != code[join + 2].pc ||
                std::any_of(code.begin(), code.end(), [&](const auto &op) {
                    return &op != &branch && op.branch() && bypass.next <= op.target() && op.target() <= apply.pc;
                })) continue;
            auto overlaps = [&](const Inst &op, unsigned r) {
                const auto width = GraphicsMaskRegions::scalar_width(op);
                return width && op.dst <= r && r - op.dst < width;
            };
            auto local = [&](const Inst &op) {
                return GraphicsMaskRegions::local_alu(op) || op.name == "s_waitcnt" ||
                    op.name == "s_nop" || op.name == "s_clause";
            };
            std::set<unsigned> raw_loads, texture_loads;
            size_t saved_at = k;
            bool valid = true, numeric_scc = false;
            for (size_t at = outer + 1; at < n; ++at) {
                if (at == k - 1 || at == k) continue;
                const auto &op = code[at];
                if (at < k && op.name == "s_mov_b32" && op.dst == saved && op.src[0] == 126 && saved_at == k) {
                    saved_at = at;
                    continue;
                }
                if (overlaps(op, coverage) || overlaps(op, saved)) {
                    valid = false;
                    break;
                }
                if (at < k && op.enc == Encoding::Mubuf && op.name == "buffer_load_dword" && (op.a & 0x2000)) {
                    raw_loads.insert(op.pc);
                } else if (at > k && op.enc == Encoding::Image && op.op == 0 && ((op.a >> 3) & 7) == 1 && !(op.b >> 31)) {
                    texture_loads.insert(op.pc);
                } else if (at > k && op.enc == Encoding::Sopc && op.name == "s_cmp_eq_u32" &&
                           op.src[0] < 106 && op.src[1] == 128 && !numeric_scc) {
                    numeric_scc = true;
                } else if (!local(op) && !GraphicsMaskRegions::fixed_scalar_load(op, p.before[at])) {
                    valid = false;
                    break;
                }
            }
            if (!valid || !numeric_scc || saved_at == k) continue;
            selected_material_filter = SelectedMaterialFilter{code[saved_at].pc, code[k - 1].pc, branch.pc,
                select.pc, test.pc, combine.pc, save_kill.pc, update.pc, empty.pc, expand.pc, apply.pc,
                {first_expand.pc, code[n + 7].pc, second_expand.pc, code[n + 9].pc},
                std::move(raw_loads), std::move(texture_loads)};
            // The emitted SCC is the exact whole-wave test of logical EXEC.
            branch.op = 4;
            branch.name = "s_cbranch_scc0";
            return;
        }
    }

    void find_shared_exec_arm(const Program &p, bool narrow) {
        if (!entry_filter) return;
        const auto &code = p.code;
        const Name mov = narrow ? "s_mov_b32" : "s_mov_b64";
        const Name and_mask = narrow ? "s_and_b32" : "s_and_b64";
        auto compare = [](const Inst &op, unsigned dest, Name prefix) {
            return op.enc == Encoding::Vopc && op.dst == dest && op.name.substr(0, prefix.size()) == prefix &&
                op.name.find("class") == Name::npos && !op.dpp_control && !op.dpp8_selectors && !op.subword;
        };
        const unsigned apply = selected_material_filter ? selected_material_filter->apply : entry_filter->apply;
        const size_t begin = p.at.at(apply) + 1;
        for (size_t k = begin + 2; k + 8 < code.size(); ++k) {
            const auto &first = code[k];
            const auto &save = code[k - 2];
            const unsigned saved = save.dst;
            if (!first.branch() || first.op != 8 || first.target() <= first.next ||
                save.name != mov || save.src[0] != 126 || saved >= 106 || (!narrow && (saved & 1)) ||
                saved == entry_filter->coverage || !compare(code[k - 1], 126, "v_cmpx_")) continue;
            const size_t restore = p.at.at(first.target());
            if (restore < k + 7 || code[restore].name != mov || code[restore].dst != 126 ||
                code[restore].src[0] != saved) continue;
            const size_t t = restore - 6;
            const auto &c0 = code[t], &c1 = code[t + 1], &combine = code[t + 2];
            const auto &select = code[t + 3], &out_cmp = code[t + 4], &out_select = code[t + 5];
            const unsigned temp = combine.dst;
            if (temp >= 106 || (!narrow && (temp & 1)) || temp == saved || temp == entry_filter->coverage ||
                !compare(c0, 106, "v_cmp_") || !compare(c1, temp, "v_cmp_") || combine.name != and_mask ||
                combine.src[0] != 106 || combine.src[1] != temp || select.name != "v_cndmask_b32" ||
                !select.wide || select.src[2] != temp || !compare(out_cmp, 106, "v_cmp_") ||
                out_select.name != "v_cndmask_b32" || out_select.src[2] != 106) continue;
            const bool body_ok = std::all_of(code.begin() + k + 1, code.begin() + t, [](const auto &op) {
                if (op.name == "v_cndmask_b32" || carry_destination(op)) return false;
                return GraphicsMaskRegions::local_alu(op) || op.name == "s_waitcnt" || op.name == "s_nop" ||
                    (op.enc == Encoding::Image && op.op == 0 && ((op.a >> 3) & 7) == 1 && !(op.b >> 31));
            });
            if (!body_ok) continue;
            for (size_t second = restore + 3; second + 1 < code.size(); ++second) {
                const auto &other = code[second], &jump = code[second + 1];
                const auto &second_save = code[second - 2];
                if (!other.branch() || other.op != 8 || other.target() != first.target() ||
                    !jump.branch() || jump.op != 2 || jump.target() != first.next || second_save.name != mov ||
                    second_save.dst != saved || second_save.src[0] != 126 ||
                    !compare(code[second - 1], 126, "v_cmpx_")) continue;
                const bool closed = std::none_of(code.begin(), code.end(), [&](const auto &op) {
                    if (!op.branch() || &op == &first || &op == &other || &op == &jump) return false;
                    return (first.next <= op.target() && op.target() <= first.target()) ||
                           (second_save.pc < op.target() && op.target() <= jump.pc) ||
                           (save.pc < op.target() && op.target() <= first.pc);
                });
                if (!closed) continue;
                shared_exec_arm = SharedExecArm{{save.pc, second_save.pc}, {code[k - 1].pc, code[second - 1].pc},
                    {first.pc, other.pc}, first.next, combine.pc, select.pc, code[restore].pc};
                return;
            }
        }
    }

    void find_complement_filter(const Program &p, bool narrow) {
        if (!entry_filter || !shared_exec_arm) return;
        const auto &code = p.code;
        const unsigned coverage = entry_filter->coverage;
        const unsigned empty_target = code[p.at.at(entry_filter->skip)].target();
        const Name xor_mask = narrow ? "s_xor_b32" : "s_xor_b64";
        const Name save_mask = narrow ? "s_and_saveexec_b32" : "s_and_saveexec_b64";
        const Name and_not = narrow ? "s_andn2_b32" : "s_andn2_b64";
        const Name and_mask = narrow ? "s_and_b32" : "s_and_b64";
        auto general_mask = [&](unsigned reg) { return reg < 106 && (narrow || !(reg & 1)) && reg != coverage; };
        for (size_t k = p.at.at(shared_exec_arm->restore) + 1; k + 7 < code.size(); ++k) {
            const auto &invert = code[k];
            if (invert.name != xor_mask || invert.src[0] != 106 || invert.src[1] != 193 ||
                !general_mask(invert.dst)) continue;
            size_t c = k;
            while (c && (code[c - 1].name == "s_waitcnt" || code[c - 1].name == "s_nop")) --c;
            if (c <= p.at.at(shared_exec_arm->restore) + 1) continue;
            const auto &cmp = code[c - 1], &save = code[k + 1], &update = code[k + 2], &empty = code[k + 3];
            const auto &expand_0 = code[k + 4], &apply_0 = code[k + 5];
            const auto &expand_1 = code[k + 6], &apply_1 = code[k + 7];
            const unsigned parent = invert.dst, quad = expand_0.dst;
            if (cmp.enc != Encoding::Vopc || cmp.dst != 106 || cmp.name != "v_cmp_eq_u32" ||
                !((cmp.src[0] == 193 && cmp.src[1] >= 256) || (cmp.src[1] == 193 && cmp.src[0] >= 256)) ||
                cmp.dpp_control || cmp.dpp8_selectors || cmp.subword || cmp.abs || cmp.neg || cmp.scale || cmp.clamp ||
                save.name != save_mask || save.dst != parent || save.src[0] != parent ||
                update.name != and_not || update.dst != coverage || update.src[0] != coverage || update.src[1] != 126 ||
                !empty.branch() || empty.op != 4 || empty.target() != empty_target ||
                !general_mask(quad) || quad == parent) continue;
            auto expands = [&](const Inst &op) { return is_wqm(op, narrow) && op.dst == quad && op.src[0] == coverage; };
            auto applies = [&](const Inst &op, unsigned src) {
                return op.name == and_mask && op.dst == 126 && op.src[0] == src && op.src[1] == quad;
            };
            if (!expands(expand_0) || !applies(apply_0, 126) || !expands(expand_1) || !applies(apply_1, parent) ||
                std::any_of(code.begin(), code.end(), [&](const auto &op) {
                    return op.branch() && cmp.pc < op.target() && op.target() <= apply_1.pc;
                })) continue;
            complement_filter = ComplementCoverageFilter{cmp.pc, invert.pc, save.pc, update.pc, empty.pc,
                {expand_0.pc, apply_0.pc, expand_1.pc}, apply_1.pc};
            return;
        }
    }

    void find_scalar_branches(Program &p, bool narrow) {
        if (!selected_material_filter && !complement_filter) return;
        auto &code = p.code;
        const Name and_mask = narrow ? "s_and_b32" : "s_and_b64";
        const unsigned apply = selected_material_filter ? selected_material_filter->apply : complement_filter->apply;
        const auto first = code.begin() + p.at.at(apply) + 1;
        if (first == code.end()) return;
        std::set<unsigned> leaders{first->pc};
        for (const auto &op : code) {
            if (op.branch()) {
                leaders.insert(op.target());
                if (op.op != 2) leaders.insert(op.next);
            } else if (op.name == "s_endpgm" && p.at.count(op.next)) {
                leaders.insert(op.next);
            }
        }
        auto cmp_to = [](const Inst &op, unsigned dest) {
            auto scalar = [](unsigned reg) { return reg < 106 || (reg >= 128 && reg <= 248) || reg == 255; };
            return op.enc == Encoding::Vopc && (op.name == "v_cmp_eq_f32" || op.name == "v_cmp_neq_f32" ||
                op.name == "v_cmp_ge_f32" || op.name == "v_cmp_lt_f32" || op.name == "v_cmp_le_f32") && op.dst == dest &&
                scalar(op.src[0]) && scalar(op.src[1]) && !op.dpp_control && !op.dpp8_selectors && !op.subword;
        };
        auto preserves_exec = [](const Inst &op) {
            const unsigned width = GraphicsMaskRegions::scalar_width(op);
            const bool explicit_write = width && op.dst <= 127 && op.dst + width > 126;
            const auto carry = carry_destination(op);
            return !explicit_write && (!carry || *carry < 125 || *carry > 127) &&
                op.name.find("saveexec") == Name::npos;
        };
        auto local_without_mask = [](const Inst &op) {
            if (op.name == "v_cndmask_b32" || carry_destination(op)) return false;
            return GraphicsMaskRegions::local_alu(op) || op.enc == Encoding::Mix || op.enc == Encoding::Interp ||
                op.name == "s_waitcnt" || op.name == "s_nop" || op.name == "s_clause";
        };
        auto record_quad_arms = [&](auto branch, auto lane_local) {
            const auto taken = code.begin() + p.at.at(branch->target());
            const auto jump = taken - 1;
            const bool diamond = jump > branch && jump->branch() && jump->op == 2 && jump->target() > taken->pc;
            const auto join = diamond ? code.begin() + p.at.at(jump->target()) : taken;
            auto read_only = [&](const Inst &op) {
                return lane_local(op) || op.enc == Encoding::Smem || plain_scalar(op) || op.name == "v_readfirstlane_b32" ||
                    quad_arm_sample(op) || op.quad_ds_swizzle();
            };
            const bool closed = std::none_of(code.begin(), code.end(), [&](const auto &op) {
                return &op != &*branch && (!diamond || &op != &*jump) && op.branch() &&
                    branch->next <= op.target() && op.target() <= join->pc;
            });
            if (!closed || !std::all_of(branch + 1, diamond ? jump : taken, read_only) ||
                !std::all_of(taken, join, read_only)) return;
            scalar_quad_joins.insert(join->pc);
            // A scalar condition picks one arm for the entire physical
            // quad, and neither arm changes the reaching logical EXEC.
            for (auto op = branch + 1; op != join; ++op) {
                if (quad_arm_sample(*op)) scalar_quad_samples.insert(op->pc);
                if (op->quad_ds_swizzle()) scalar_quad_swizzles.insert(op->pc);
            }
        };
        for (auto branch = first; branch != code.end(); ++branch) {
            if (branch != first && branch->branch() && (branch->op == 4 || branch->op == 5) &&
                branch->target() > branch->next && !leaders.count(branch->pc)) {
                const auto &compare = *(branch - 1);
                if (compare.enc == Encoding::Sopc && plain_scalar(compare))
                    record_quad_arms(branch, local_without_mask);
            }
            if (!branch->branch() || (branch->op != 6 && branch->op != 7) || branch->target() <= branch->next)
                continue;
            // The two terms, mask writes, and branch must all be on one
            // edge. A target between them would bypass a reaching value.
            const auto begin = code.begin() + p.at.at(*std::prev(leaders.upper_bound(branch->pc)));
            auto intersect = std::find_if(begin, branch, [&](const auto &op) {
                return op.name == and_mask && op.dst == 106 && op.src[0] == 126 && op.src[1] < 106 &&
                    (narrow || !(op.src[1] & 1));
            });
            if (intersect == branch) continue;
            const unsigned mask = intersect->src[1];
            auto inert = [&](const Inst &op) {
                if (local_without_mask(op)) return true;
                if (op.name != "v_cndmask_b32" || !op.wide || op.src[2] >= 106 || op.src[2] == mask ||
                    op.src[0] == mask || op.src[1] == mask || op.src[0] == 106 || op.src[1] == 106)
                    return false;
                const auto &condition = p.before[p.at.at(op.pc)][op.src[2]];
                return condition.type == Symbol::Type::lane_mask && !condition.offset &&
                    (narrow || (!(op.src[2] & 1) && p.before[p.at.at(op.pc)][op.src[2] + 1] ==
                        Symbol{condition.type, condition.value, 1}));
            };
            if (!std::all_of(intersect + 1, branch, inert)) continue;
            ScalarVccBranch matched{UINT_MAX, intersect->pc};
            auto after_select = intersect;
            while (after_select > begin && inert(*(after_select - 1))) --after_select;
            const bool scalar_exec_select = narrow && mask != entry_filter->coverage && after_select - begin >= 2 &&
                (after_select - 1)->name == "s_cselect_b32" && (after_select - 1)->dst == mask &&
                (after_select - 1)->src[0] == 126 && (after_select - 1)->src[1] == 128 &&
                (after_select - 2)->name == "s_cmpk_eq_u32" && (after_select - 2)->dst < 106;
            const auto &state = p.before[p.at.at(intersect->pc)];
            const auto &condition = state[mask];
            const bool reaching_mask = condition.type == Symbol::Type::lane_mask && !condition.offset &&
                (narrow || state[mask + 1] == Symbol{condition.type, condition.value, 1});
            const auto producer = reaching_mask ? code.begin() + p.at.at(condition.value) : intersect;
            if (scalar_exec_select) {
                // The select makes either EXEC or zero. Intersecting it with
                // the unchanged nonempty EXEC preserves the scalar condition.
                matched.exec_select = (after_select - 1)->pc;
            } else if (producer >= begin && producer < intersect && cmp_to(*producer, mask) &&
                std::all_of(producer + 1, intersect, preserves_exec)) {
                // Other comparisons may use VCC while the scalar-source
                // comparison waits in its own SGPR. Match the reaching write.
                matched.compare = producer->pc;
            } else if (const auto cmp = std::find_if(begin, intersect, [&](const auto &op) { return cmp_to(op, mask); });
                       cmp == intersect) {
                // A later arm can remask the same scalar comparison. The
                // parser must prove its exact definition on every edge, and
                // the original producer must already have been lowered.
                if (!reaching_mask || std::none_of(scalar_vcc_branches.begin(), scalar_vcc_branches.end(), [&](const auto &earlier) {
                        return earlier.compare == condition.value && earlier.second_compare == UINT_MAX;
                    })) continue;
                matched.compare = condition.value;
            } else {
                auto combine = std::find_if_not(cmp + 1, intersect, inert);
                if (combine == intersect || combine->name != and_mask || combine->dst != mask || combine->src[0] != 106 ||
                    combine->src[1] != mask || !std::all_of(combine + 1, intersect, inert)) continue;
                auto first_cmp = std::find_if(begin, cmp, [&](const auto &op) { return cmp_to(op, 106); });
                if (first_cmp == cmp || !std::all_of(first_cmp + 1, cmp, inert)) continue;
                matched.compare = first_cmp->pc;
                matched.second_compare = cmp->pc;
                matched.combine = combine->pc;
            }

            record_quad_arms(branch, inert);
            scalar_vcc_branches.push_back(matched);
            // P remains nonempty after either recognized material update,
            // and subsequent supported instructions cannot change EXEC.
            // The SCC produced by the final S_AND is the VCCZ/NZ condition.
            branch->op -= 2;
            branch->name = branch->op == 4 ? "s_cbranch_scc0" : "s_cbranch_scc1";
        }
    }

    void find_exact_coverage_tail(const Program &p, bool narrow) {
        if (narrow || !entry_filter || !complement_filter || entry_filter->finish != UINT_MAX) return;
        const auto &code = p.code;
        const unsigned coverage = entry_filter->coverage;
        const auto first = code.begin() + p.at.at(complement_filter->apply) + 1;
        auto readonly = [](const Inst &op) {
            return (GraphicsMaskRegions::local_alu(op) && !carry_destination(op)) || plain_scalar(op) ||
                (op.enc == Encoding::Smem && op.dst + memory_count(op) <= 106) ||
                (op.enc == Encoding::Image && (op.op == 0 || op.op == 0x27)) ||
                op.name == "s_waitcnt" || op.name == "s_nop" || op.name == "s_clause" || op.name == "v_nop";
        };
        auto writes_coverage = [&](const Inst &op) {
            const unsigned width = GraphicsMaskRegions::scalar_width(op);
            const auto carry = carry_destination(op);
            return (width && op.dst < coverage + 2 && coverage < op.dst + width) ||
                (carry && *carry < coverage + 2 && coverage < *carry + 2);
        };
        const auto begin = std::find_if(first, code.end(), [&](const auto &op) {
            return op.name == "s_and_b64" && op.dst == 126 && op.src[0] == 126 && op.src[1] == coverage;
        });
        if (begin == code.end() || std::any_of(first, begin, writes_coverage)) return;
        const auto compare = std::find_if_not(begin + 1, code.end(), readonly);
        if (code.end() - compare < 4 || compare->name != "v_cmp_class_f32" || compare->dst > 104 ||
            (compare->dst & 1) || compare->subword || compare->dpp_control || compare->dpp8_selectors) return;
        const auto save = std::find_if_not(compare + 1, code.end(), readonly);
        if (code.end() - save < 2 || std::any_of(compare + 1, save, [&](const Inst &op) {
                const unsigned width = GraphicsMaskRegions::scalar_width(op);
                return width && op.dst < compare->dst + 2 && compare->dst < op.dst + width;
            })) return;
        const auto skip = save + 1;
        if (save->name != "s_and_saveexec_b64" || save->dst > 104 || (save->dst & 1) ||
            save->src[0] != compare->dst || save->dst == coverage || !skip->branch() || skip->op != 8 ||
            skip->target() <= skip->next) return;
        const auto restore = code.begin() + p.at.at(skip->target());
        if (restore->name != "s_mov_b64" || restore->dst != 126 || restore->src[0] != save->dst ||
            !std::all_of(skip + 1, restore, readonly)) return;
        const auto output = std::find_if_not(restore + 1, code.end(), readonly);
        if (code.end() - output < 2 || output->enc != Encoding::Export || ((output->a >> 4) & 63) >= 8 ||
            (output + 1)->name != "s_endpgm") return;
        // Nobody can bypass the coverage filter or enter the exact suffix
        // with an earlier logical EXEC. Only the recognized arm can skip.
        for (const auto &op : code) {
            if (!op.branch() || op.pc == skip->pc) continue;
            if ((op.pc < first->pc && first->pc <= op.target() && op.target() <= output->pc) ||
                (begin->pc < op.target() && op.target() <= output->pc) ||
                (op.pc >= begin->pc && op.pc <= output->pc)) return;
        }
        if (std::any_of(begin + 1, output, writes_coverage)) return;
        ExactCoverageTail tail{begin->pc, compare->pc, save->pc, skip->pc, restore->pc, output->pc, {128}};
        // The physical lane branch is narrower than a guest whole-wave
        // EXECZ branch. Only VGPR writes can be observed after its join.
        for (auto op = skip + 1; op != restore; ++op) {
            const unsigned width = GraphicsMaskRegions::scalar_width(*op);
            if (width && op->dst < save->dst + 2 && save->dst < op->dst + width) return;
            for (unsigned x = 0; x < width; ++x) tail.arm_scalars.insert(op->dst + x);
        }
        exact_tail = std::move(tail);
    }
    // A CMPX rejects covered lanes, then the shader continues with full
    // quads until the terminal coverage restore. A quad with no survivors
    // can execute the read-only body because all its exports are discarded.
    void raster_kill_guard(Program &p) {
        auto &ops = p.code;
        if (ops.size() < 12) return;
        const size_t end = ops.size() - 4;
        const auto &empty = ops[end], &restore = ops[end + 1], &output = ops[end + 2];
        const unsigned coverage = restore.src[0];
        auto exact = [&](const Inst &op) {
            return op.name == "s_and_b64" && op.dst == gfx1013::reg::exec_lo && op.src[0] == gfx1013::reg::exec_lo &&
                   op.src[1] == coverage;
        };
        if (coverage > 104 || (coverage & 1) || !exact(empty) ||
            restore.name != "s_mov_b64" || restore.dst != gfx1013::reg::exec_lo ||
            output.enc != Encoding::Export || (output.a & 0x1fff) != 0x1890 ||
            ops[end - 1].name != "s_endpgm" || ops.back().name != "s_endpgm") return;
        for (size_t n = 1; n + 5 < end; ++n) {
            const auto &cmp = ops[n], &filter = ops[n + 1], &expand_op = ops[n + 3], &apply = ops[n + 4];
            auto &skip = ops[n + 2];
            const unsigned quad = apply.src[0];
            if (cmp.enc != Encoding::Vopc || cmp.dst != gfx1013::reg::exec_lo || cmp.name.substr(0,7) != "v_cmpx_" ||
                cmp.dpp_control ||
                filter.name != "s_andn2_b64" || filter.dst != coverage || filter.src[0] != coverage ||
                filter.src[1] != gfx1013::reg::exec_lo || !skip.branch() || skip.op != 4 || skip.target() != empty.pc ||
                !is_wqm(expand_op,false) || expand_op.src[0] != coverage || expand_op.dst > 104 ||
                (expand_op.dst & 1) || expand_op.dst == coverage ||
                apply.name != "s_and_b64" || apply.dst != gfx1013::reg::exec_lo || apply.src[1] != expand_op.dst ||
                quad > 104 || (quad & 1) || quad == coverage || quad == expand_op.dst) continue;
            size_t saved = n;
            while (saved) {
                const auto &op = ops[--saved];
                const unsigned width = GraphicsMaskRegions::scalar_width(op);
                if (op.branch() || (width && ((op.dst <= quad + 1 && quad < op.dst + width) ||
                                              (op.dst <= gfx1013::reg::exec_hi &&
                                               gfx1013::reg::exec_lo < op.dst + width))) ||
                    carry_destination(op) ||
                    std::any_of(op.src.begin(),op.src.end(),[&](unsigned r) { return r == quad || r == quad + 1; }))
                    break;
            }
            const auto &save = ops[saved];
            if (save.name != "s_mov_b64" || save.dst != quad || save.src[0] != gfx1013::reg::exec_lo) continue;
            const auto first_export = std::find_if(ops.begin()+n+5,ops.begin()+end,
                [](const auto &op) { return op.enc == Encoding::Export; });
            const auto final = std::find_if(ops.begin()+n+5,first_export,exact);
            if (final == first_export) continue;
            const bool closed = std::none_of(ops.begin(),ops.end(),[&](const auto &op) {
                if (&op == &skip || !op.branch()) return false;
                const unsigned to = op.target();
                if ((to > save.pc && to <= apply.pc) || to > final->pc) return true;
                return (op.pc < save.pc && to > save.pc) || (op.pc > apply.pc && to <= apply.pc);
            });
            if (!closed) continue;
            const bool read_only = std::all_of(ops.begin()+n+5,ops.begin()+end-1,[&](const auto &op) {
                const unsigned width = GraphicsMaskRegions::scalar_width(op);
                if (width && op.dst <= coverage + 1 && coverage < op.dst + width) return false;
                if (auto carry = carry_destination(op); carry && *carry == coverage) return false;
                return (op.enc != Encoding::Lds || op.quad_ds_swizzle()) && op.name != "s_endpgm" &&
                       op.name.find("barrier") == Name::npos && op.name.find("sendmsg") == Name::npos &&
                       op.name.find("store") == Name::npos && op.name.find("atomic") == Name::npos &&
                       (op.enc != Encoding::Export || (&op > &*final && ((op.a >> 4) & 63) < 8));
            });
            if (!read_only) continue;
            kill_save = save.pc;
            kill_compare = cmp.pc;
            kill_filter = filter.pc;
            kill_expand = expand_op.pc;
            kill_apply = apply.pc;
            kill_restore = final->pc;
            kill_coverage = coverage;
            GraphicsMaskRegions::skip_proven(skip);
            for (size_t k = end; k < ops.size(); ++k) p.at.erase(ops[k].pc);
            ops.resize(end);
            return;
        }
    }
    // Within a scalar-only diamond the lane bits can be inspected without
    // assigning any desktop pixel a guest lane index. The original EXEC must
    // be restored before committing vector results.
    void numeric_guards(Program &p, bool narrow) {
        const auto mov = narrow ? "s_mov_b32" : "s_mov_b64";
        std::multimap<unsigned, unsigned> incoming;
        for (const auto &op : p.code)
            if (op.branch())
                incoming.emplace(op.target(), op.pc);
        for (size_t n = 0; n + 2 < p.code.size(); ++n) {
            const auto &wqm = p.code[n];
            auto &skip = p.code[n + 1];
            if (!is_wqm(wqm, narrow) || wqm.dst != gfx1013::reg::exec_lo || wqm.src[0] >= gfx1013::reg::vcc_lo ||
                !skip.branch() ||
                (skip.op != 8 && skip.op != 9) || skip.target() <= skip.pc)
                continue;
            size_t end = n + 2;
            std::vector<unsigned> reads;
            for (; end < p.code.size(); ++end) {
                const auto &i = p.code[end];
                if (i.name == mov && i.dst == gfx1013::reg::exec_lo)
                    break;
                if (i.name == mov && i.src[0] == gfx1013::reg::exec_lo && i.dst < gfx1013::reg::vcc_lo) {
                    reads.push_back(i.pc);
                    continue;
                }
                if (i.branch() && i.target() > i.pc && (i.op == 2 || i.op == 4 || i.op == 5))
                    continue;
                if (i.name == "s_nop")
                    continue;
                if ((i.enc != Encoding::Sop1 && i.enc != Encoding::Sop2 && i.enc != Encoding::Sopc &&
                     i.enc != Encoding::Sopk) ||
                    i.dst >= gfx1013::reg::vcc_lo || i.name.find("exec") != Name::npos ||
                    std::any_of(i.src.begin(), i.src.end(), [](unsigned r) {
                        return r == gfx1013::reg::exec_lo || r == gfx1013::reg::exec_hi;
                    }))
                    break;
            }
            if (end == p.code.size())
                continue;
            const auto &restore = p.code[end];
            if (restore.name != mov || restore.dst != gfx1013::reg::exec_lo || restore.src[0] >= gfx1013::reg::vcc_lo ||
                skip.target() > restore.pc)
                continue;
            bool closed = true;
            for (auto it = incoming.upper_bound(wqm.pc); it != incoming.end() && it->first <= restore.pc; ++it)
                if (it->second < wqm.pc || it->second >= restore.pc)
                    closed = false;
            for (size_t k = n + 1; k < end; ++k)
                if (p.code[k].branch() && p.code[k].target() > restore.pc)
                    closed = false;
            if (!closed)
                continue;
            packed.insert(wqm.pc);
            packed_reads.insert(reads.begin(), reads.end());
            packed_restores.insert(restore.pc);
            // SCC from WQM is exactly (lo | hi) != 0. No instruction
            // between WQM and the branch can overwrite SCC.
            skip.op = skip.op == 8 ? 4 : 5;
            skip.name = skip.op == 4 ? "s_cbranch_scc0" : "s_cbranch_scc1";
        }
    }
    void raster_guard(Program &p, bool narrow) {
        auto &code = p.code;
        if (code.size() < 8)
            return;
        const size_t null = code.size() - 2;
        if (code[null].enc != Encoding::Export || (code[null].a & 0x1fff) != 0x1890 ||
            code.back().name != "s_endpgm" || code[null - 1].name != "s_endpgm")
            return;
        std::vector<size_t> guards, updates;
        unsigned mask = UINT_MAX;
        for (size_t k = 0; k < null; ++k) {
            if (!code[k].branch())
                continue;
            if (k < 2 || code[k].op != 8 || code[k].target() != code[null].pc)
                return;
            const auto &wqm = code[k - 1];
            if (!is_wqm(wqm, narrow) || wqm.dst != gfx1013::reg::exec_lo ||
                wqm.src[0] > (narrow ? gfx1013::reg::last_general_sgpr : 104u) ||
                (!narrow && (wqm.src[0] & 1)) || (mask != UINT_MAX && mask != wqm.src[0]))
                return;
            mask = wqm.src[0];
            size_t f = k - 1;
            while (f > 0 && local(code[f - 1]))
                --f;
            if (!f)
                return;
            const auto &keep = code[f - 1];
            if (keep.name != (narrow ? "s_andn2_b32" : "s_andn2_b64") || keep.dst != mask || keep.src[0] != mask ||
                keep.src[1] != gfx1013::reg::vcc_lo)
                return;
            if (!guards.empty()) {
                // Only intact quads reach another filter. Comparing again
                // can remove more covered lanes, never revive a dead quad.
                for (size_t j = guards.back() + 1; j < f - 1; ++j)
                    if (!local(code[j]) && !(code[j].enc == Encoding::Vopc && code[j].dst == gfx1013::reg::vcc_lo &&
                                             code[j].name.substr(0, 6) == "v_cmp_"))
                        return;
            }
            guards.push_back(k);
            updates.push_back(f - 1);
        }
        if (guards.empty())
            return;
        size_t r = guards.back() + 1;
        while (r < null - 1 && local(code[r]))
            ++r;
        if (r >= null - 1 || code[r].name != (narrow ? "s_mov_b32" : "s_mov_b64") ||
            code[r].dst != gfx1013::reg::exec_lo ||
            code[r].src[0] != mask)
            return;
        for (size_t j = r + 1; j < null - 1; ++j) {
            const auto &i = code[j];
            if (!(GraphicsMaskRegions::local_alu(i) || i.name == "s_waitcnt" ||
                  (i.enc == Encoding::Export && ((i.a >> 4) & 63) < 8)))
                return;
        }
        // Each surviving quad runs the same finite local instructions as in
        // the nonempty guest wave. An empty quad has no observable result
        // on either edge: the only exports use the restored survivor bits.
        for (size_t j = 0; j < guards.size(); ++j) {
            filters.insert(code[updates[j]].pc);
            quad_guards.insert(code[guards[j] - 1].pc);
            GraphicsMaskRegions::skip_proven(code[guards[j]]);
        }
        exact_restore = code[r].pc;
        p.at.erase(code[null].pc);
        p.at.erase(code.back().pc);
        code.resize(null);
    }
    // A scalar instruction that neither reads nor writes EXEC or VCC.
    static bool plain_scalar(const Inst &i) {
        if (i.enc != Encoding::Sop1 && i.enc != Encoding::Sop2 && i.enc != Encoding::Sopc &&
            i.enc != Encoding::Sopk)
            return false;
        return (i.enc == Encoding::Sopc || i.dst < gfx1013::reg::vcc_lo) && i.name.find("exec") == Name::npos &&
               std::none_of(i.src.begin(), i.src.end(), [](unsigned r) {
                   return r >= gfx1013::reg::vcc_lo && r <= gfx1013::reg::exec_hi;
               });
    }
    // Cross-quad EXECZ under WQM (#2907):
    //   s_mov sE, exec; s_wqm exec, exec
    //   one or more coverage filters  v_cmp_* vcc; s_andn2 sE, sE, vcc
    //   v_cmp_* vcc; s_andn2 sM, sX, vcc     sX = sE (survivors) or exec (whole quads)
    //   s_wqm exec, sM; s_cbranch_execz J    the region writes only scalars
    //   J: s_mov exec, sE                    then a terminal colour export
    // Lanes are skipped only when EXEC is zero in the whole guest wave, so the
    // branch is a vote over the wave. It is lowered over the desktop wave,
    // under the #2835 packing contract: a correct program cannot depend on
    // which quads share a guest wave. The vote reads EXEC as modelled at the
    // branch, OR-ed across the quad, so helper lanes count as on the guest.
    void raster_vote(Program &p, bool narrow) {
        auto &code = p.code;
        const auto mov = narrow ? "s_mov_b32" : "s_mov_b64", andn2 = narrow ? "s_andn2_b32" : "s_andn2_b64";
        const unsigned last_reg = narrow ? gfx1013::reg::last_general_sgpr : 104u;
        auto aligned = [&](unsigned r) { return r <= last_reg && (narrow || !(r & 1)); };
        auto overlaps = [&](const Inst &i, unsigned r) {
            const unsigned width = i.name.find("_b64") != Name::npos ? 2 : 1;
            return i.enc != Encoding::Sopc && i.dst < r + (narrow ? 1u : 2u) && r < i.dst + width;
        };
        auto compare = [](const Inst &i) {
            return i.enc == Encoding::Vopc && i.dst == gfx1013::reg::vcc_lo && i.name.substr(0, 6) == "v_cmp_" &&
                   i.name.find("class") == Name::npos;
        };
        auto reads_mask = [](const Inst &i) {
            const auto mask = [](unsigned r) { return r >= 106 && r <= 127; };
            return mask(i.src[0]) || mask(i.src[1]);
        };
        if (!filters.empty() || code.size() < 10 || code[0].name != mov || code[0].src[0] != gfx1013::reg::exec_lo ||
            !aligned(code[0].dst) || !is_wqm(code[1], narrow) || code[1].dst != gfx1013::reg::exec_lo ||
            code[1].src[0] != gfx1013::reg::exec_lo)
            return;
        const unsigned entry = code[0].dst;
        // A scalar branch or an EXECZ immediately after CMPX may bypass one
        // complete coverage update. The CMPX arm can be projected per lane:
        // its only retained result removes coverage from executing lanes.
        // The edges merge before any cross-lane operation.
        auto skips_filter = [&](size_t k) {
            if (k <= 2 || k + 3 >= code.size()) return false;
            const auto &branch = code[k], &predicate = code[k - 1];
            const auto &cmp = code[k + 1], &filter = code[k + 2];
            if (!branch.branch() || !compare(cmp) || cmp.dpp_control || cmp.dpp8_selectors || cmp.subword ||
                filter.name != andn2 || filter.dst != entry || filter.src[0] != entry || filter.src[1] != 106)
                return false;
            const auto &join = code[k + 3];
            const bool scalar = (branch.op == 4 || branch.op == 5) && predicate.enc == Encoding::Sopc &&
                branch.target() == join.pc;
            // Both paths restore the preceding whole-quad EXEC. No
            // scratch VGPR writes or lane-exchanging operations occur in
            // the arm, and the restore immediately reconverges it.
            const bool gated = narrow && branch.op == 8 && branch.target() == join.pc &&
                predicate.enc == Encoding::Vopc && predicate.dst == 126 &&
                predicate.name.substr(0,7) == "v_cmpx_" && predicate.name.find("class") == Name::npos &&
                !predicate.dpp_control && !predicate.dpp8_selectors && !predicate.subword &&
                !reads_mask(predicate) && !reads_mask(cmp) &&
                join.name == mov && join.dst == 126 && join.src[0] < 106;
            return scalar || gated;
        };
        size_t optional_filter = code.size();
        size_t n = 2;
        while (n + 1 < code.size() && !(is_wqm(code[n], narrow) && code[n].dst == gfx1013::reg::exec_lo)) {
            if (code[n].branch()) {
                if (optional_filter != code.size() || !skips_filter(n)) return;
                optional_filter = n;
            }
            ++n;
        }
        const bool gated = optional_filter != code.size() && code[optional_filter].op == 8;
        // The only accepted source of the reconverging EXEC is a save of
        // the initial whole quad, untouched before the gate on either edge.
        unsigned quad_save = UINT_MAX;
        if (gated) {
            const unsigned source = code[optional_filter + 3].src[0];
            if (source == entry || !aligned(source)) return;
            for (size_t k = 2; k < optional_filter - 1; ++k) {
                const auto &op = code[k];
                if (op.name == mov && op.dst == source && op.src[0] == 126) quad_save = op.pc;
                else if (overlaps(op, source)) quad_save = UINT_MAX;
            }
            if (quad_save == UINT_MAX || overlaps(code[optional_filter + 1], source) ||
                overlaps(code[optional_filter + 2], source)) return;
            // VCC from the projected arm is not the whole guest compare
            // mask. Recompute it before anything could consume that state;
            // the ANDN2 leading to WQM also supersedes the arm's SCC.
            size_t compare_at = optional_filter + 4;
            while (compare_at < n && code[compare_at].name == "s_mov_b32" && plain_scalar(code[compare_at]))
                ++compare_at;
            if (compare_at + 1 >= n || !compare(code[compare_at]) || reads_mask(code[compare_at]) ||
                code[compare_at + 1].name != andn2 || code[compare_at + 1].src[1] != 106) return;
        }
        if (n + 1 >= code.size() || code[n].branch() || !code[n + 1].branch() || code[n + 1].op != 8 ||
            code[n + 1].target() <= code[n + 1].pc)
            return;
        const auto &wqm = code[n];
        auto &skip = code[n + 1];
        if (!aligned(wqm.src[0]) || wqm.src[0] == entry)
            return;
        const unsigned mask = wqm.src[0];
        // Before the vote: filters on sE, the mask write and lane-local work.
        std::vector<unsigned> filter_pcs;
        std::map<unsigned, MaskSource> mask_writes;
        bool vcc_from_compare = false;
        for (size_t k = 2; k < n; ++k) {
            const auto &i = code[k];
            if (k == optional_filter) {
                if (filter_pcs.empty() || !mask_writes.empty()) return;
                continue;
            }
            if (gated && (i.pc == quad_save || k + 1 == optional_filter || k == optional_filter + 3)) continue;
            if (compare(i)) {
                vcc_from_compare = true;
                continue;
            }
            if (i.name == andn2 && i.src[1] == gfx1013::reg::vcc_lo) {
                if (!vcc_from_compare)
                    return;
                if (i.dst == entry && i.src[0] == entry && mask_writes.empty())
                    filter_pcs.push_back(i.pc);
                else if (i.dst == mask && mask_writes.empty() &&
                         (i.src[0] == entry || i.src[0] == gfx1013::reg::exec_lo))
                    mask_writes.emplace(i.pc, i.src[0] == gfx1013::reg::exec_lo ? MaskSource::whole_quad
                                                                                : MaskSource::survivors);
                else if (i.dst == mask && i.src[0] == mask && !mask_writes.empty())
                    mask_writes.emplace(i.pc, MaskSource::narrowed);
                else
                    return;
                vcc_from_compare = false;
                continue;
            }
            if (local(i) && !(i.dst < gfx1013::operand::vgpr_base &&
                              (i.dst == gfx1013::reg::vcc_lo || i.dst == gfx1013::reg::vcc_hi)))
                continue;
            if (plain_scalar(i) && !overlaps(i, entry) && !overlaps(i, mask))
                continue;
            return;
        }
        if (filter_pcs.empty() || mask_writes.empty())
            return;
        // The region: from here on the shape is claimed, so refuse by name.
        size_t r = n + 2;
        for (; r < code.size() && !(code[r].name == mov && code[r].dst == gfx1013::reg::exec_lo); ++r) {
            const auto &i = code[r];
            if (i.name == "s_nop" || i.name == "s_waitcnt")
                continue;
            if (i.branch())
                refuse(i.pc, "cross-quad EXECZ region contains a branch");
            if (i.name.find("s_setreg") == 0 || i.name.find("s_getreg") == 0)
                refuse(i.pc, "cross-quad EXECZ region accesses a hardware register with " + string(i.name));
            if (!plain_scalar(i))
                refuse(i.pc, "cross-quad EXECZ region may only write scalars; " + string(i.name) +
                                 " depends on the lanes the vote leaves out");
            if (overlaps(i, entry))
                refuse(i.pc, "cross-quad EXECZ region overwrites the saved coverage");
        }
        if (r == code.size() || code[r].src[0] != entry || skip.target() != code[r].pc)
            refuse(skip.pc, "cross-quad EXECZ must branch to the exact coverage restore");
        for (size_t j = r + 1; j < code.size(); ++j) {
            const auto &i = code[j];
            if (i.name == "s_endpgm" && j + 1 == code.size())
                break;
            if (!(GraphicsMaskRegions::local_alu(i) || i.name == "s_waitcnt" ||
                  (i.enc == Encoding::Export && ((i.a >> 4) & 63) < 8)))
                refuse(i.pc, "cross-quad EXECZ needs a terminal colour export after the restore");
        }
        for (const auto &i : code)
            if (i.branch() && i.pc != skip.pc &&
                (optional_filter == code.size() || i.pc != code[optional_filter].pc))
                refuse(i.pc, "cross-quad EXECZ program has another branch");
        filters.insert(filter_pcs.begin(), filter_pcs.end());
        vote_masks.insert(mask_writes.begin(), mask_writes.end());
        vote_wqm = wqm.pc;
        vote_skip = skip.pc;
        exact_restore = code[r].pc;
        if (gated) {
            filter_gate_compare = code[optional_filter - 1].pc;
            filter_gate_skip = code[optional_filter].pc;
            // The control-flow edges are reconverged at this point and the
            // desktop quad has never had a narrower physical EXEC there.
            GraphicsMaskRegions::skip_proven(code[optional_filter + 3]);
        }
        // SCC carries the vote; it is uniform over the desktop wave.
        skip.op = 4;
        skip.name = "s_cbranch_scc0";
    }
    string expand(DxilModule &ir, const string &mask) const {
        auto pair = ir.binary("or", mask, ir.binary("lshr", mask, "1"));
        auto nibble = ir.binary("or", pair, ir.binary("lshr", pair, "2"));
        return ir.binary("mul", ir.binary("and", nibble, "286331153"), "15");
    }
    bool emit_packed(DirectCompute &alu, const Inst &i, bool narrow) const {
        if (packed_restores.count(i.pc)) {
            auto tag = alu.graphics_registers.find(512 + i.src[0]);
            if (tag == alu.graphics_registers.end() || tag->second != "0")
                refuse(i.pc, "numeric EXEC region requires saved raster entry coverage");
            alu.write(gfx1013::reg::exec_lo, {});
            if (!narrow)
                alu.write(gfx1013::reg::exec_hi, {});
            return true;
        }
        if (packed_reads.count(i.pc)) {
            if (!narrow && ((i.dst & 1) || i.dst > 104))
                refuse(i.pc, "unaligned EXEC read");
            alu.write(i.dst, alu.read(gfx1013::reg::exec_lo));
            if (!narrow)
                alu.write(i.dst + 1, alu.read(gfx1013::reg::exec_hi));
            return true;
        }
        const bool to_exec = packed.count(i.pc) != 0;
        const bool word = i.name == "s_wqm_b32";
        if (!to_exec && ((!word && i.name != "s_wqm_b64") || i.dst >= gfx1013::reg::vcc_lo))
            return false;
        if (!alu.graphics_predicate.empty())
            refuse(i.pc, "WQM scalar result inside a lane branch");
        if (i.src[0] >= gfx1013::reg::vcc_lo || (!word && ((i.src[0] | i.dst) & 1)))
            refuse(i.pc, "numeric WQM requires an aligned general register source");
        auto low = expand(alu.ir, alu.operand32(i, i.src[0]));
        auto high = word ? string{} : expand(alu.ir, alu.operand32(i, i.src[0] + 1));
        auto either = word ? low : alu.ir.binary("or", low, high);
        alu.write(i.dst, low);
        if (!word)
            alu.write(i.dst + 1, high);
        alu.write(gfx1013::reg::scc_slot, alu.ir.value("zext i1 " + alu.cmp("ne", either, "0") + " to i32"));
        return true;
    }
};
