// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <vector>
#include <vp/vp.hpp>
#include <cpu/iss_v2/include/event/event.hpp>

// Forwards to the CVA6 frontend what it needs to resolve its predictions: every dispatched
// instruction, and the direction of conditional branches (a taken branch to the next
// instruction cannot be told from a not taken one by the next pc).
//
// Also models the latencies of the functional units of pulp-v3, from the latency code the
// generator tags the instructions with (cva6_v2.py):
// - below CVA6_LAT_MUL: the result is there that many cycles later (fpnew's pipeline
//   registers); the destination is held in the scoreboard meanwhile, independent
//   instructions go on, and a younger writer takes the register over (no WAW stall);
// - CVA6_LAT_MUL: a multiply holds the issue for CONFIG_GVSOC_CVA6_MUL_STALL cycles;
// - CVA6_LAT_DIV: the serial divider holds the issue (independent instructions do not
//   overlap it) for lzc(divisor) - lzc(dividend) + 3 cycles, 2 when it ends at once
//   (serdiv.sv);
// - CVA6_LAT_FDIVSQRT: the iterative divide / square root holds the issue, for fewer
//   cycles when its result is exact;
// - CVA6_LAT_CSR: the access is done at commit: a CSR instruction holds the issue, longer
//   for a write to a CSR whose write flushes the pipeline, and its result comes later.
class Cva6Events : public Events
{
public:
    static constexpr int CVA6_LAT_MUL = 64;
    static constexpr int CVA6_LAT_DIV = 65;
    static constexpr int CVA6_LAT_FDIVSQRT = 66;
    static constexpr int CVA6_LAT_CSR = 67;

    Cva6Events(Iss &iss);
    void reset(bool active);

    inline void event_taken_branch_account();
    inline void event_retire_account(iss_insn_t *insn);
    inline void event_insn_latency_account(iss_insn_t *insn, int latency);
    inline void event_div_account(iss_reg_t dividend, iss_reg_t divisor, bool is_signed,
        bool is_rem);
    inline void event_fdivsqrt_account(uint64_t a, uint64_t b, bool is_sqrt, bool is_double);
    inline uint64_t event_pending_result_regs() { return this->pending_regs; }
    inline void event_result_takeover(uint64_t mask);

    // Set by a taken conditional branch, consumed when it retires
    bool branch_taken = false;

private:
    static void release_handler(vp::Block *__this, vp::ClockEvent *event);
    void schedule_release();

    struct PendingResult
    {
        uint64_t reg_mask;
        int64_t done;
    };
    // Results of the instructions with a latency, not there yet
    std::vector<PendingResult> pending;
    // Registers of pending
    uint64_t pending_regs = 0;
    vp::ClockEvent release_event;
    // Cycles the divide or the FP divide / square root being retired holds the issue,
    // from its operands
    int unit_cycles = 0;
};
