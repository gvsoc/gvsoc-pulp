// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Marco Paci (marco.paci@chips.it)

#pragma once

#include <cpu/iss_v2/include/cores/cv32e40p/regfile.hpp>
#include <cpu/iss_v2/include/cores/cv32e40p/cosim_model.hpp>

inline void Cv32e40pRegfile::set_reg(int reg, uint64_t value)
{
    if (reg == 0)
    {
        return;
    }
    this->Regfile::set_reg(reg, value);
    if (this->iss.exec.cosim->enabled())
    {
        // FP loads complete through here with the unified index.
        if (this->is_freg(reg))
        {
            this->iss.exec.cosim->fpr(this->get_reg_lid(reg), (uint32_t)value);
        }
        else
        {
            this->iss.exec.cosim->gpr(reg, (uint32_t)value);
        }
    }
}

inline void Cv32e40pRegfile::set_freg(int reg, uint64_t value)
{
    // reg is 32 + rd, or rd with Zfinx, where the F instructions write the
    // integer registers. set_reg records both.
    this->set_reg(reg, value);
}

inline bool Cv32e40pRegfile::apu_stall(iss_insn_t *insn, int64_t now)
{
    int lat = (insn->flags & CV32E40P_INSN_APU_MASK) >> CV32E40P_INSN_APU_SHIFT;

    // An operand still in flight (read_dep), or a destination for another
    // unit (write_dep, ignored by the FPU operations)
    uint64_t regs = insn->sb_in_reg_mask | (lat == 0 ? insn->sb_out_reg_mask : 0);
    for (int i = 0; i < APU_SLOTS; i++)
    {
        if ((regs & this->apu_rd_mask[i]) && now < this->apu_rd_ready[i])
        {
            return true;
        }
    }

    // A single-cycle or multi-cycle operation waits until the dispatcher is
    // idle, a lat 2 one only after a multi-cycle one (stall_type)
    if ((lat == 1 || lat == 3) && now < this->apu_idle)
    {
        return true;
    }
    if (lat == 2 && now < this->apu_multi_idle)
    {
        return true;
    }

    if ((insn->flags & CV32E40P_INSN_CSR) && now < this->apu_csr_ready)
    {
        return true;
    }

    // The multi-cycle result takes the ALU write port: an instruction
    // writing on it waits one cycle in EX (wb_contention)
    if (now == this->apu_wb_cycle && lat == 0 && insn->sb_out_reg_mask != 0 &&
        !(insn->flags & CV32E40P_INSN_LOAD))
    {
        this->apu_wb_cycle = -1;
        return true;
    }

    return false;
}

inline void Cv32e40pRegfile::apu_dispatch(iss_insn_t *insn, int64_t now)
{
    int lat = (insn->flags & CV32E40P_INSN_APU_MASK) >> CV32E40P_INSN_APU_SHIFT;

    // A single-cycle result is forwarded from EX: no wait
    if (lat < 2)
    {
        return;
    }

    // In EX at now + 1. The result comes back after one cycle, or after
    // the cycles of the multi-cycle operation, and the dispatcher stays
    // active until then.
    int cycles = 1;
    if (lat == 3)
    {
        cycles = CV32E40P_DIVSQRT_CYCLES;
#if CONFIG_GVSOC_ISS_CV32E40P_FPU_ADDMUL_LAT >= 2
        if (!insn->desc->tags[ISA_TAG_FDIV_ID])
        {
            cycles = CONFIG_GVSOC_ISS_CV32E40P_FPU_ADDMUL_LAT;
        }
#endif
    }
    int64_t ret = now + 1 + cycles;

    this->apu_rd_mask[this->apu_slot] = insn->sb_out_reg_mask;
    this->apu_rd_ready[this->apu_slot] = ret;
    this->apu_slot = (this->apu_slot + 1) % APU_SLOTS;

    this->apu_idle = ret;
    this->apu_csr_ready = ret + 1;
    if (lat == 3)
    {
        this->apu_multi_idle = ret;
        this->apu_wb_cycle = ret - 1;
    }
}

// csr_status of cv32e40p_decoder.sv: the CSR instructions the controller
// follows with a pipeline flush (FLUSH_EX), 4 cycles in all
static inline bool cv32e40p_csr_status(iss_insn_t *insn)
{
    uint32_t addr = (insn->opcode >> 20) & 0xFFF;
    uint32_t funct3 = (insn->opcode >> 12) & 0x3;
    uint32_t rs1 = (insn->opcode >> 15) & 0x1F;
    bool write = funct3 == 1 || rs1 != 0;
    switch (addr)
    {
        case 0x300: case 0x305: case 0x341: case 0x342:   // mstatus, mtvec, mepc, mcause
        case 0x320:                                        // mcountinhibit
        case 0xB00: case 0xB02: case 0xB80: case 0xB82:   // mcycle, minstret and upper halves
            return true;
        case 0x002: case 0x003:                            // frm, fcsr
            return write;
    }
    return (addr >= 0xB03 && addr <= 0xB1F) || (addr >= 0xB83 && addr <= 0xB9F) ||
        (addr >= 0x323 && addr <= 0x33F);                  // mhpmcounter, mhpmevent
}

inline bool Cv32e40pRegfile::scoreboard_insn_check(iss_insn_t *insn)
{
    if (this->Regfile::scoreboard_insn_check(insn))
    {
        return true;
    }
    int64_t now = this->iss.clock.get_cycles();
    // The instruction after an access leaves EX only with the response
    // (wb_ready_i, cv32e40p_ex_stage.sv). A second access sends its request
    // meanwhile (PULP_OBI 0, cv32e40p_load_store_unit.sv), the LSU keeping
    // at most two in flight.
    if (!(insn->flags & CV32E40P_INSN_MEM) && this->iss.lsu.access_in_flight())
    {
        return true;
    }
    if (this->apu_stall(insn, now))
    {
        return true;
    }
    // A debug entry moved the PC, so fetch again.
    if (this->iss.irq.dispatch_decide(insn))
    {
        return true;
    }
    if (this->iss.exec.cosim->dispatch(insn))
    {
        return true;
    }
    this->apu_dispatch(insn, now);
    if ((insn->flags & CV32E40P_INSN_CSR) && cv32e40p_csr_status(insn))
    {
        this->iss.exec.stall_cycles_inc(3);
    }
    return false;
}

inline void Cv32e40pRegfile::scoreboard_insn_clear(iss_insn_t *insn)
{
    this->Regfile::scoreboard_insn_clear(insn);
    if (this->iss.exec.cosim->enabled())
    {
        this->iss.exec.cosim->retry(insn);
    }
}
