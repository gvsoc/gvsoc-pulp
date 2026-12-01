// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <string.h>
#include "cpu/iss_v2/include/iss.hpp"

SnitchFpSs::SnitchFpSs(Iss &iss)
: iss(iss), fsm_event(&iss, &SnitchFpSs::fsm_handler),
  pc_signal(iss, "fp_ss/pc", ISS_REG_WIDTH, vp::SignalCommon::ResetKind::HighZ),
  loop_signal(iss, "fp_ss/frep", 1, vp::SignalCommon::ResetKind::HighZ),
  queue_signal(iss, "fp_ss/queue", 8)
{
    iss.traces.new_trace("fp_ss", &this->trace, vp::DEBUG);
    iss.new_master_port("fp_data", &this->lsu_itf, (vp::Block *)this);
}

// Operation group of the FPU an instruction goes to, from its label (RTL
// fpnew_pkg get_opgroup)
static int fpss_group(const char *label)
{
    static const struct { const char *prefix; int group; } groups[] = {
        {"fsgnj", SNITCH_FPU_NONCOMP}, {"fmin.", SNITCH_FPU_NONCOMP}, {"fmax.", SNITCH_FPU_NONCOMP},
        {"feq.", SNITCH_FPU_NONCOMP}, {"fne.", SNITCH_FPU_NONCOMP}, {"flt.", SNITCH_FPU_NONCOMP},
        {"fle.", SNITCH_FPU_NONCOMP}, {"fgt.", SNITCH_FPU_NONCOMP}, {"fge.", SNITCH_FPU_NONCOMP},
        {"fclass", SNITCH_FPU_NONCOMP}, {"fmv", SNITCH_FPU_NONCOMP},
        {"fcvt", SNITCH_FPU_CONV}, {"fcpk", SNITCH_FPU_CONV},
        {"fdiv", SNITCH_FPU_DIVSQRT}, {"fsqrt", SNITCH_FPU_DIVSQRT},
        {"fdotp", SNITCH_FPU_DOTP}, {"fndotp", SNITCH_FPU_DOTP},
        {"fsum", SNITCH_FPU_DOTP}, {"fnsum", SNITCH_FPU_DOTP},
    };
    // Vectorial forms
    if (label[0] == 'v') label++;
    for (auto &entry: groups)
    {
        if (strncmp(label, entry.prefix, strlen(entry.prefix)) == 0) return entry.group;
    }
    return SNITCH_FPU_ADDMUL;
}

void SnitchFpSs::start()
{
    // The decoder table is shared by all the cores
    if (__iss_isa_set.initialized) return;
    __iss_isa_set.initialized = true;

    // Every instruction with an FP register operand is offloaded. The kind
    // tells how it goes through the FP subsystem, see SnitchFpSsKind.
    for (iss_decoder_item_t *item: *this->iss.decode.get_insns_from_tag("all"))
    {
        iss_decoder_insn_t *desc = &item->u.insn;
        bool has_freg = false, has_freg_out = false, has_int_in = false, has_int_out = false;
        bool is_mem = false;

        desc->block_id = -1;

        for (int i = 0; i < desc->nb_args; i++)
        {
            iss_decoder_arg_t *arg = &desc->args[i];
            bool is_freg = (arg->flags & ISS_DECODER_ARG_FLAG_FREG) != 0;
            if (arg->type == ISS_DECODER_ARG_TYPE_IN_REG)
            {
                if (is_freg) has_freg = true;
                else has_int_in = true;
            }
            else if (arg->type == ISS_DECODER_ARG_TYPE_OUT_REG)
            {
                if (is_freg) has_freg = has_freg_out = true;
                else has_int_out = true;
            }
            else if (arg->type == ISS_DECODER_ARG_TYPE_INDIRECT_IMM ||
                arg->type == ISS_DECODER_ARG_TYPE_INDIRECT_REG)
            {
                is_mem = true;
            }
        }

        SnitchFpSsKind kind;
        if (desc->tags[ISA_TAG_FREP_ID])
        {
            kind = strcmp(desc->label, "frep.o") == 0 ? SNITCH_FPSS_FREP_O : SNITCH_FPSS_FREP_I;
        }
        else if (!has_freg)
        {
            // Integer memory accesses are checked against the consistency
            // address queue
            if (is_mem || strncmp(desc->label, "amo", 3) == 0 ||
                strncmp(desc->label, "lr.", 3) == 0 || strncmp(desc->label, "sc.", 3) == 0)
            {
                desc->stub_handler = &SnitchFpSs::caq_stub<false>;
                desc->stub_fast_handler = &SnitchFpSs::caq_stub<true>;
            }
            else
            {
                // The result goes to the register file when it is executed
                desc->resource_latency = SNITCH_WRITES_REGFILE;
            }
            continue;
        }
        else if (is_mem)
        {
            kind = has_freg_out ? SNITCH_FPSS_LOAD : SNITCH_FPSS_STORE;
        }
        else if (has_int_out)
        {
            kind = SNITCH_FPSS_TO_INT;
        }
        else if (has_int_in)
        {
            kind = SNITCH_FPSS_FROM_INT;
        }
        else
        {
            kind = SNITCH_FPSS_COMPUTE;
        }

        // The RTL sequencer buffers some of the instructions exchanging values
        // with the integer core (for COPIFT), the others go around it
        bool bypass = false;
        if (kind == SNITCH_FPSS_TO_INT || kind == SNITCH_FPSS_FROM_INT)
        {
            bypass = true;
            for (const char *name: {"flt.d", "fcvt.w.d", "fcvt.wu.d", "fcvt.d.w", "fcvt.d.wu",
                "fmv.x.s", "fmv.s.x"})
            {
                if (strcmp(desc->label, name) == 0) bypass = false;
            }
        }

        desc->stub_handler = &SnitchFpSs::offload_stub<false>;
        desc->stub_fast_handler = &SnitchFpSs::offload_stub<true>;
        // The FPU pipeline depth, for the additions and multiplications the
        // one of the format (RTL lat_comp_fp64 / lat_comp_fp32): an FP32
        // instruction ends with .s (scalar, or the vectorial vf*.s)
        int group = fpss_group(desc->label);
        size_t label_len = strlen(desc->label);
        bool is_fp32 = label_len > 2 && strcmp(desc->label + label_len - 2, ".s") == 0;
        const int latencies[] = {
            is_fp32 ? CONFIG_GVSOC_ISS_SNITCH_FMA_LATENCY_FP32 : CONFIG_GVSOC_ISS_SNITCH_FMA_LATENCY,
            is_fp32 ? CONFIG_GVSOC_ISS_SNITCH_DIVSQRT_LATENCY_FP32 : CONFIG_GVSOC_ISS_SNITCH_DIVSQRT_LATENCY,
            CONFIG_GVSOC_ISS_SNITCH_NONCOMP_LATENCY,
            CONFIG_GVSOC_ISS_SNITCH_CONV_LATENCY, CONFIG_GVSOC_ISS_SNITCH_DOTP_LATENCY,
        };
        desc->block_id = kind | (bypass ? SNITCH_FPSS_BYPASS : 0) | (group << SNITCH_FPSS_GROUP_SHIFT);
        desc->resource_latency = latencies[group];
        desc->resource_bandwidth = group == SNITCH_FPU_DIVSQRT;
    }
}

void SnitchFpSs::reset(bool active)
{
    if (active)
    {
        for (SnitchFpSsEntry &entry: this->queue)
        {
            for (iss_insn_t *insn: entry.stagger_insns) delete insn;
        }
        this->queue.clear();
        this->fpu_ops.clear();
        this->fpu_rr = 0;
        this->nb_insns = 0;
        this->next_seq = 0;
        this->rd_seq = 0;
        this->nb_inflight = 0;
        this->pending_bypass = false;
        this->nest_cnt = 0;
        this->loop_active = false;
        this->loop_idx = 0;
        this->nest_received_all = false;
        this->stagger_cnt = 0;
        this->issue_id = 0;
        this->current_addr = 0;
        this->current_entry = NULL;
        for (int i = 0; i < 32; i++)
        {
            this->fp_ready[i] = 0;
            this->sc_fifo[i].clear();
        }
        this->sc_mask = 0;
        this->sc_slot_id = 0;

        this->lsu_free = NULL;
        for (int i = 0; i < CONFIG_GVSOC_ISS_SNITCH_FP_LSU_NB_OUTSTANDING; i++)
        {
            SnitchFpLsuReq *req = &this->lsu_reqs[i];
            req->req.set_data((uint8_t *)&req->data);
            req->next = this->lsu_free;
            this->lsu_free = req;
        }
        this->lsu_denied = NULL;
        this->lsu_sync_reqs.clear();
        this->caq.clear();

        this->fsm_event.disable();
    }
}

bool SnitchFpSs::can_offload(SnitchFpSsKind kind)
{
    // A bypass instruction waits in the offload cut until the sequencer is
    // empty, nothing else can be offloaded meanwhile
    if (this->pending_bypass) return false;

    if (kind == SNITCH_FPSS_FREP_O || kind == SNITCH_FPSS_FREP_I)
    {
        return this->frep_accepted();
    }

    if ((kind == SNITCH_FPSS_LOAD || kind == SNITCH_FPSS_STORE) &&
        (int)this->caq.size() >= CONFIG_GVSOC_ISS_SNITCH_CAQ_DEPTH)
    {
        return false;
    }

    // The sequencer buffer plus the offload cut
    return this->nb_insns < CONFIG_GVSOC_ISS_SNITCH_SEQ_BUFFER_SIZE + 1;
}

void SnitchFpSs::caq_remove(iss_addr_t addr)
{
    for (size_t i = 0; i < this->caq.size(); i++)
    {
        if (this->caq[i] == addr)
        {
            this->caq.erase(this->caq.begin() + i);
            return;
        }
    }
}

template<bool fast>
iss_reg_t SnitchFpSs::caq_stub(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    SnitchFpSs *_this = &iss->arch.fp_ss;

    if (unlikely(!_this->caq.empty()))
    {
        iss_addr_t addr = 0;
        bool found = false;
        for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
        {
            iss_insn_arg_t *arg = &insn->args[i];
            if (arg->type == ISS_DECODER_ARG_TYPE_INDIRECT_IMM)
            {
                addr = iss->regfile.get_reg(arg->u.indirect_imm.reg_index) + arg->u.indirect_imm.imm;
                found = true;
                break;
            }
        }
        if (!found)
        {
            // Atomics, the address is in rs1
            addr = REG_GET(0);
        }

        addr &= ~(iss_addr_t)7;
        for (iss_addr_t caq_addr: _this->caq)
        {
            if (caq_addr == addr)
            {
                _this->trace.msg(vp::Trace::LEVEL_TRACE, "Integer access waiting on CAQ (pc: 0x%lx, "
                    "addr: 0x%lx)\n", pc, addr);
                iss->exec.insn_stall();
                return pc;
            }
        }
    }

    return iss_stub_handler<fast>(insn)(iss, insn, pc);
}

template<bool fast>
iss_reg_t SnitchFpSs::offload_stub(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    SnitchFpSs *_this = &iss->arch.fp_ss;
    int block_id = insn->decoder_item->u.insn.block_id;
    SnitchFpSsKind kind = (SnitchFpSsKind)(block_id & (SNITCH_FPSS_BYPASS - 1));
    bool bypass = (block_id & SNITCH_FPSS_BYPASS) != 0;

    if (!_this->can_offload(kind) || iss->arch.ipu.holds_cut(iss->clock.get_cycles()))
    {
        _this->trace.msg(vp::Trace::LEVEL_TRACE, "Offload stalled (pc: 0x%lx)\n", pc);
        iss->exec.insn_stall();
        return pc;
    }

    if (kind == SNITCH_FPSS_FREP_O || kind == SNITCH_FPSS_FREP_I)
    {
        // The loop is configured now, on the next instructions, the FREP itself
        // does not go to the buffer
        _this->frep_configure(insn, REG_GET(0));
        return iss_stub_handler<fast>(insn)(iss, insn, pc);
    }

    _this->queue.emplace_back();
    SnitchFpSsEntry &entry = _this->queue.back();
    entry.kind = kind;
    entry.latency = insn->resource_latency;
    entry.group = block_id >> SNITCH_FPSS_GROUP_SHIFT;
    entry.int_reg = -1;
    entry.int_value = 0;
    entry.caq_pending = false;
    entry.handler = iss_stub_handler<fast>(insn);
    entry.bypass = bypass;
    entry.to_f2i = kind == SNITCH_FPSS_TO_INT && iss->arch.copift_enabled;
    // Through the offload cut, and the sequencer buffer when it goes there
    entry.ready_cycle = iss->clock.get_cycles() +
        (bypass ? 1 : CONFIG_GVSOC_ISS_SNITCH_OFFLOAD_LATENCY);
    entry.seq = _this->next_seq++;

    // The last instruction of the body of the nest has arrived
    if (_this->nest_cnt > 0 && entry.seq == _this->nest[0].base_seq + _this->nest[0].max_inst)
    {
        _this->nest_received_all = true;
    }

    // The integer operands are captured now, the core may overwrite them
    // before the FP subsystem executes the instruction
    switch (kind)
    {
        case SNITCH_FPSS_LOAD:
        case SNITCH_FPSS_STORE:
            entry.int_value = REG_GET(0) + SIM_GET(0);
            _this->caq.push_back(entry.int_value & ~(iss_addr_t)7);
            entry.caq_pending = true;
            break;

        case SNITCH_FPSS_FROM_INT:
            for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
            {
                iss_decoder_arg_t *arg = &insn->decoder_item->u.insn.args[i];
                if (arg->type == ISS_DECODER_ARG_TYPE_IN_REG &&
                    !(arg->flags & ISS_DECODER_ARG_FLAG_FREG))
                {
                    entry.int_reg = insn->args[i].u.reg.index;
                    entry.int_value = iss->regfile.get_reg(entry.int_reg);
                    break;
                }
            }
            break;

        default:
            break;
    }

    entry.entry = iss->exec.insn_hold(insn);
    if (entry.to_f2i)
    {
        // The result goes to F2I, the integer register is not pending
        iss->regfile.scoreboard_insn_clear(insn);
    }
#ifdef VP_TRACE_ACTIVE
    if (!iss->trace.insn_trace.get_active())
    {
        entry.entry->trace = NULL;
    }
#else
    entry.entry->trace = NULL;
#endif

    _this->nb_inflight++;
    _this->nb_insns++;
    if (bypass)
    {
        _this->pending_bypass = true;
    }

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Offloaded instruction (pc: 0x%lx, kind: %d, "
        "nb_insns: %d)\n", pc, kind, _this->nb_insns);

    _this->fsm_event.enable();

    return iss_insn_next(iss, insn, pc);
}

void SnitchFpSs::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    SnitchFpSs *_this = &iss->arch.fp_ss;
    int64_t cycle = iss->clock.get_cycles();

    _this->fpu_output(cycle);

    // FP LSU accesses answered synchronously, whose latency has elapsed
    for (size_t i = 0; i < _this->lsu_sync_reqs.size();)
    {
        SnitchFpLsuReq *req = _this->lsu_sync_reqs[i];
        if (req->timestamp <= cycle)
        {
            _this->lsu_sync_reqs[i] = _this->lsu_sync_reqs.back();
            _this->lsu_sync_reqs.pop_back();
            _this->lsu_end(req);
        }
        else
        {
            i++;
        }
    }

    _this->issue();

    _this->queue_signal = (int)_this->queue.size();

    _this->check_idle();
}

void SnitchFpSs::check_idle()
{
    if (this->queue.empty() && this->fpu_ops.empty() && this->lsu_sync_reqs.empty())
    {
        this->fsm_event.disable();
    }
}

void SnitchFpSs::fpu_output(int64_t cycle)
{
    // The oldest operation of each group, when it has gone through its pipeline
    uint32_t reqs = 0, seen = 0;
    int heads[SNITCH_FPU_NB_GROUPS];
    for (size_t i = 0; i < this->fpu_ops.size(); i++)
    {
        SnitchFpuOp &op = this->fpu_ops[i];
        if ((seen >> op.group) & 1) continue;
        seen |= 1U << op.group;
        if (op.due > cycle) continue;
        reqs |= 1U << op.group;
        heads[op.group] = i;
    }
    if (reqs == 0) return;

    // Round-robin between the groups (RTL rr_arb_tree): in the tree, the right
    // half when it is alone, or on the bit of the pointer of the level
    int group = 0;
    for (int bit = SNITCH_FPU_ARB_LEVELS - 1; bit >= 0; bit--)
    {
        uint32_t half = (1U << (1 << bit)) - 1;
        bool left = (reqs >> group) & half;
        bool right = (reqs >> (group + (1 << bit))) & half;
        if (!left || (right && ((this->fpu_rr >> bit) & 1))) group += 1 << bit;
    }

    SnitchFpuOp op = this->fpu_ops[heads[group]];

    // A write to a full stream FIFO blocks the output
    if (op.ssr != -1 && !this->iss.arch.ssr.streamers[op.ssr]->can_write()) return;

    uint32_t upper = reqs & ~((2U << this->fpu_rr) - 1);
    this->fpu_rr = __builtin_ctz(upper ? upper : reqs);
    this->fpu_ops.erase(this->fpu_ops.begin() + heads[group]);

    int64_t ready = cycle + CONFIG_GVSOC_ISS_SNITCH_RESULT_LATENCY;
    if (op.ssr != -1)
    {
        this->iss.arch.ssr.streamers[op.ssr]->push(op.value, cycle + 1);
    }
    else if (op.reg != -1)
    {
        SnitchFpSsChainSlot *slot = this->sc_find_slot(op.reg, op.sc_slot);
        if (slot != NULL)
        {
            slot->ready = ready;
        }
        // (not chained anymore: the register waits for it)
        else if (op.sc_slot == -1 || this->fp_ready[op.reg] == INT64_MAX)
        {
            this->fp_ready[op.reg] = ready;
        }
    }

    if (op.to_f2i)
    {
        for (SnitchCopiftValue &value: this->iss.arch.f2i)
        {
            if (value.ready == INT64_MAX)
            {
                value.ready = cycle + CONFIG_GVSOC_ISS_SNITCH_RESP_LATENCY;
                break;
            }
        }
    }

    if (op.entry != NULL)
    {
        this->nb_inflight--;
        if (op.to_int && !op.to_f2i)
        {
            // Through the offload response cut
            this->iss.arch.ipu.result(op.entry);
        }
        else
        {
            this->iss.exec.insn_terminate(op.entry, op.to_f2i);
        }
    }
}

bool SnitchFpSs::frep_accepted()
{
    // As the RTL handshake: no nest, or nested in the current one, i.e. while
    // the body of the outermost loop is still being received
    if (this->nest_cnt == 0) return true;
    if (this->nest_received_all) return false;
    if (this->nest_cnt == CONFIG_GVSOC_ISS_SNITCH_FREP_NEST_DEPTH) return false;
    return this->next_seq <= this->nest[0].base_seq + this->nest[0].max_inst;
}

void SnitchFpSs::frep_configure(iss_insn_t *insn, iss_reg_t nb_iter)
{
    SnitchFpSsLoop &loop = this->nest[this->nest_cnt++];

    // The body size field is the number of instructions, on the bits of the
    // buffer index (0 for a full buffer), or that number minus one on older
    // clusters
    loop.base_seq = this->next_seq;
    loop.max_inst = (insn->uim[2] - !CONFIG_GVSOC_ISS_SNITCH_FREP_MAX_INST) &
        (CONFIG_GVSOC_ISS_SNITCH_SEQ_BUFFER_SIZE - 1);
    loop.max_iter = nb_iter & 0xFFFF;
    loop.stagger_max = insn->uim[1];
    loop.stagger_mask = insn->uim[0];
    loop.inst_cnt = 0;
    loop.iter_cnt = 0;

    if (insn->uim[2] >> 11)
    {
        this->trace.force_warning("Stream-controlled FREP loop not supported (pc: 0x%lx)\n",
            insn->addr);
    }

    this->trace.msg(vp::Trace::LEVEL_DEBUG, "FREP configured (level: %d, nb_insns: %d, "
        "nb_iter: %ld, stagger_max: %d, stagger_mask: 0x%x)\n", this->nest_cnt - 1,
        loop.max_inst + 1, loop.max_iter + 1, loop.stagger_max, loop.stagger_mask);
}

void SnitchFpSs::nest_advance()
{
    // Counters and read pointer update of the RTL nest controller, from the
    // state before the issue
    int idx = this->loop_idx;
    bool last_inst[CONFIG_GVSOC_ISS_SNITCH_FREP_NEST_DEPTH];
    bool last_iter[CONFIG_GVSOC_ISS_SNITCH_FREP_NEST_DEPTH];
    // All the loops inside loop i, up to the current one, are in their last
    // iteration
    bool last_iter_inner[CONFIG_GVSOC_ISS_SNITCH_FREP_NEST_DEPTH];

    for (int i = 0; i < this->nest_cnt; i++)
    {
        last_inst[i] = this->nest[i].inst_cnt == this->nest[i].max_inst;
        last_iter[i] = this->nest[i].iter_cnt == this->nest[i].max_iter;
    }
    for (int i = 0; i <= idx; i++)
    {
        last_iter_inner[i] = true;
        for (int j = i + 1; j <= idx; j++) last_iter_inner[i] &= last_iter[j];
    }

    int outermost_ending = -1;
    for (int i = 0; i <= idx; i++)
    {
        if (last_inst[i] && last_iter[i] && last_iter_inner[i])
        {
            outermost_ending = i;
            break;
        }
    }
    int innermost_non_ending = outermost_ending == -1 ? idx : outermost_ending - 1;
    bool nest_ends = outermost_ending == 0;

    // Stagger offset, only in the innermost loop
    if (idx == this->nest_cnt - 1)
    {
        if (nest_ends)
        {
            this->stagger_cnt = 0;
        }
        else if (last_inst[idx])
        {
            this->stagger_cnt = last_iter[idx] || this->stagger_cnt == this->nest[idx].stagger_max ?
                0 : this->stagger_cnt + 1;
        }
    }

    // Next instruction, back to the start of the innermost loop going on if it
    // is at its end
    this->rd_seq++;
    if (!nest_ends && last_inst[innermost_non_ending])
    {
        this->rd_seq = this->nest[innermost_non_ending].base_seq;
    }

    // The instructions of the inner bodies count for the outer loops on
    // their last execution
    for (int i = 0; i <= idx; i++)
    {
        if (i == idx || last_iter_inner[i])
        {
            SnitchFpSsLoop &loop = this->nest[i];
            if (last_inst[i])
            {
                loop.inst_cnt = 0;
                loop.iter_cnt = last_iter[i] ? 0 : loop.iter_cnt + 1;
            }
            else
            {
                loop.inst_cnt++;
            }
        }
    }

    if (outermost_ending > 0)
    {
        this->loop_idx = innermost_non_ending;
    }
    else if (nest_ends)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "FREP nest end\n");
        for (int i = 0; i <= this->nest[0].max_inst; i++)
        {
            this->pop_entry();
        }
        this->nest_cnt = 0;
        this->loop_active = false;
        this->loop_idx = 0;
        this->nest_received_all = false;
        this->loop_signal = false;
    }
}

void SnitchFpSs::pop_entry()
{
    SnitchFpSsEntry &entry = this->queue.front();
    if (entry.bypass)
    {
        this->pending_bypass = false;
    }
    for (iss_insn_t *insn: entry.stagger_insns) delete insn;
    this->queue.pop_front();
    this->nb_insns--;
}

bool SnitchFpSs::issue()
{
    if (this->queue.empty()) return false;

    // The nest starts with the first instruction of the outermost body, and
    // an inner loop with the first of its body
    if (this->nest_cnt > 0 && !this->loop_active && this->rd_seq == this->nest[0].base_seq)
    {
        this->loop_active = true;
        this->loop_idx = 0;
        this->loop_signal = true;
    }

    if (!this->loop_active)
    {
        if (!this->issue_entry(0, 0, 0, true)) return false;
        this->pop_entry();
        this->rd_seq++;
        return true;
    }

    for (int i = this->nest_cnt - 1; i > this->loop_idx; i--)
    {
        if (this->nest[i].base_seq == this->rd_seq)
        {
            this->loop_idx = i;
            break;
        }
    }

    // The body is at the head of the queue, it may not be all offloaded yet
    int index = this->rd_seq - this->queue.front().seq;
    if (index >= (int)this->queue.size()) return false;

    // Last execution of the instruction when all the loops containing it are
    // in their last iteration
    bool last = true;
    for (int i = 0; i <= this->loop_idx; i++)
    {
        last &= this->nest[i].iter_cnt == this->nest[i].max_iter;
    }

    int stagger_mask = this->nest[this->loop_idx].stagger_mask;
    if (!this->issue_entry(index, stagger_mask ? this->stagger_cnt : 0, stagger_mask, last))
    {
        return false;
    }

    this->nest_advance();
    return true;
}

iss_insn_t *SnitchFpSs::get_stagger_insn(SnitchFpSsEntry &entry, iss_insn_t *insn, int offset,
    int stagger_mask)
{
    if ((int)entry.stagger_insns.size() < offset)
    {
        entry.stagger_insns.resize(offset, NULL);
    }

    iss_insn_t *copy = entry.stagger_insns[offset - 1];
    if (copy == NULL)
    {
        // The staggered FP operands (mask bit 0: rd, 1: rs1, 2: rs2, 3: rs3)
        // get the offset added to their register index
        copy = new iss_insn_t(*insn);
        for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
        {
            iss_decoder_arg_t *darg = &insn->decoder_item->u.insn.args[i];
            if (!(darg->flags & ISS_DECODER_ARG_FLAG_FREG)) continue;

            int bit;
            if (darg->type == ISS_DECODER_ARG_TYPE_OUT_REG && darg->u.reg.id == 0)
            {
                bit = 0;
            }
            else if (darg->type == ISS_DECODER_ARG_TYPE_IN_REG && darg->u.reg.id < 3)
            {
                bit = darg->u.reg.id + 1;
            }
            else
            {
                continue;
            }

            if (!((stagger_mask >> bit) & 1)) continue;

            int lid = copy->args[i].u.reg.index - ISS_NB_REGS;
            int reg = ISS_NB_REGS + ((lid + offset) & 0x1f);
            copy->args[i].u.reg.index = reg;
            if (darg->type == ISS_DECODER_ARG_TYPE_OUT_REG)
            {
                copy->out_regs[darg->u.reg.id] = reg;
            }
            else
            {
                copy->in_regs[darg->u.reg.id] = reg;
            }
        }
        entry.stagger_insns[offset - 1] = copy;
    }

    return copy;
}

bool SnitchFpSs::check_operands(iss_insn_t *insn, SnitchFpSsEntry &entry)
{
    int64_t cycle = this->iss.clock.get_cycles();
    bool ssr_enabled = this->iss.arch.ssr.is_enabled();
    uint32_t ssr_reads = 0;

    // FP scoreboard: sources written back (no forwarding), and no pending
    // write on the destination. Registers mapped to an SSR are not tracked,
    // their data comes from or goes to the SSR FIFO.
    for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
    {
        iss_decoder_arg_t *darg = &insn->decoder_item->u.insn.args[i];
        if (!(darg->flags & ISS_DECODER_ARG_FLAG_FREG)) continue;
        if (darg->type != ISS_DECODER_ARG_TYPE_IN_REG &&
            darg->type != ISS_DECODER_ARG_TYPE_OUT_REG) continue;

        int lid = insn->args[i].u.reg.index - ISS_NB_REGS;
        // The FP LSU writes back to the register file, never to an SSR
        bool is_load_dest = entry.kind == SNITCH_FPSS_LOAD &&
            darg->type == ISS_DECODER_ARG_TYPE_OUT_REG;
        if (ssr_enabled && this->is_ssr_mapped(lid, is_load_dest))
        {
            if (darg->type == ISS_DECODER_ARG_TYPE_IN_REG) ssr_reads |= 1 << lid;
        }
        else if (this->is_chained(lid))
        {
            // A source waits for its oldest value, a destination does not
            // wait for the previous writes
            if (darg->type == ISS_DECODER_ARG_TYPE_IN_REG &&
                (this->sc_fifo[lid].empty() || this->sc_fifo[lid].front().ready > cycle))
            {
                return false;
            }
        }
        else if (this->fp_ready[lid] > cycle)
        {
            return false;
        }
    }

    for (int i = 0; i < CONFIG_GVSOC_ISS_SNITCH_NB_SSRS; i++)
    {
        if (((ssr_reads >> i) & 1) && !this->iss.arch.ssr.streamers[i]->can_read(cycle))
        {
            return false;
        }
    }

    if (entry.kind == SNITCH_FPSS_LOAD || entry.kind == SNITCH_FPSS_STORE)
    {
        if (this->lsu_free == NULL || this->lsu_denied != NULL) return false;
    }

    if (entry.kind != SNITCH_FPSS_LOAD && entry.kind != SNITCH_FPSS_STORE)
    {
        // Room in the pipeline of the group, whose operations may be waiting
        // for the output
        int nb_ops = 0;
        for (SnitchFpuOp &op: this->fpu_ops) nb_ops += op.group == entry.group;
        if (nb_ops >= (entry.latency > 1 ? entry.latency : 1)) return false;
        // The divider is not pipelined
        if (entry.group == SNITCH_FPU_DIVSQRT && nb_ops > 0) return false;
    }

    // COPIFT queues: the integer operand is there, room for the result
    if (entry.kind == SNITCH_FPSS_FROM_INT && this->iss.arch.copift_enabled)
    {
        std::deque<SnitchCopiftValue> &i2f = this->iss.arch.i2f;
        if (i2f.empty() || i2f.front().ready > cycle) return false;
    }
    if (entry.to_f2i && this->iss.arch.f2i.size() >= SNITCH_COPIFT_QUEUE_DEPTH) return false;

    return true;
}

bool SnitchFpSs::issue_entry(int index, int offset, int stagger_mask, bool last)
{
    int64_t cycle = this->iss.clock.get_cycles();
    SnitchFpSsEntry &entry = this->queue[index];

    if (entry.ready_cycle > cycle) return false;

    iss_insn_t *insn = this->iss.exec.get_insn(entry.entry);
    if (offset != 0)
    {
        insn = this->get_stagger_insn(entry, insn, offset, stagger_mask);
    }

    if (!this->check_operands(insn, entry)) return false;

    int64_t done = cycle + entry.latency;

    bool is_mem = entry.kind == SNITCH_FPSS_LOAD || entry.kind == SNITCH_FPSS_STORE;
    SnitchFpuOp &op = this->current_op;
    op = {};
    op.group = entry.group;
    op.due = done;
    op.reg = -1;
    op.sc_slot = -1;
    op.ssr = -1;
    op.entry = last ? entry.entry : NULL;
    op.to_int = entry.kind == SNITCH_FPSS_TO_INT;
    op.to_f2i = entry.to_f2i;

    this->issue_id++;
    this->current_addr = entry.int_value;
    this->current_entry = last ? entry.entry : NULL;
    this->current_caq_release = entry.caq_pending;
    entry.caq_pending = false;

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Issuing instruction (pc: 0x%lx, offset: %d, last: %d)\n",
        insn->addr, offset, last);
    this->pc_signal.set_and_release(insn->addr);

    if (unlikely(this->sc_mask != 0))
    {
        this->sc_pop_sources(insn, entry);
    }

#ifdef VP_TRACE_ACTIVE
    // The instruction trace shows the operands at issue. The last execution
    // of an instruction is dumped by the core when it is terminated, the
    // others (FREP repetitions) right away.
    bool trace_active = this->iss.trace.insn_trace.get_active();
    bool trace_in_entry = last && entry.entry->trace != NULL;
    if (trace_active)
    {
        if (trace_in_entry)
        {
            iss_trace_save_args(&this->iss, insn, false, entry.entry->trace);
        }
        else
        {
            this->iss.trace.insn_trace_start(insn, insn->addr);
        }
    }
#endif

    // The integer registers the handler accesses are the real ones
    this->iss.arch.in_fp_ss = true;
    if (entry.kind == SNITCH_FPSS_FROM_INT)
    {
        // Execute with the integer operand captured at offload, or the one of
        // the I2F queue
        iss_reg_t value = entry.int_value;
        if (this->iss.arch.copift_enabled)
        {
            value = this->iss.arch.i2f.front().value;
            this->iss.arch.i2f.pop_front();
        }
        uint64_t *regs = this->iss.regfile.dbt_regs();
        uint64_t saved = regs[entry.int_reg];
        regs[entry.int_reg] = value;
        entry.handler(&this->iss, insn, insn->addr);
        regs[entry.int_reg] = saved;
    }
    else if (entry.to_f2i)
    {
        // The integer result goes to F2I, after the offload response cut
        int rd = insn->out_regs[0];
        uint64_t *regs = this->iss.regfile.dbt_regs();
        uint64_t saved = regs[rd];
        entry.handler(&this->iss, insn, insn->addr);
        // Ready when it goes out of the FPU
        this->iss.arch.f2i.push_back({(iss_reg_t)regs[rd], INT64_MAX});
        regs[rd] = saved;
    }
    else
    {
        entry.handler(&this->iss, insn, insn->addr);
    }
    this->iss.arch.in_fp_ss = false;

#ifdef VP_TRACE_ACTIVE
    if (trace_active && !trace_in_entry)
    {
        this->iss.trace.insn_trace_dump(insn, insn->addr);
    }
#endif

    // The result is there when it goes out of the FPU. The loads and stores
    // are terminated by the FP LSU.
    if (!is_mem)
    {
        bool ssr_enabled = this->iss.arch.ssr.is_enabled();
        for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
        {
            iss_decoder_arg_t *darg = &insn->decoder_item->u.insn.args[i];
            if (darg->type == ISS_DECODER_ARG_TYPE_OUT_REG && (darg->flags & ISS_DECODER_ARG_FLAG_FREG))
            {
                int reg = insn->args[i].u.reg.index;
                int lid = reg - ISS_NB_REGS;
                if (ssr_enabled && this->is_ssr_mapped(lid, false))
                {
                    continue;
                }
                op.reg = lid;
                if (this->is_chained(lid))
                {
                    op.sc_slot = this->sc_slot_id++;
                    this->sc_fifo[lid].push_back({this->iss.regfile.Regfile::get_freg(reg),
                        INT64_MAX, op.sc_slot});
                }
                else
                {
                    this->fp_ready[lid] = INT64_MAX;
                }
            }
        }
        this->fpu_ops.push_back(op);
    }

    return true;
}

void SnitchFpSs::lsu_send(SnitchFpLsuReq *req)
{
    vp::IoReqStatus status = this->lsu_itf.req(&req->req);

    if (status == vp::IO_REQ_DONE)
    {
        req->timestamp = this->iss.clock.get_cycles() + req->req.get_latency();
        this->lsu_sync_reqs.push_back(req);
        this->fsm_event.enable();
        if (req->req.get_opcode() == vp::IoReqOpcode::READ)
        {
            SnitchFpSsChainSlot *slot = this->sc_find_slot(req->reg - ISS_NB_REGS, req->sc_slot);
            if (slot != NULL)
            {
                slot->ready = req->timestamp + CONFIG_GVSOC_ISS_SNITCH_RESULT_LATENCY;
            }
            else
            {
                this->fp_ready[req->reg - ISS_NB_REGS] = req->timestamp +
                    CONFIG_GVSOC_ISS_SNITCH_RESULT_LATENCY;
            }
        }
    }
    else if (status == vp::IO_REQ_DENIED)
    {
        this->lsu_denied = req;
    }
}

void SnitchFpSs::load(iss_insn_t *insn, iss_addr_t addr, int size, int reg)
{
    SnitchFpLsuReq *req = this->lsu_free;
    this->lsu_free = req->next;

    this->trace.msg(vp::Trace::LEVEL_TRACE, "FP load (addr: 0x%lx, size: %d, reg: %d)\n",
        addr, size, reg);

    req->reg = reg;
    req->entry = this->current_entry;
    req->caq_addr = this->current_addr & ~(iss_addr_t)7;
    req->caq_release = this->current_caq_release;
    req->data = 0;

    vp::IoReq *io_req = &req->req;
    io_req->prepare();
    io_req->set_addr(addr);
    io_req->set_size(size);
    io_req->set_opcode(vp::IoReqOpcode::READ);
    io_req->set_data((uint8_t *)&req->data);
    io_req->set_resp_status(vp::IO_RESP_OK);

    // Pending until the data is back. A chained register gets its slot now,
    // in program order, filled when the data is back.
    int lid = reg - ISS_NB_REGS;
    req->sc_slot = -1;
    if (this->is_chained(lid))
    {
        req->sc_slot = this->sc_slot_id++;
        this->sc_fifo[lid].push_back({0, INT64_MAX, req->sc_slot});
    }
    else
    {
        this->fp_ready[lid] = INT64_MAX;
    }

    this->lsu_send(req);
}

void SnitchFpSs::store(iss_insn_t *insn, iss_addr_t addr, int size, int reg)
{
    SnitchFpLsuReq *req = this->lsu_free;
    this->lsu_free = req->next;

    req->reg = reg;
    req->entry = this->current_entry;
    req->caq_addr = this->current_addr & ~(iss_addr_t)7;
    req->caq_release = this->current_caq_release;
    req->sc_slot = -1;
    req->data = this->iss.regfile.get_freg(reg);

    this->trace.msg(vp::Trace::LEVEL_TRACE, "FP store (addr: 0x%lx, size: %d, value: 0x%lx)\n",
        addr, size, req->data);

    vp::IoReq *io_req = &req->req;
    io_req->prepare();
    io_req->set_addr(addr);
    io_req->set_size(size);
    io_req->set_opcode(vp::IoReqOpcode::WRITE);
    io_req->set_data((uint8_t *)&req->data);
    io_req->set_resp_status(vp::IO_RESP_OK);

    this->lsu_send(req);
}

void SnitchFpSs::lsu_end(SnitchFpLsuReq *req)
{
    vp::IoReq *io_req = &req->req;

    if (io_req->get_resp_status() == vp::IO_RESP_INVALID)
    {
        this->trace.force_warning("Invalid FP access (addr: 0x%lx, size: %ld, is_write: %d)\n",
            io_req->get_addr(), io_req->get_size(), io_req->get_opcode() != vp::IoReqOpcode::READ);
    }

    if (io_req->get_opcode() == vp::IoReqOpcode::READ)
    {
        int lid = req->reg - ISS_NB_REGS;
        int64_t ready = this->iss.clock.get_cycles() + CONFIG_GVSOC_ISS_SNITCH_RESULT_LATENCY;
        SnitchFpSsChainSlot *slot = this->sc_find_slot(req->reg - ISS_NB_REGS, req->sc_slot);
        if (slot != NULL)
        {
            // Into the slot of the chained register, read in order
            slot->value = req->data;
            if (slot->ready == INT64_MAX || slot->ready < ready)
            {
                slot->ready = ready;
            }
        }
        else
        {
            // Straight to the register file, an SSR mapping does not apply to
            // the FP LSU
            this->iss.regfile.Regfile::set_freg(req->reg, req->data);
            if (this->fp_ready[lid] == INT64_MAX || this->fp_ready[lid] < ready)
            {
                this->fp_ready[lid] = ready;
            }
        }
    }

    if (req->caq_release)
    {
        this->caq_remove(req->caq_addr);
    }

    if (req->entry)
    {
        this->nb_inflight--;
        this->iss.exec.insn_terminate(req->entry);
    }

    req->next = this->lsu_free;
    this->lsu_free = req;
}

void SnitchFpSs::lsu_retry(vp::Block *__this, vp::IoRetryChannel)
{
    SnitchFpSs *_this = (SnitchFpSs *)__this;
    SnitchFpLsuReq *req = _this->lsu_denied;

    if (req == NULL) return;

    // Re-issued synchronously, the accept window of the arbiters is only
    // open during this call
    _this->lsu_denied = NULL;
    _this->lsu_send(req);
}

vp::IoRespAck SnitchFpSs::lsu_response(vp::Block *__this, vp::IoReq *req)
{
    SnitchFpSs *_this = (SnitchFpSs *)__this;
    _this->lsu_end((SnitchFpLsuReq *)req);
    return vp::IO_RESP_ACCEPTED;
}

bool SnitchFpSs::is_ssr_mapped(int lid, bool is_load_dest)
{
    return lid < CONFIG_GVSOC_ISS_SNITCH_NB_SSRS && !is_load_dest &&
        this->iss.arch.ssr.is_enabled();
}

void SnitchFpSs::sc_pop_sources(iss_insn_t *insn, SnitchFpSsEntry &entry)
{
    // Each chained source gives its oldest value to the register file, where
    // the instruction reads it, once even if it is read by several operands
    uint32_t popped = 0;
    for (int i = 0; i < insn->decoder_item->u.insn.nb_args; i++)
    {
        iss_decoder_arg_t *darg = &insn->decoder_item->u.insn.args[i];
        if (!(darg->flags & ISS_DECODER_ARG_FLAG_FREG)) continue;
        if (darg->type != ISS_DECODER_ARG_TYPE_IN_REG) continue;

        int reg = insn->args[i].u.reg.index;
        int lid = reg - ISS_NB_REGS;
        if (!this->is_chained(lid) || this->is_ssr_mapped(lid, false)) continue;
        if ((popped >> lid) & 1) continue;
        popped |= 1 << lid;

        SnitchFpSsChainSlot &slot = this->sc_fifo[lid].front();
        this->iss.regfile.Regfile::set_freg(reg, slot.value);
        this->sc_fifo[lid].pop_front();
    }
}

SnitchFpSsChainSlot *SnitchFpSs::sc_find_slot(int lid, int64_t id)
{
    if (id < 0) return NULL;
    for (SnitchFpSsChainSlot &slot: this->sc_fifo[lid])
    {
        if (slot.id == id) return &slot;
    }
    return NULL;
}

void SnitchFpSs::sc_set_mask(uint32_t mask)
{
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Scalar chaining mask (mask: 0x%x)\n", mask);

    for (int lid = 0; lid < 32; lid++)
    {
        bool was = this->is_chained(lid), now = (mask >> lid) & 1;
        if (was && !now && !this->sc_fifo[lid].empty())
        {
            // The values not read yet are written back in order, the
            // register keeps the last one
            SnitchFpSsChainSlot &last = this->sc_fifo[lid].back();
            this->iss.regfile.Regfile::set_freg(ISS_NB_REGS + lid, last.value);
            this->fp_ready[lid] = last.ready;
        }
        if (was != now)
        {
            this->sc_fifo[lid].clear();
        }
    }
    this->sc_mask = mask;
}
