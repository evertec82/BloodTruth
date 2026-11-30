// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <unordered_map>
#include <unordered_set>
#include "common/logging/classes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/breadth_first_search.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"

namespace Shader::Optimization {

static bool IsDivergentCondition(const IR::U1& condition) {
    if (condition.IsImmediate()) {
        return false;
    }
    std::unordered_set<const IR::Inst*> visited;
    std::vector<const IR::Inst*> stack;
    stack.push_back(condition.Inst());
    visited.insert(condition.Inst());
    while (!stack.empty()) {
        const IR::Inst* inst = stack.back();
        stack.pop_back();
        switch (inst->GetOpcode()) {
        case IR::Opcode::LaneId:
            return true;
        case IR::Opcode::GetAttributeU32:
            if (inst->Arg(0).Attribute() == IR::Attribute::LocalInvocationId ||
                inst->Arg(0).Attribute() == IR::Attribute::LocalInvocationIndex) {
                return true;
            }
            break;
        default:
            break;
        }
        for (size_t arg = 0; arg < inst->NumArgs(); ++arg) {
            const IR::Value arg_value = inst->Arg(arg);
            if (arg_value.IsImmediate()) {
                continue;
            }
            const IR::Inst* arg_inst = arg_value.Inst();
            if (visited.insert(arg_inst).second) {
                stack.push_back(arg_inst);
            }
        }
    }
    return false;
}

struct BlockUniformInfo {
    bool is_uniform{};
    IR::Block* hoist_block{};
    IR::U1 guard_cond{};
    u32 divergence_depth{};
    u32 loop_depth{};
};

static std::unordered_map<IR::Block*, BlockUniformInfo> AnalyzeUniformBlocks(
    const IR::Program& program, const std::unordered_set<size_t>& promoted_ifs) {
    using Type = IR::AbstractSyntaxNode::Type;

    struct ConditionalScope {
        const IR::Block* merge;
        bool divergent;
        IR::U1 cond;
    };

    std::unordered_map<IR::Block*, BlockUniformInfo> info;
    std::vector<ConditionalScope> conditionals;
    std::vector<const IR::Block*> loops;
    u32 divergence_depth{};
    IR::Block* last_uniform_block{};
    for (size_t idx = 0; idx < program.syntax_list.size(); ++idx) {
        const IR::AbstractSyntaxNode& node = program.syntax_list[idx];
        switch (node.type) {
        case Type::If: {
            const bool divergent =
                !promoted_ifs.contains(idx) && IsDivergentCondition(node.data.if_node.cond);
            conditionals.push_back({node.data.if_node.merge, divergent, node.data.if_node.cond});
            divergence_depth += static_cast<u32>(divergent);
            break;
        }
        case Type::EndIf:
            ASSERT(!conditionals.empty() && conditionals.back().merge == node.data.end_if.merge);
            divergence_depth -= static_cast<u32>(conditionals.back().divergent);
            conditionals.pop_back();
            break;
        case Type::Loop:
            loops.push_back(node.data.loop.merge);
            last_uniform_block = nullptr;
            break;
        case Type::Repeat:
            if (loops.empty() || loops.back() != node.data.repeat.merge) {
                return {};
            }
            loops.pop_back();
            last_uniform_block = nullptr;
            break;
        case Type::Block:
            if (divergence_depth == 0 && loops.empty()) {
                info[node.data.block] = {true, node.data.block, {}, 0, 0};
                last_uniform_block = node.data.block;
            } else if (divergence_depth == 1 && loops.empty() && last_uniform_block != nullptr) {
                IR::U1 div_cond{};
                for (const auto& c : conditionals) {
                    if (c.divergent) {
                        div_cond = c.cond;
                        break;
                    }
                }
                info[node.data.block] = {false, last_uniform_block, div_cond, divergence_depth, 0};
            } else {
                info[node.data.block] = {false, nullptr, {}, divergence_depth,
                                         static_cast<u32>(loops.size())};
            }
            break;
        default:
            break;
        }
    }
    if (!conditionals.empty() || !loops.empty()) {
        return {};
    }
    return info;
}

static bool HasRealSideEffects(const IR::Inst& inst) {
    return inst.MayHaveSideEffects() && inst.GetOpcode() != IR::Opcode::ConditionRef;
}

static bool IsSupportedSelectType(IR::Type type) {
    return type == IR::Type::U1 || type == IR::Type::U32 || type == IR::Type::F32 ||
           type == IR::Type::U64;
}

static bool CanHoistValue(const IR::Value& val, const IR::Block* cur_block) {
    if (val.IsImmediate()) {
        return true;
    }
    const IR::Inst* val_inst = val.Inst();
    if (val_inst->GetParent() != cur_block) {
        return true;
    }
    if (val_inst->MayHaveSideEffects() || val_inst->GetOpcode() == IR::Opcode::Phi ||
        val_inst->GetOpcode() == IR::Opcode::Ballot ||
        val_inst->GetOpcode() == IR::Opcode::ReadLane) {
        return false;
    }
    for (u32 i = 0; i < val_inst->NumArgs(); ++i) {
        const IR::Value arg = val_inst->Arg(i);
        if (!arg.IsImmediate() && arg.Inst()->GetParent() == cur_block) {
            return false;
        }
    }
    return true;
}

static bool CanHoistBallotPredicate(const IR::Inst& ballot, const IR::Block* cur_block) {
    return CanHoistValue(ballot.Arg(0), cur_block);
}

static IR::Inst* FindBallotForMaskedBitCount(const IR::Inst& mbcnt) {
    IR::Value value = mbcnt.Arg(0);
    if (value.IsImmediate()) {
        return nullptr;
    }
    IR::Inst* inst = value.Inst();
    if (inst->GetOpcode() != IR::Opcode::CompositeExtractU32x2 || inst->Arg(0).IsImmediate()) {
        return nullptr;
    }
    inst = inst->Arg(0).Inst();
    if (inst->GetOpcode() != IR::Opcode::UnpackUint2x32 || inst->Arg(0).IsImmediate()) {
        return nullptr;
    }
    inst = inst->Arg(0).Inst();
    return inst->GetOpcode() == IR::Opcode::Ballot ? inst : nullptr;
}

struct IfScopeInfo {
    size_t if_idx{};
    size_t end_idx{};
    IR::Block* pre_block{};
    IR::Block* last_body_block{};
    IR::Block* merge_block{};
    IR::U1 orig_cond{};
    bool divergent{};
    bool has_loop{};
    bool has_direct_side_effect{};
    bool has_any_side_effect{};
    bool needs_wave64{};
    std::vector<size_t> child_ifs;
};

static bool CanPromoteIfScope(const IfScopeInfo& scope,
                              const std::vector<IfScopeInfo>& all_scopes,
                              const std::unordered_set<size_t>& promote_set) {
    if (scope.has_loop || scope.has_direct_side_effect || !scope.pre_block ||
        !scope.last_body_block || !scope.merge_block) {
        return false;
    }
    for (const IR::Inst& inst : scope.merge_block->Instructions()) {
        if (inst.GetOpcode() != IR::Opcode::Phi) {
            break;
        }
        if (inst.NumArgs() != 2) {
            return false;
        }
        const IR::Block* b0 = inst.PhiBlock(0);
        const IR::Block* b1 = inst.PhiBlock(1);
        const bool match = (b0 == scope.last_body_block && b1 == scope.pre_block) ||
                           (b1 == scope.last_body_block && b0 == scope.pre_block);
        if (!match) {
            return false;
        }
        const IR::Type t0 = inst.Arg(0).Type();
        const IR::Type t1 = inst.Arg(1).Type();
        if (t0 != t1 || !IsSupportedSelectType(t0)) {
            return false;
        }
    }
    for (const size_t child_id : scope.child_ifs) {
        const auto& child = all_scopes[child_id];
        if (promote_set.contains(child_id)) {
            if (!CanPromoteIfScope(child, all_scopes, promote_set)) {
                return false;
            }
        } else if (child.has_any_side_effect && !child.pre_block) {
            return false;
        }
    }
    return true;
}

void LowerWave64BallotPass(IR::Program& program, const RuntimeInfo& runtime_info,
                           const Profile& profile) {
    if (program.info.hw_stage != HwStage::Compute || profile.subgroup_size == 64) {
        return;
    }

    const auto [size_x, size_y, size_z] = runtime_info.hw.cs.workgroup_size;
    const u32 num_threads = size_x * size_y * size_z;
    if (num_threads <= 32) {
        return;
    }

    const u32 scratch_base = Common::AlignUp(runtime_info.hw.cs.shared_memory_size, sizeof(u64));
    const u32 scratch_size =
        (Common::AlignUp(num_threads, 64) / profile.subgroup_size) * sizeof(u32);
    bool used_scratch = false;

    std::unordered_set<size_t> promoted_if_nodes;
    std::unordered_map<IR::Block*, IR::U1> block_active_mask;

    // For single-wave64 workgroups (num_threads <= 64), divergent If scopes containing
    // non-hoistable Ballot or ReadLane instructions can be promoted to uniform
    // If(WorkgroupAny(cond)) with masked Ballots, guarded side-effecting sub-Ifs, and
    // Select-preserved merge Phis.
    if (num_threads <= 64) {
        using Type = IR::AbstractSyntaxNode::Type;
        const auto initial_info = AnalyzeUniformBlocks(program, promoted_if_nodes);
        if (!initial_info.empty()) {
            std::vector<IfScopeInfo> scopes;
            std::vector<size_t> scope_stack;
            std::unordered_map<IR::Block*, std::vector<size_t>> block_enclosing_scopes;
            u32 loop_depth = 0;
            IR::Block* last_block = nullptr;
            bool structured_ok = true;

            for (size_t idx = 0; idx < program.syntax_list.size(); ++idx) {
                const auto& node = program.syntax_list[idx];
                switch (node.type) {
                case Type::If: {
                    const size_t sid = scopes.size();
                    scopes.push_back({
                        .if_idx = idx,
                        .pre_block = last_block,
                        .merge_block = node.data.if_node.merge,
                        .orig_cond = node.data.if_node.cond,
                        .divergent = IsDivergentCondition(node.data.if_node.cond),
                        .has_loop = loop_depth > 0,
                    });
                    if (!scope_stack.empty()) {
                        scopes[scope_stack.back()].child_ifs.push_back(sid);
                    }
                    scope_stack.push_back(sid);
                    break;
                }
                case Type::EndIf: {
                    if (scope_stack.empty()) {
                        structured_ok = false;
                        break;
                    }
                    const size_t sid = scope_stack.back();
                    scope_stack.pop_back();
                    scopes[sid].end_idx = idx;
                    scopes[sid].last_body_block = last_block;
                    if (!scope_stack.empty()) {
                        if (scopes[sid].has_any_side_effect) {
                            scopes[scope_stack.back()].has_any_side_effect = true;
                        }
                        if (scopes[sid].has_loop) {
                            scopes[scope_stack.back()].has_loop = true;
                        }
                    }
                    break;
                }
                case Type::Loop:
                    ++loop_depth;
                    for (const size_t sid : scope_stack) {
                        scopes[sid].has_loop = true;
                    }
                    break;
                case Type::Repeat:
                    if (loop_depth == 0) {
                        structured_ok = false;
                        break;
                    }
                    --loop_depth;
                    break;
                case Type::Block: {
                    IR::Block* blk = node.data.block;
                    last_block = blk;
                    block_enclosing_scopes[blk] = scope_stack;
                    const auto it_b = initial_info.find(blk);
                    const bool is_uniform = it_b != initial_info.end() && it_b->second.is_uniform;
                    const bool can_hoist_blk =
                        it_b != initial_info.end() && it_b->second.hoist_block != nullptr;
                    bool blk_side_effect = false;
                    bool blk_needs_promote = false;
                    for (const IR::Inst& inst : blk->Instructions()) {
                        if (HasRealSideEffects(inst)) {
                            blk_side_effect = true;
                        }
                        if (!is_uniform) {
                            if (inst.GetOpcode() == IR::Opcode::Ballot) {
                                if (!can_hoist_blk || !CanHoistBallotPredicate(inst, blk)) {
                                    blk_needs_promote = true;
                                }
                            } else if (inst.GetOpcode() == IR::Opcode::ReadLane &&
                                       inst.Arg(1).IsImmediate()) {
                                if (!can_hoist_blk || !CanHoistValue(inst.Arg(0), blk)) {
                                    blk_needs_promote = true;
                                }
                            }
                        }
                    }
                    if (blk_side_effect && !scope_stack.empty()) {
                        scopes[scope_stack.back()].has_direct_side_effect = true;
                        for (const size_t sid : scope_stack) {
                            scopes[sid].has_any_side_effect = true;
                        }
                    }
                    if (blk_needs_promote && loop_depth == 0) {
                        for (const size_t sid : scope_stack) {
                            if (scopes[sid].divergent) {
                                scopes[sid].needs_wave64 = true;
                            }
                        }
                    }
                    break;
                }
                default:
                    break;
                }
                if (!structured_ok) {
                    break;
                }
            }

            if (structured_ok && scope_stack.empty() && loop_depth == 0) {
                std::unordered_set<size_t> promote_set;
                for (size_t sid = 0; sid < scopes.size(); ++sid) {
                    if (scopes[sid].needs_wave64) {
                        promote_set.insert(sid);
                    }
                }
                // Validate outermost-to-innermost; if an outer scope can't be promoted, drop its
                // subtree from promote_set.
                std::unordered_set<size_t> valid_promotes;
                for (size_t sid = 0; sid < scopes.size(); ++sid) {
                    if (!promote_set.contains(sid)) {
                        continue;
                    }
                    if (CanPromoteIfScope(scopes[sid], scopes, promote_set)) {
                        valid_promotes.insert(sid);
                    }
                }
                // Drop any inner scope whose divergent ancestor wasn't validated.
                std::vector<size_t> ordered_promotes;
                for (size_t sid = 0; sid < scopes.size(); ++sid) {
                    if (!valid_promotes.contains(sid)) {
                        continue;
                    }
                    bool ancestors_ok = true;
                    const auto it_enc = block_enclosing_scopes.find(scopes[sid].pre_block);
                    if (it_enc != block_enclosing_scopes.end()) {
                        for (const size_t anc : it_enc->second) {
                            if (scopes[anc].divergent && !valid_promotes.contains(anc)) {
                                ancestors_ok = false;
                                break;
                            }
                        }
                    }
                    if (ancestors_ok) {
                        ordered_promotes.push_back(sid);
                    }
                }

                std::unordered_set<size_t> final_promotes(ordered_promotes.begin(),
                                                          ordered_promotes.end());
                std::unordered_map<size_t, IR::U1> scope_active_mask;
                std::unordered_set<size_t> guarded_side_effect_ifs;

                for (const size_t sid : ordered_promotes) {
                    const auto& sc = scopes[sid];
                    IR::U1 active = sc.orig_cond;
                    const auto it_enc = block_enclosing_scopes.find(sc.pre_block);
                    if (it_enc != block_enclosing_scopes.end()) {
                        for (auto it = it_enc->second.rbegin(); it != it_enc->second.rend(); ++it) {
                            if (const auto it_m = scope_active_mask.find(*it);
                                it_m != scope_active_mask.end()) {
                                IR::IREmitter ir_pre{*sc.pre_block, sc.pre_block->end()};
                                active = ir_pre.LogicalAnd(it_m->second, active);
                                break;
                            }
                        }
                    }
                    scope_active_mask[sid] = active;

                    // Emit uniform WorkgroupAny(active) in pre_block.
                    {
                        IR::IREmitter ir{*sc.pre_block, sc.pre_block->end()};
                        const IR::U32 invocation_index =
                            ir.GetAttributeU32(IR::Attribute::LocalInvocationIndex);
                        const IR::U32 subgroup_id =
                            ir.ShiftRightLogical(invocation_index, ir.Imm32(5));
                        const IR::U32 mask_low =
                            IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(active)), 0)};
                        const IR::U32 offset = ir.IAdd(
                            ir.Imm32(scratch_base), ir.ShiftLeftLogical(subgroup_id, ir.Imm32(2u)));
                        ir.WriteShared(32, mask_low, offset);
                        ir.Barrier();
                        const IR::U64 mask =
                            IR::U64{ir.LoadShared(64, false, ir.BitwiseAnd(offset, ir.Imm32(~7u)))};
                        ir.Barrier();
                        const IR::U1 any_active = ir.INotEqual(mask, ir.Imm64(u64{0}));
                        program.syntax_list[sc.if_idx].data.if_node.cond =
                            ir.ConditionRef(any_active);
                        promoted_if_nodes.insert(sc.if_idx);
                        used_scratch = true;
                    }

                    // Preserve merge Phi semantics via Select(active, val_body, val_skip).
                    {
                        IR::IREmitter ir_end{*sc.last_body_block, sc.last_body_block->end()};
                        for (IR::Inst& phi : sc.merge_block->Instructions()) {
                            if (phi.GetOpcode() != IR::Opcode::Phi) {
                                break;
                            }
                            const size_t body_idx =
                                (phi.PhiBlock(0) == sc.last_body_block) ? 0u : 1u;
                            const size_t skip_idx = 1u - body_idx;
                            const IR::Value sel =
                                ir_end.Select(active, phi.Arg(body_idx), phi.Arg(skip_idx));
                            phi.SetArg(body_idx, sel);
                        }
                    }

                    // Guard any non-promoted child If that has side effects.
                    for (const size_t child_id : sc.child_ifs) {
                        if (final_promotes.contains(child_id) ||
                            guarded_side_effect_ifs.contains(child_id)) {
                            continue;
                        }
                        const auto& child = scopes[child_id];
                        if (!child.has_any_side_effect) {
                            continue;
                        }
                        IR::IREmitter ir_c{*child.pre_block, child.pre_block->end()};
                        const IR::U1 guarded = ir_c.LogicalAnd(active, child.orig_cond);
                        program.syntax_list[child.if_idx].data.if_node.cond =
                            ir_c.ConditionRef(guarded);
                        guarded_side_effect_ifs.insert(child_id);
                    }
                }

                // Map each block inside promoted scopes to its innermost promoted active mask.
                for (const auto& [blk, enc] : block_enclosing_scopes) {
                    for (auto it = enc.rbegin(); it != enc.rend(); ++it) {
                        if (const auto it_m = scope_active_mask.find(*it);
                            it_m != scope_active_mask.end()) {
                            block_active_mask[blk] = it_m->second;
                            break;
                        }
                    }
                }
            }
        }
    }

    struct WorkItem {
        IR::Inst* inst{};
        IR::Block* hoist_block{};
        IR::U1 guard_cond{};
    };
    std::vector<WorkItem> worklist;
    std::unordered_set<const IR::Inst*> lowered_ballots;
    std::vector<IR::Inst*> mbcnt_candidates;
    const auto block_info = AnalyzeUniformBlocks(program, promoted_if_nodes);
    const auto is_block_uniform = [&](IR::Block* b) {
        const auto it = block_info.find(b);
        return it != block_info.end() && it->second.is_uniform;
    };
    for (IR::Block* block : program.blocks) {
        const auto it_b = block_info.find(block);
        const bool is_uniform = it_b != block_info.end() && it_b->second.is_uniform;
        const auto it_mask = block_active_mask.find(block);
        const IR::U1 active_mask =
            it_mask != block_active_mask.end() ? it_mask->second : IR::U1{};
        const auto push_worklist = [&](IR::Inst& inst) {
            if (is_uniform) {
                worklist.push_back({&inst, nullptr, active_mask});
                if (inst.GetOpcode() == IR::Opcode::Ballot) {
                    lowered_ballots.insert(&inst);
                }
            } else if (inst.GetOpcode() == IR::Opcode::Ballot && it_b != block_info.end() &&
                       it_b->second.hoist_block != nullptr &&
                       CanHoistBallotPredicate(inst, block)) {
                worklist.push_back({&inst, it_b->second.hoist_block, it_b->second.guard_cond});
                lowered_ballots.insert(&inst);
            } else if (inst.GetOpcode() == IR::Opcode::ReadLane && it_b != block_info.end() &&
                       it_b->second.hoist_block != nullptr &&
                       CanHoistValue(inst.Arg(0), block)) {
                worklist.push_back({&inst, it_b->second.hoist_block, it_b->second.guard_cond});
            } else {
                const u32 div_d =
                    it_b != block_info.end() ? it_b->second.divergence_depth : 999u;
                const u32 loop_d = it_b != block_info.end() ? it_b->second.loop_depth : 999u;
                const u32 lane_imm =
                    (inst.GetOpcode() == IR::Opcode::ReadLane && inst.Arg(1).IsImmediate())
                        ? inst.Arg(1).U32()
                        : 999u;
                LOG_WARNING(Render_Recompiler,
                            "{} instruction in non uniform control flow (cs={:#x} wg={}x{}x{} "
                            "lane={} div={} loop={})",
                            inst.GetOpcode(), program.info.pgm_hash, size_x, size_y, size_z,
                            lane_imm, div_d, loop_d);
            }
        };
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::ReadLane && inst.Arg(1).IsImmediate()) {
                push_worklist(inst);
            } else if (inst.GetOpcode() == IR::Opcode::Ballot) {
                push_worklist(inst);
            } else if (inst.GetOpcode() == IR::Opcode::MaskedBitCount32) {
                mbcnt_candidates.push_back(&inst);
            }
        }
    }
    for (IR::Inst* inst : mbcnt_candidates) {
        IR::Inst* const ballot = FindBallotForMaskedBitCount(*inst);
        if (ballot == nullptr || is_block_uniform(ballot->GetParent()) ||
            lowered_ballots.contains(ballot)) {
            worklist.push_back({inst, nullptr, {}});
        }
    }
    if (!worklist.empty()) {
        used_scratch = true;
    }
    if (!used_scratch) {
        return;
    }

    program.info.shared_memory_scratch_size =
        scratch_base + scratch_size - runtime_info.hw.cs.shared_memory_size;

    for (const WorkItem& item : worklist) {
        IR::Inst* inst = item.inst;
        LOG_INFO(Render_Recompiler, "Lowering {} instruction for wave64{}", inst->GetOpcode(),
                 item.hoist_block ? " (hoisted to uniform block)" : "");
        IR::Block* emit_block = item.hoist_block ? item.hoist_block : inst->GetParent();
        auto emit_pos = item.hoist_block ? item.hoist_block->end()
                                         : IR::Block::InstructionList::s_iterator_to(*inst);
        IR::IREmitter ir{*emit_block, emit_pos};
        const IR::U32 invocation_index = ir.GetAttributeU32(IR::Attribute::LocalInvocationIndex);
        const IR::U32 subgroup_id = ir.ShiftRightLogical(invocation_index, ir.Imm32(5));
        if (inst->GetOpcode() == IR::Opcode::Ballot) {
            IR::U1 pred = IR::U1{inst->Arg(0)};
            if (item.hoist_block != nullptr) {
                if (!pred.IsImmediate() && pred.Inst()->GetParent() == inst->GetParent()) {
                    auto cloned = emit_block->PrependNewInst(emit_pos, *pred.Inst());
                    pred = IR::U1{&*cloned};
                }
                pred = ir.LogicalAnd(item.guard_cond, pred);
            } else if (!item.guard_cond.IsEmpty()) {
                pred = ir.LogicalAnd(item.guard_cond, pred);
            }
            const IR::U32 mask_low =
                IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(pred)), 0)};
            const IR::U32 offset =
                ir.IAdd(ir.Imm32(scratch_base), ir.ShiftLeftLogical(subgroup_id, ir.Imm32(2u)));
            ir.WriteShared(32, mask_low, offset);
            ir.Barrier();
            const IR::U64 mask =
                IR::U64{ir.LoadShared(64, false, ir.BitwiseAnd(offset, ir.Imm32(~7u)))};
            ir.Barrier();
            inst->ReplaceUsesWithAndRemove(mask);
        } else if (inst->GetOpcode() == IR::Opcode::ReadLane) {
            IR::U32 src_val = IR::U32{inst->Arg(0)};
            if (item.hoist_block != nullptr && !src_val.IsImmediate() &&
                src_val.Inst()->GetParent() == inst->GetParent()) {
                auto cloned = emit_block->PrependNewInst(emit_pos, *src_val.Inst());
                src_val = IR::U32{&*cloned};
            }
            const IR::U32 lane32 = ir.BitwiseAnd(IR::U32{inst->Arg(1)}, ir.Imm32(31));
            const IR::U32 half = ir.ShiftRightLogical(IR::U32{inst->Arg(1)}, ir.Imm32(5u));
            const IR::U32 offset =
                ir.IAdd(ir.Imm32(scratch_base), ir.ShiftLeftLogical(subgroup_id, ir.Imm32(2u)));
            ir.WriteShared(32, ir.ReadLane(src_val, lane32), offset);
            ir.Barrier();
            const IR::U32 value =
                IR::U32{ir.LoadShared(32, false,
                                      ir.IAdd(ir.BitwiseAnd(offset, ir.Imm32(~7u)),
                                              ir.ShiftLeftLogical(half, ir.Imm32(2u))))};
            ir.Barrier();
            inst->ReplaceUsesWithAndRemove(value);
        } else if (inst->GetOpcode() == IR::Opcode::MaskedBitCount32) {
            const IR::U32 subgroup_invocation_id = ir.BitwiseAnd(invocation_index, ir.Imm32(63));
            const IR::U64 mask = ir.ISub(
                ir.ShiftLeftLogical(ir.Imm64(u64{1}), subgroup_invocation_id), ir.Imm64(u64{1}));
            const IR::U32 thread_mask{
                ir.CompositeExtract(ir.UnpackUint2x32(mask), inst->Arg(2).U1() ? 1u : 0u)};
            const IR::U32 masked_value{
                ir.BitCount(ir.BitwiseAnd(IR::U32{inst->Arg(0)}, thread_mask))};
            inst->ReplaceUsesWithAndRemove(ir.IAdd(masked_value, IR::U32{inst->Arg(1)}));
        }
    }
}

} // namespace Shader::Optimization
