// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vp/vp.hpp>
#include <cpu/iss_v2/include/cores/cva6/events.hpp>
#include <cpu/iss_v2/include/event/event_implem.hpp>

inline void Cva6Events::event_taken_branch_account()
{
    Events::event_taken_branch_account();
    this->branch_taken = true;
}

inline void Cva6Events::event_retire_account(iss_insn_t *insn)
{
    this->iss.prefetch.retire(insn);
    this->branch_taken = false;
}

inline void Cva6Events::event_div_account(iss_reg_t dividend, iss_reg_t divisor,
    bool is_signed, bool is_rem)
{
    // serdiv.sv: the operands are aligned on their leading one (for a negative signed
    // dividend, the leading zero of {~a[62:0], 1}; for a negative divisor, of ~b), then one
    // cycle per quotient bit. A zero or -1 divisor, or a quotient of zero, ends at once.
    uint64_t a = dividend, b = divisor;
    bool a_neg = is_signed && (int64_t)a < 0;
    bool b_neg = is_signed && (int64_t)b < 0;
    uint64_t lzc_a_in = a_neg ? ((~a << 1) | 1) : a;
    uint64_t lzc_b_in = b_neg ? ~b : b;
    int shift_a = lzc_a_in == 0 ? 64 : __builtin_clzll(lzc_a_in);
    if (lzc_b_in == 0)
    {
        this->unit_cycles = 2;
        return;
    }
    int div_shift = __builtin_clzll(lzc_b_in) - shift_a;
    this->unit_cycles = div_shift < 0 ? 2 : div_shift + 3;
}

inline void Cva6Events::event_fdivsqrt_account(uint64_t a, uint64_t b, bool is_sqrt,
    bool is_double)
{
    // The iterative unit ends early when the result is exact
    bool exact;
    if (is_double)
    {
        double x, y;
        memcpy(&x, &a, 8);
        memcpy(&y, &b, 8);
        double r = is_sqrt ? std::sqrt(x) : x / y;
        exact = std::isfinite(r) && r != 0 &&
            (is_sqrt ? std::fma(r, r, -x) == 0 : std::fma(r, y, -x) == 0);
    }
    else
    {
        float x, y;
        uint32_t a32 = a, b32 = b;
        memcpy(&x, &a32, 4);
        memcpy(&y, &b32, 4);
        float r = is_sqrt ? std::sqrt(x) : x / y;
        exact = std::isfinite(r) && r != 0 &&
            (is_sqrt ? std::fma(r, r, -x) == 0 : std::fma(r, y, -x) == 0);
    }
    this->unit_cycles = exact ? CONFIG_GVSOC_CVA6_FDIVSQRT_EXACT_CYCLES :
        is_double ? CONFIG_GVSOC_CVA6_FDIVSQRT_D_CYCLES : CONFIG_GVSOC_CVA6_FDIVSQRT_S_CYCLES;
}

// pulp-v3 attaches a pending interrupt to the instruction in decode, which reaches commit
// once every older one has committed: the interrupt waits for the divides (long_commit), the
// loads in flight and the results of fixed latency not there yet
inline bool Cva6Events::event_irq_deferred()
{
    int64_t cycles = this->iss.clock.get_cycles();
    if (cycles < this->long_commit)
    {
        return true;
    }
    if (this->iss.regfile.sb_reg_invalid_mask() & ~this->pending_regs)
    {
        return true;
    }
    for (PendingResult &result : this->pending)
    {
        if (result.reg_mask != 0 && result.done > cycles)
        {
            return true;
        }
    }
    return false;
}

inline bool Cva6Events::event_insn_issue_blocked(iss_insn_t *insn)
{
    int latency = insn->latency;
    if (latency == CVA6_LAT_LSU)
    {
        return false;
    }
    int64_t cycles = this->iss.clock.get_cycles();
    if ((latency >= CVA6_LAT_FP && latency < CVA6_LAT_MUL) || latency == CVA6_LAT_FDIVSQRT)
    {
        return cycles < this->fpu_free;
    }
    if (latency == CVA6_LAT_CSR)
    {
        // The CSR access is done at commit (csr_buffer.sv): a read of a counter (cycle,
        // instret, mcycle, minstret) gives the cycle at which every older instruction has
        // committed, the loads in flight and the long operations included
        unsigned int csr = insn->opcode >> 20;
        if ((csr & ~0x2) == 0xC00 || (csr & ~0x2) == 0xB00)
        {
            if (this->event_irq_deferred())
            {
                return true;
            }
        }
    }
    return cycles < this->flu_free;
}

inline void Cva6Events::event_insn_latency_account(iss_insn_t *insn, int latency)
{
    int64_t cycles = this->iss.clock.get_cycles();
    int64_t window_done = -1;

    if (latency == CVA6_LAT_LSU)
    {
        return;
    }
    if (latency == CVA6_LAT_MUL)
    {
        this->iss.exec.stall_cycles_inc(CONFIG_GVSOC_CVA6_MUL_STALL);
        return;
    }
    if (latency >= CVA6_LAT_FP && latency < CVA6_LAT_MUL)
    {
        latency -= CVA6_LAT_FP;
    }
    else if (latency == CVA6_LAT_DIV)
    {
        this->flu_free = cycles + this->unit_cycles + 1;
        latency = this->unit_cycles;
        this->unit_cycles = 0;
        window_done = cycles + latency;
    }
    else if (latency == CVA6_LAT_FDIVSQRT)
    {
        // Busy unit: the op waits in the hold register, the FPU takes nothing else meanwhile
        int64_t start = std::max(cycles, this->fdivsqrt_free);
        if (start > cycles)
        {
            this->fpu_free = start;
        }
        this->fdivsqrt_free = start + this->unit_cycles + 1;
        latency = start - cycles + this->unit_cycles + CONFIG_GVSOC_CVA6_FDIVSQRT_RESULT_LATENCY;
        this->unit_cycles = 0;
        window_done = cycles + latency;
    }
    else if (latency == CVA6_LAT_CSR)
    {
        // A write: csrrw(i), or a set / clear with a source (the decoder turns the others
        // into reads). The flushing ones: fflags, frm, fcsr, sstatus, satp, mstatus.
        iss_opcode_t opcode = insn->opcode;
        int funct3 = (opcode >> 12) & 7;
        bool write = (funct3 & 3) == 1 || ((opcode >> 15) & 0x1f) != 0;
        unsigned int csr = opcode >> 20;
        bool flush = write && (csr == 0x001 || csr == 0x002 || csr == 0x003 ||
            csr == 0x100 || csr == 0x180 || csr == 0x300);
        this->iss.exec.stall_cycles_inc(flush ? CONFIG_GVSOC_CVA6_CSR_FLUSH_STALL :
            CONFIG_GVSOC_CVA6_CSR_STALL);
        latency = CONFIG_GVSOC_CVA6_CSR_LATENCY;
    }

    if (window_done >= 0)
    {
        this->iss.exec.issue_window_occupy(window_done);
        this->long_commit = std::max(this->long_commit, window_done + 1);
    }

    // A result coming later: hold the destination until then
    uint64_t mask = insn->sb_out_reg_mask;
    if (mask == 0)
    {
        return;
    }
    for (uint64_t m = mask; m != 0; m &= m - 1)
    {
        this->iss.regfile.sb_reg_invalid_set(__builtin_ctzll(m));
    }
    // Registers of an older pending result now written by this one are this one's
    this->event_result_takeover(mask);
    this->pending.push_back({mask, cycles + latency});
    this->pending_regs |= mask;
    this->schedule_release();
}

inline void Cva6Events::event_result_takeover(uint64_t mask)
{
    if ((this->pending_regs & mask) == 0)
    {
        return;
    }
    for (PendingResult &result : this->pending)
    {
        result.reg_mask &= ~mask;
    }
    this->pending_regs &= ~mask;
}
