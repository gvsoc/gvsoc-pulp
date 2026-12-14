// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <cpu/iss_v2/include/iss.hpp>

Cva6Frontend::Cva6Frontend(Iss &iss)
: PrefetchSingleLine(iss), iss(iss),
  bht(CONFIG_GVSOC_CVA6_BHT_ENTRIES), btb(CONFIG_GVSOC_CVA6_BTB_ENTRIES),
  ras(CONFIG_GVSOC_CVA6_RAS_DEPTH), dispatch_cycles(CONFIG_GVSOC_CVA6_QUEUE_DEPTH),
  cf_pop_cycles(CONFIG_GVSOC_CVA6_QUEUE_CF_DEPTH)
{
    this->iss.traces.new_trace("frontend", &this->trace, vp::DEBUG);

    // The frontend takes a fetch word as it comes: a compressed instruction ending a line does
    // not fetch the next one (the I$ only gets it if the stream goes on)
    this->tail_compressed_complete = true;

    this->queue_depth = CONFIG_GVSOC_CVA6_QUEUE_DEPTH;
    this->queue_cf_depth = CONFIG_GVSOC_CVA6_QUEUE_CF_DEPTH;
    this->queue_restart = CONFIG_GVSOC_CVA6_QUEUE_RESTART;
    this->queue_cf_restart = CONFIG_GVSOC_CVA6_QUEUE_CF_RESTART;
    this->mispredict_penalty = CONFIG_GVSOC_CVA6_MISPREDICT_PENALTY;
    this->wrong_path_kill = CONFIG_GVSOC_CVA6_WRONG_PATH_KILL;
    this->wrong_path_restart = CONFIG_GVSOC_CVA6_WRONG_PATH_RESTART;

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    this->iss.new_master_port("fetch_probe", &this->probe_itf, (vp::Block *)this);
    this->iss.new_master_port("fetch_fill", &this->fill_itf, (vp::Block *)this);
#endif
}

void Cva6Frontend::predictors_flush()
{
    for (BhtEntry &entry : this->bht)
    {
        entry.valid = false;
        entry.counter = 2;
    }
    for (BtbEntry &entry : this->btb)
    {
        entry.valid = false;
    }
    for (RasEntry &entry : this->ras)
    {
        entry.valid = false;
    }
}

void Cva6Frontend::reset(bool active)
{
    PrefetchSingleLine::reset(active);
    // The fetch latency (an I$ miss) delays the fetch timeline below instead of stalling
    // the core
    this->latency_in_timeline = true;

    if (active)
    {
        this->predictors_flush();
        for (BhtEntry &entry : this->bht)
        {
            entry.counter = 0;
        }

        this->word_addr = -1;
        this->word_cycle = 0;
        this->redirect = false;
        this->expected_pc = -1;
        this->pending = false;
        this->nb_dispatched = 0;
        this->nb_cf_dispatched = 0;
        this->last_dispatch = 0;
        this->last_cf_cycle = 0;
        this->nb_branches = 0;
        this->nb_mispredicts = 0;
        this->nb_wrong_path_misses = 0;
    }
}

bool Cva6Frontend::fetch(iss_reg_t pc)
{
    if (!PrefetchSingleLine::fetch(pc))
    {
        return false;
    }

    // The same instruction is asked for again as long as it is not dispatched (scoreboard
    // stall, data access retried), its fetch is computed once
    if (!this->pending || this->pending_pc != pc)
    {
        this->fetch_compute(pc);
    }

    int64_t cycles = this->iss.clock.get_cycles();
    if (this->pending_cycle > cycles)
    {
        // Not fetched yet: this cycle is lost, and the remaining ones are skipped
        this->iss.exec.stall_cycles_inc(this->pending_cycle - cycles - 1);
        return false;
    }

    return true;
}

void Cva6Frontend::fetch_compute(iss_reg_t pc)
{
    int64_t cycles = this->iss.clock.get_cycles();
    iss_insn_t *insn = this->iss.insn_cache.get_insn(pc);
    iss_opcode_t opcode = insn->opcode;
    int size = (opcode & 3) == 3 ? 4 : 2;

    if (pc != this->expected_pc)
    {
        // Trap, interrupt, xret or any redirect the frontend did not predict nor was told
        // about: taken at commit on CVA6, fetch restarts after the flush
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Unpredicted redirect (pc: 0x%lx, expected: "
            "0x%lx)\n", pc, this->expected_pc);
        this->redirect = true;
        this->redirect_cycle = cycles + CONFIG_GVSOC_CVA6_REDIRECT_PENALTY;
#if defined(CONFIG_GVSOC_ISS_USER_MODE) || defined(CONFIG_GVSOC_ISS_SUPERVISOR_MODE)
        // A trap or an xret also flushes the predictors of a core with S or U mode, against
        // speculative fetches from M-mode (controller.sv, flush_bp). Not the first fetch, which
        // finds the predictors as reset.
        if (this->expected_pc != (iss_reg_t)-1)
        {
            this->predictors_flush();
        }
#endif
    }

    // Prediction, done when the word is fetched (frontend.sv)
    bool is_call;
    CfType cf = this->classify(opcode, size, is_call);
    bool bp_valid = false;
    iss_reg_t target = pc + size;

    switch (cf)
    {
        case CF_BRANCH:
        {
            BhtEntry &entry = this->bht[this->bht_index(pc)];
            int64_t imm = this->cf_imm(opcode, size);
            // A counter never written falls back to the static prediction: backward taken
            bp_valid = entry.valid ? entry.counter >= 2 : imm < 0;
            if (bp_valid)
            {
                target = pc + imm;
            }
            break;
        }

        case CF_JUMP:
            bp_valid = true;
            target = pc + this->cf_imm(opcode, size);
            break;

        case CF_RETURN:
            if (this->ras[0].valid)
            {
                bp_valid = true;
                target = this->ras_pop().ra;
            }
            break;

        case CF_JALR:
        {
            BtbEntry &entry = this->btb[this->btb_index(pc)];
            if (entry.valid)
            {
                bp_valid = true;
                target = entry.target;
            }
            break;
        }

        default:
            break;
    }

    if (is_call)
    {
        this->ras_push(pc + size);
    }

    // When the words of the instruction are fetched: one word per cycle, from where the
    // stream (re)started, within the room the instruction queue leaves
    iss_reg_t first_word = pc & ~(iss_reg_t)3;
    iss_reg_t last_word = (pc + size - 1) & ~(iss_reg_t)3;
    int64_t bound = this->queue_bound();
    int64_t cycle;

    if (this->redirect)
    {
        this->redirect = false;
        cycle = this->queue_cf_bound(std::max(this->redirect_cycle, bound), bp_valid);
    }
    else if (first_word == this->word_addr)
    {
        cycle = this->word_cycle;
    }
    else
    {
        cycle = this->queue_cf_bound(std::max(this->word_cycle + 1, bound), bp_valid);
    }

    if (last_word != first_word)
    {
        cycle = this->queue_cf_bound(std::max(cycle + 1, bound), bp_valid);
    }

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // A fetch missing the ITLB waits for the page-table walk
    cycle += this->walk_pending;
    this->walk_pending = 0;
#endif

    // A word of a line being refilled (I$ miss) is fetched once the line is there, and the
    // stream goes on from there
    cycle = std::max(cycle, this->refill_ready);

    this->word_addr = last_word;
    this->word_cycle = cycle;

    this->pending = true;
    this->pending_pc = pc;
    this->pending_size = size;
    this->pending_cycle = cycle;
    this->pending_cf = cf;
    this->pending_bp_valid = bp_valid;
    this->pending_target = target;

    // The frontend goes on along the predicted path. A predicted taken control flow kills
    // the fetch of the next word, the target is fetched one cycle later.
    this->expected_pc = target;
    if (bp_valid)
    {
        this->redirect = true;
        this->redirect_cycle = cycle + 2;

        // The I$ is then comparing the tags of the next word, asked for the cycle before: if
        // it starts a line which misses, the kill of the miss leaves the I$ a cycle without
        // taking a request (cva6_icache.sv, READ), and the miss is not refilled
        iss_reg_t next_word = last_word + 4;
        if ((next_word & (CONFIG_GVSOC_CVA6_FETCH_LINE_SIZE - 1)) == 0)
        {
            uint16_t half;
            int64_t latency;
            int status = this->probe_half(next_word, half, latency);
            this->trace.msg(vp::Trace::LEVEL_TRACE, "Next word probe (addr: 0x%lx, status: %d)\n",
                next_word, status);
            if (status == 0)
            {
                this->redirect_cycle++;
            }
        }
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Fetch (pc: 0x%lx, cycle: %ld, cf: %d, "
        "predicted: %d, target: 0x%lx)\n", pc, cycle, cf, bp_valid, target);
}

void Cva6Frontend::retire(iss_insn_t *insn)
{
    if (!this->pending)
    {
        return;
    }
    this->pending = false;

    int64_t cycles = this->iss.clock.get_cycles();
    iss_reg_t pc = this->pending_pc;
    iss_reg_t next_pc = this->iss.exec.current_insn;

    this->dispatch_cycles[this->nb_dispatched++ % this->queue_depth] = cycles;
    if (this->pending_bp_valid)
    {
        // It left the queue for decode when the instruction before it issued, or when it
        // came, if later
        this->cf_pop_cycles[this->nb_cf_dispatched++ % this->queue_cf_depth] =
            std::max(this->last_dispatch, this->pending_cycle - 1);
        this->last_cf_cycle = this->pending_cycle;
    }
    this->last_dispatch = cycles;

    if (this->pending_cf == CF_NONE)
    {
        return;
    }

    // Resolution in the branch unit (branch_unit.sv): a conditional branch by its direction,
    // a jalr by its target, and a jalr nothing predicted is always a mispredict, even if it
    // jumps to the next instruction
    bool mispredict = next_pc != this->pending_target ||
        ((this->pending_cf == CF_JALR || this->pending_cf == CF_RETURN) && !this->pending_bp_valid);

    if (this->pending_cf == CF_BRANCH)
    {
        this->nb_branches++;
        bool taken = this->iss.timing.branch_taken;
        mispredict = taken != this->pending_bp_valid;
        BhtEntry &entry = this->bht[this->bht_index(pc)];
        entry.valid = true;
        if (taken && entry.counter < 3)
        {
            entry.counter++;
        }
        else if (!taken && entry.counter > 0)
        {
            entry.counter--;
        }
    }
    else if (this->pending_cf == CF_JALR && mispredict)
    {
        // Only mispredicted jalr update the BTB, returns never do
        BtbEntry &entry = this->btb[this->btb_index(pc)];
        entry.valid = true;
        entry.target = next_pc;
    }

    if (mispredict)
    {
        this->nb_mispredicts++;
        this->expected_pc = next_pc;
        this->redirect = true;
        this->redirect_cycle = cycles + this->mispredict_penalty;
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Mispredict (pc: 0x%lx, predicted: 0x%lx, "
            "actual: 0x%lx)\n", pc, this->pending_target, next_pc);

        // The frontend went on along the predicted path until the branch unit resolved
        // the control flow: from the target fetched 2 cycles after a predicted taken one,
        // else from the next instruction
        int64_t free_cycle;
        if (this->pending_bp_valid)
        {
            free_cycle = this->wrong_path_fetch(this->pending_target,
                this->pending_target & ~(iss_reg_t)3, this->pending_cycle + 2,
                cycles + this->wrong_path_kill);
        }
        else
        {
            free_cycle = this->wrong_path_fetch(pc + this->pending_size,
                (pc + this->pending_size - 1) & ~(iss_reg_t)3, this->pending_cycle,
                cycles + this->wrong_path_kill);
        }
        if (free_cycle >= 0)
        {
            this->redirect_cycle = std::max(this->redirect_cycle,
                free_cycle + this->wrong_path_restart);
        }
    }
}

int Cva6Frontend::probe_half(iss_reg_t pc, uint16_t &half, int64_t &latency)
{
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (!this->probe_itf.is_bound())
    {
        return -1;
    }

    iss_addr_t phys_addr;
    if (this->iss.mmu.insn_virt_to_phys_probe(pc, phys_addr))
    {
        return -1;
    }

    vp::IoReq *req = &this->probe_req;
    req->prepare();
    req->is_first = true;
    req->is_last = true;
    req->burst_id = -1;
    req->set_addr(phys_addr);
    req->set_size(2);
    req->set_is_write(false);
    req->set_data((uint8_t *)&half);
    if (this->probe_itf.req(req) != vp::IO_REQ_DONE)
    {
        return -1;
    }
    latency = req->get_latency();
    return req->get_resp_status() == vp::IO_RESP_OK ? 1 : 0;
#else
    return -1;
#endif
}

void Cva6Frontend::fill_line(iss_reg_t pc)
{
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    iss_addr_t phys_addr;
    if (!this->fill_itf.is_bound() || this->iss.mmu.insn_virt_to_phys_probe(pc, phys_addr))
    {
        return;
    }
    vp::IoReq *req = &this->fill_req;
    req->prepare();
    req->is_first = true;
    req->is_last = true;
    req->burst_id = -1;
    req->set_addr(phys_addr);
    req->set_size(2);
    req->set_is_write(false);
    req->set_data(NULL);
    this->fill_itf.req(req);
#endif
}

int64_t Cva6Frontend::wrong_path_fetch(iss_reg_t pc, iss_reg_t word, int64_t cycle,
    int64_t kill_cycle)
{
    int nb_taken = 0;

    // At most what the instruction queue holds: the back end issues nothing younger than
    // an unresolved control flow
    for (int i = 0; i < this->queue_depth; i++)
    {
        iss_opcode_t opcode = 0;
        int size = 2;

        // The 1 or 2 halves of the instruction, each in the word fetched one cycle after
        // the previous word
        for (int j = 0; j < size / 2; j++)
        {
            iss_reg_t addr = pc + j * 2;
            if ((addr & ~(iss_reg_t)3) != word)
            {
                word = addr & ~(iss_reg_t)3;
                cycle++;
            }
            if (cycle >= kill_cycle)
            {
                return -1;
            }

            uint16_t half;
            int64_t latency;
            int status = this->probe_half(addr, half, latency);
            if (status < 0)
            {
                return -1;
            }
            if (status == 0)
            {
                if (cycle + latency >= kill_cycle)
                {
                    this->nb_wrong_path_misses++;
                    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Wrong-path I$ miss killed (pc: "
                        "0x%lx, cycle: %ld, refill: %ld)\n", addr, cycle, latency);
                    // An I$ leaving the killed miss outstanding is free at once, else it
                    // waits for its refill
                    return CONFIG_GVSOC_CVA6_ICACHE_OUTSTANDING_KILL ? -1 : cycle + latency;
                }

                // The refill returns before the redirect: the line is there and fetch goes on
                this->trace.msg(vp::Trace::LEVEL_DEBUG, "Wrong-path I$ refill (pc: 0x%lx, "
                    "cycle: %ld, refill: %ld)\n", addr, cycle, latency);
                this->fill_line(addr);
                cycle += latency;
                int64_t hit_latency;
                if (this->probe_half(addr, half, hit_latency) != 1)
                {
                    return -1;
                }
            }
            else
            {
                cycle += latency;
            }
            opcode |= (iss_opcode_t)half << (j * 16);
            if (j == 0 && (half & 3) == 3)
            {
                size = 4;
            }
        }

        bool is_call;
        CfType cf = this->classify(opcode, size, is_call);
        bool bp_valid = false;
        iss_reg_t target = pc + size;

        switch (cf)
        {
            case CF_BRANCH:
            {
                BhtEntry &entry = this->bht[this->bht_index(pc)];
                int64_t imm = this->cf_imm(opcode, size);
                bp_valid = entry.valid ? entry.counter >= 2 : imm < 0;
                if (bp_valid)
                {
                    target = pc + imm;
                }
                break;
            }

            case CF_JUMP:
                bp_valid = true;
                target = pc + this->cf_imm(opcode, size);
                break;

            case CF_RETURN:
                if (this->ras[0].valid)
                {
                    bp_valid = true;
                    target = this->ras_pop().ra;
                    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Wrong-path RAS pop (pc: 0x%lx, "
                        "ra: 0x%lx)\n", pc, target);
                }
                break;

            case CF_JALR:
            {
                BtbEntry &entry = this->btb[this->btb_index(pc)];
                if (entry.valid)
                {
                    bp_valid = true;
                    target = entry.target;
                }
                break;
            }

            default:
                break;
        }

        if (is_call)
        {
            this->ras_push(pc + size);
        }

        pc = target;
        if (bp_valid)
        {
            // The address FIFO holds a limited number of predicted control flows
            if (++nb_taken > this->queue_cf_depth)
            {
                return -1;
            }
            word = target & ~(iss_reg_t)3;
            cycle += 2;
        }
    }

    return -1;
}

int64_t Cva6Frontend::queue_bound()
{
    // The instruction being fetched is the next one to be dispatched: the queue has room for
    // it once the one queue_depth instructions earlier is dispatched, fetch then restarts,
    // which takes queue_restart cycles.
    int64_t bound = 0;
    if (this->nb_dispatched >= (uint64_t)this->queue_depth)
    {
        bound = this->dispatch_cycles[this->nb_dispatched % this->queue_depth] +
            this->queue_restart;
    }
    return bound;
}

int64_t Cva6Frontend::queue_cf_bound(int64_t cycle, bool is_cf)
{
    // A queue holding queue_cf_depth predicted control flows is not ready (instr_queue.sv,
    // ready_o): no word is asked for while it is so (4 cycles before it would be ready to
    // issue: request, response, queue, decode), and a word coming meanwhile (2 cycles before)
    // with a predicted control flow overflows its address FIFO (replay_o). Either is fetched
    // again once the oldest of them left for decode (queue_cf_restart).
    // The queue holds them from the cycle the last one came in (2 cycles before it was
    // ready to issue) to the cycle the oldest left.
    if (this->nb_cf_dispatched < (uint64_t)this->queue_cf_depth)
    {
        return cycle;
    }
    int64_t pop = this->cf_pop_cycles[this->nb_cf_dispatched % this->queue_cf_depth];
    int64_t full_from = this->last_cf_cycle - 2 + 1;
    bool full_at_request = cycle - 4 >= full_from && cycle - 4 <= pop;
    bool full_at_push = is_cf && cycle - 2 >= full_from && cycle - 2 <= pop;
    if (full_at_request || full_at_push)
    {
        return std::max(cycle, pop + this->queue_cf_restart);
    }
    return cycle;
}

void Cva6Frontend::ras_push(iss_reg_t ra)
{
    for (int i = this->ras.size() - 1; i > 0; i--)
    {
        this->ras[i] = this->ras[i - 1];
    }
    this->ras[0] = { true, ra };
}

Cva6Frontend::RasEntry Cva6Frontend::ras_pop()
{
    RasEntry top = this->ras[0];
    for (int i = 0; i < (int)this->ras.size() - 1; i++)
    {
        this->ras[i] = this->ras[i + 1];
    }
    this->ras[this->ras.size() - 1].valid = false;
    return top;
}

Cva6Frontend::CfType Cva6Frontend::classify(iss_opcode_t opcode, int size, bool &is_call)
{
    is_call = false;

    if (size == 4)
    {
        int rd = (opcode >> 7) & 0x1f;
        int rs1 = (opcode >> 15) & 0x1f;
        bool rd_link = rd == 1 || rd == 5;

        switch (opcode & 0x7f)
        {
            case 0x63:
                return CF_BRANCH;
            case 0x6f:
                is_call = rd_link;
                return CF_JUMP;
            case 0x67:
                is_call = rd_link;
                return (rs1 == 1 || rs1 == 5) && rs1 != rd ? CF_RETURN : CF_JALR;
            default:
                return CF_NONE;
        }
    }

    int funct3 = (opcode >> 13) & 0x7;
    switch (opcode & 0x3)
    {
        case 0x1:
            // c.j, c.beqz, c.bnez (c.jal is RV32 only)
            if (funct3 == 0x5) return CF_JUMP;
            if (funct3 == 0x6 || funct3 == 0x7) return CF_BRANCH;
            return CF_NONE;
        case 0x2:
        {
            // c.jr and c.jalr
            int rs1 = (opcode >> 7) & 0x1f;
            if (funct3 != 0x4 || ((opcode >> 2) & 0x1f) != 0 || rs1 == 0) return CF_NONE;
            if ((opcode >> 12) & 1)
            {
                is_call = true;
                return CF_JALR;
            }
            return rs1 == 1 || rs1 == 5 ? CF_RETURN : CF_JALR;
        }
        default:
            return CF_NONE;
    }
}

int64_t Cva6Frontend::cf_imm(iss_opcode_t opcode, int size)
{
    auto bit = [opcode](int pos) -> uint64_t { return (opcode >> pos) & 1; };
    auto bits = [opcode](int hi, int lo) -> uint64_t {
        return (opcode >> lo) & ((1ULL << (hi - lo + 1)) - 1); };
    auto sext = [](uint64_t value, int width) -> int64_t {
        return (int64_t)(value << (64 - width)) >> (64 - width); };

    if (size == 4)
    {
        if ((opcode & 0x7f) == 0x6f)
        {
            return sext((bit(31) << 20) | (bits(19, 12) << 12) | (bit(20) << 11) |
                (bits(30, 21) << 1), 21);
        }
        return sext((bit(31) << 12) | (bit(7) << 11) | (bits(30, 25) << 5) |
            (bits(11, 8) << 1), 13);
    }

    if (bit(14))
    {
        // c.beqz, c.bnez
        return sext((bit(12) << 8) | (bits(6, 5) << 6) | (bit(2) << 5) | (bits(11, 10) << 3) |
            (bits(4, 3) << 1), 9);
    }
    // c.j
    return sext((bit(12) << 11) | (bit(8) << 10) | (bits(10, 9) << 8) | (bit(6) << 7) |
        (bit(7) << 6) | (bit(2) << 5) | (bit(11) << 4) | (bits(5, 3) << 1), 12);
}
