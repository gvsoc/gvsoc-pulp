// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <vp/vp.hpp>
#include <cpu/iss_v2/include/event/event.hpp>

class Ri5kyEvents : public Events
{
public:
    Ri5kyEvents(Iss &iss) : Events(iss) {}

    void reset(bool active);
    void start();

    // Resources of the instructions executed by the FPU (resource_id of
    // their decoder items, set by Ri5ky::start), on the same FPU: any of
    // them, and the FP32 add / mul / FMA, whose result comes fp32_latency
    // cycles later; and the divides / square roots, on the divide /
    // square-root unit: FP32 and the smaller formats
    static constexpr int RESOURCE_FPU = 0;
    static constexpr int RESOURCE_FPU_FP32 = 1;
    static constexpr int RESOURCE_DIVSQRT = 2;
    static constexpr int RESOURCE_DIVSQRT_SMALL = 3;
    // The 64-bit ALU instructions (Int64) and the 32-bit divides, on units
    // shared like the FPUs
    static constexpr int RESOURCE_INT64 = 4;
    static constexpr int RESOURCE_INT_DIV = 5;

    inline void event_cycle_enable();
    inline void event_cycle_disable();
    inline void event_imiss_account(int cycles);
    inline void event_imiss_start();
    inline void event_imiss_stop();
    inline void event_taken_branch_account();
    inline void event_instr_account();
    inline void event_load_account(int incr);
    inline void event_rvc_account(int incr);
    inline void event_store_account(int incr);
    inline void event_branch_account();
    inline void event_jump_account();
    inline void event_jalr_account(int rs1);
    inline void event_retire_account(iss_insn_t *insn);
    inline void event_insn_latency_account(iss_insn_t *insn, int latency);
    inline void event_resource_stall(int id, int64_t cycles);
    inline void event_div_account(iss_reg_t dividend, iss_reg_t divisor,
                                  bool is_signed, bool is_rem);
    inline void event_fdivsqrt_account(uint64_t a, uint64_t b, bool is_sqrt, bool is_double);
    inline void event_scoreboard_stall(uint8_t reason);
    inline void event_load_load_account(int incr);
    // p.elw wasted cycles: `elw_cycles` -> PCCR[11] (perf_pipeline_stall_o);
    // `gated_cycles` (the clock-gated park) -> PCCR[0], which RTL keeps
    // counting through ELW_EXE but GVSoC's busy_exit gates out.
    inline void event_elw_account(int elw_cycles, int gated_cycles);

    void flush_cycles();

private:

    // The shared divider (shared_div_chunk_bits > 0): bits of the dividend
    // it processes per cycle, and what a divide and a remainder hold the
    // core on top of those cycles
    int div_chunk_bits = 0;
    int div_stall = 0;
    int rem_stall = 0;

    // The divide / square-root unit ending early on an exact FP32 result
    // (divsqrt_exact_bandwidth > 0): its cost then
    int divsqrt_exact_bandwidth = 0;
    int divsqrt_exact_stall = 0;

    int64_t imiss_start_cyclestamp;
    int64_t cycles_start_cyclestamp;
    // Destination register of the last retired instruction. Updated by
    // event_retire_account; consumed by event_jalr_account to detect
    // the jr_stall hazard (jalr's rs1 was just written by the previous
    // insn, mirroring the RTL controller's jr_stall_o on EX/WB/ALU
    // forward). -1 means "no recent producer" — set at reset and after
    // every jalr (since the taken-jump flush drains the pipeline).
    int prev_dest_reg;
};
