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
// - CVA6_LAT_FP + n: an FPU op whose result is there n cycles later (fpnew's pipeline
//   registers); the destination is held in the scoreboard meanwhile, independent
//   instructions go on, and a younger writer takes the register over (no WAW stall);
// - CVA6_LAT_MUL: a multiply holds the issue for CONFIG_GVSOC_CVA6_MUL_STALL cycles;
// - CVA6_LAT_DIV: the serial divider is busy for lzc(divisor) - lzc(dividend) + 3 cycles, 2
//   when it ends at once (serdiv.sv); its result is there then;
// - CVA6_LAT_FDIVSQRT: the iterative divide / square root unit of fpnew is busy, for fewer
//   cycles when its result is exact, and the result comes
//   CONFIG_GVSOC_CVA6_FDIVSQRT_RESULT_LATENCY cycles after;
// - CVA6_LAT_CSR: the access is done at commit: a CSR instruction holds the issue, longer
//   for a write to a CSR whose write flushes the pipeline, and its result comes later;
// - CVA6_LAT_LSU: a load, store or atomic (the LSU models their timing).
//
// The codes also give the functional unit, for the structural hazards of the issue stage
// (issue_read_operands.sv): a busy divider holds the instructions of the fixed-latency unit
// (ALU, branch, CSR, multiplier, divider: the untagged ones and MUL, DIV, CSR), not the FPU
// nor the LSU ones; a divide / square root issued while its unit is busy waits in the hold
// register of fpu_wrap.sv, which holds the FPU ops until it enters the unit (the other
// fpnew groups take ops meanwhile). A divide or square root keeps its scoreboard entry until
// its result is there, and an interrupt, taken at commit, waits for it.
class Cva6Events : public Events
{
public:
    static constexpr int CVA6_LAT_FP = 32;
    static constexpr int CVA6_LAT_MUL = 64;
    static constexpr int CVA6_LAT_DIV = 65;
    static constexpr int CVA6_LAT_FDIVSQRT = 66;
    static constexpr int CVA6_LAT_CSR = 67;
    static constexpr int CVA6_LAT_LSU = 68;

    Cva6Events(Iss &iss);
    void reset(bool active);

    inline void event_taken_branch_account();
    inline void event_retire_account(iss_insn_t *insn);
    inline void event_insn_latency_account(iss_insn_t *insn, int latency);
    inline bool event_insn_issue_blocked(iss_insn_t *insn);
    inline bool event_irq_deferred();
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
    // Cycles the divide or the FP divide / square root being retired keeps its unit busy,
    // from its operands
    int unit_cycles = 0;
    // First cycle the fixed-latency unit takes an instruction again (the divider is busy)
    int64_t flu_free = 0;
    // First cycle the FP divide / square root unit takes an op again
    int64_t fdivsqrt_free = 0;
    // First cycle the FPU takes an op again (a divide / square root in the hold register)
    int64_t fpu_free = 0;
    // First cycle the last divide or FP divide / square root has committed, for the
    // interrupts, taken at commit
    int64_t long_commit = 0;
};
