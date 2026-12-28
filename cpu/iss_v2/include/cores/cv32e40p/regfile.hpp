// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Marco Paci (marco.paci@chips.it)

#pragma once

#include <vp/vp.hpp>
#include <cpu/iss_v2/include/regfile.hpp>

/* Decoder flags of the instructions (iss_insn_t::flags), set in
 * Cv32e40pCore::start: the apu_lat of an FPU operation (0 for the other
 * instructions) and the CSR instructions. */
#define CV32E40P_INSN_APU_SHIFT 8
#define CV32E40P_INSN_APU_MASK  (3ULL << CV32E40P_INSN_APU_SHIFT)
#define CV32E40P_INSN_CSR       (1ULL << 10)
// Loads, which write back on the LSU port
#define CV32E40P_INSN_LOAD      (1ULL << 11)
// Data accesses (loads, stores, atomics)
#define CV32E40P_INSN_MEM       (1ULL << 12)

/* Cycles from the EX stage of a DIVSQRT operation to its result: the FP32
 * iterations of the fpnew PULP divider plus its C_LAT_DIVSQRT register. */
#define CV32E40P_DIVSQRT_CYCLES 11

/* Shadows of the Regfile methods (CONFIG_GVSOC_ISS_REGFILE), defined in
 * regfile_implem.hpp. */
class Cv32e40pRegfile : public Regfile
{
public:
    Cv32e40pRegfile(Iss &iss) : Regfile(iss), iss(iss) {}

    /* x0 stays zero (cv32e40p_register_file_ff.sv). The decoder redirects
     * rd = x0 to ISS_DUMMY_REG, but the CORE-V post-increment accesses write
     * the base register back through in_regs (IN_REG_SET), which can be x0. */
    inline void set_reg(int reg, uint64_t value);
    inline void set_freg(int reg, uint64_t value);

    /* Dispatch and retry of the instruction in flight. They go through the
     * pipeline stalls, the debug requests decided with the instruction in ID
     * (Cv32e40pIrq::dispatch_decide) and the co-simulation model. */
    inline bool scoreboard_insn_check(iss_insn_t *insn);
    inline void scoreboard_insn_clear(iss_insn_t *insn);

private:
    /* FPU dispatcher (cv32e40p_apu_disp.sv) and the write ports it shares
     * with the pipeline (cv32e40p_ex_stage.sv). Cycles are those of the
     * clock, an instruction leaving ID at cycle t is in EX at t + 1. Returns
     * true if the instruction has to wait in ID this cycle. */
    inline bool apu_stall(iss_insn_t *insn, int64_t now);
    // Records an instruction leaving ID at cycle now
    inline void apu_dispatch(iss_insn_t *insn, int64_t now);

    // Destinations of the FPU operations in flight, with the cycle from
    // which an instruction reading or writing them can leave ID
    static constexpr int APU_SLOTS = 2;
    uint64_t apu_rd_mask[APU_SLOTS] = {0, 0};
    int64_t apu_rd_ready[APU_SLOTS] = {0, 0};
    int apu_slot = 0;
    // Cycle from which an operation of apu_lat 1 or 3 can leave ID (the
    // dispatcher is not active), and the apu_lat of the last operation
    int64_t apu_idle = 0;
    // Cycle from which a lat 2 operation can leave ID after a multi-cycle one
    int64_t apu_multi_idle = 0;
    // Cycle from which a CSR instruction can leave ID (csr_apu_stall)
    int64_t apu_csr_ready = 0;
    // An instruction leaving ID at this cycle meets the multi-cycle result
    // on the ALU write port (wb_contention)
    int64_t apu_wb_cycle = -1;

    Iss &iss;
};
