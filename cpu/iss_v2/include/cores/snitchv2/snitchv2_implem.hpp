// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

// Snitch inline code needing the complete Iss, and the Snitch specific
// instruction handlers. Included after iss.hpp, before the ISA handlers.

#pragma once

#include <cpu/iss_v2/include/iss.hpp>
#include <cpu/iss_v2/include/utils.hpp>
#include "cpu/iss/include/isa_lib/int.h"
#include "cpu/iss_v2/include/isa_lib/macros.h"

// Alternate FP16 / FP8 formats, selected by the fmode CSR
static inline iss_reg_t fmode_get(Iss *iss, iss_insn_t *insn)
{
    return iss->arch.fmode.value;
}

#include <cpu/iss/include/isa/rvXf16.hpp>
#include <cpu/iss/include/isa/rvXf16alt.hpp>
#include <cpu/iss/include/isa/rvXf8.hpp>
#include <cpu/iss/include/isa/rvXf8alt.hpp>
#include <cpu/iss/include/isa/rv32Xfvec.hpp>
#include <cpu/iss/include/isa/rvXf16_switch.hpp>
#include <cpu/iss/include/isa/rvXf8_switch.hpp>

inline uint64_t SnitchV2Regfile::get_freg(int reg)
{
    int lid = reg - ISS_NB_REGS;
    if (unlikely(this->iss.arch.ssr.is_enabled()) && lid < CONFIG_GVSOC_ISS_SNITCH_NB_SSRS)
    {
        return this->iss.arch.ssr.streamers[lid]->pop(this->iss.arch.fp_ss.issue_id);
    }
    return Regfile::get_freg(reg);
}

inline uint64_t SnitchV2Regfile::get_reg(int reg)
{
    if (unlikely(reg == 31) && this->iss.arch.copift_redirect)
    {
        return this->iss.arch.f2i_value;
    }
    return Regfile::get_reg(reg);
}

inline void SnitchV2Regfile::set_reg(int reg, uint64_t value)
{
    if (unlikely(reg == 31) && this->iss.arch.copift_enabled && !this->iss.arch.in_fp_ss)
    {
        this->iss.arch.copift_push((iss_reg_t)value);
        return;
    }
    Regfile::set_reg(reg, value);
}

inline void SnitchV2Events::event_retire_account(iss_insn_t *insn)
{
    this->retired_instr++;
    // The results of the offloaded instructions wait for a cycle without it
    if (insn->resource_latency == SNITCH_WRITES_REGFILE && insn->sb_out_reg_mask != 0)
    {
        this->iss.arch.ipu.write_port_used(this->iss.clock.get_cycles());
    }
}

inline void SnitchV2::copift_push(iss_reg_t value)
{
    // Readable by the FP subsystem the next cycle (registered FIFO)
    this->i2f.push_back({value, this->iss.clock.get_cycles() + 1});
    if (this->i2f_reserved > 0) this->i2f_reserved--;
    this->fp_ss.activate();
}

inline void SnitchV2Regfile::set_freg(int reg, uint64_t value)
{
    int lid = reg - ISS_NB_REGS;
    if (unlikely(this->iss.arch.ssr.is_enabled()) && lid < CONFIG_GVSOC_ISS_SNITCH_NB_SSRS)
    {
        // Pushed when it goes out of the FPU
        this->iss.arch.fp_ss.current_op.ssr = lid;
        this->iss.arch.fp_ss.current_op.value = value;
        return;
    }
    Regfile::set_freg(reg, value);
}


// FP loads and stores. They are executed by the FP subsystem, with the
// address captured when the integer core offloaded them.

#define SNITCH_FP_LOAD(name, size)                                                      \
static inline iss_reg_t name##_snitchv2_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)  \
{                                                                                       \
    iss->arch.fp_ss.load(insn, iss->arch.fp_ss.lsu_addr(), size, REG_OUT(0));           \
    return iss_insn_next(iss, insn, pc);                                                \
}                                                                                       \
static inline iss_reg_t name##_snitchv2_exec_fast(Iss *iss, iss_insn_t *insn, iss_reg_t pc) \
{                                                                                       \
    return name##_snitchv2_exec(iss, insn, pc);                                         \
}

#define SNITCH_FP_STORE(name, size)                                                     \
static inline iss_reg_t name##_snitchv2_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)  \
{                                                                                       \
    iss->arch.fp_ss.store(insn, iss->arch.fp_ss.lsu_addr(), size, REG_IN(1));           \
    return iss_insn_next(iss, insn, pc);                                                \
}                                                                                       \
static inline iss_reg_t name##_snitchv2_exec_fast(Iss *iss, iss_insn_t *insn, iss_reg_t pc) \
{                                                                                       \
    return name##_snitchv2_exec(iss, insn, pc);                                         \
}

SNITCH_FP_LOAD(flb, 1)
SNITCH_FP_LOAD(flh, 2)
SNITCH_FP_LOAD(flw, 4)
SNITCH_FP_LOAD(fld, 8)
SNITCH_FP_STORE(fsb, 1)
SNITCH_FP_STORE(fsh, 2)
SNITCH_FP_STORE(fsw, 4)
SNITCH_FP_STORE(fsd, 8)

// FREP is handled by the FP subsystem sequencer, its handler is never called
static inline iss_reg_t frep_o_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t frep_i_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    return iss_insn_next(iss, insn, pc);
}

// SSR configuration accesses, executed by the integer core. SCFGRI / SCFGWI
// take the register and the SSR from the immediate, SCFGR / SCFGW from rs2
// (bits 4:0 the SSR, 11:5 the register).

static inline iss_reg_t scfgri_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    REG_SET(0, iss->arch.ssr.cfg_read(UIM_GET(1), UIM_GET(0)));
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t scfgwi_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    if (iss->arch.ipu.holds_cut(iss->clock.get_cycles()) ||
        !iss->arch.ssr.cfg_write(UIM_GET(1), UIM_GET(0), REG_GET(0)))
    {
        iss->exec.insn_stall();
        return pc;
    }
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t scfgr_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    iss_reg_t addr = REG_GET(0);
    REG_SET(0, iss->arch.ssr.cfg_read((addr >> 5) & 0x7f, addr & 0x1f));
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t scfgw_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    iss_reg_t addr = REG_GET(1);
    if (iss->arch.ipu.holds_cut(iss->clock.get_cycles()) ||
        !iss->arch.ssr.cfg_write((addr >> 5) & 0x7f, addr & 0x1f, REG_GET(0)))
    {
        iss->exec.insn_stall();
        return pc;
    }
    return iss_insn_next(iss, insn, pc);
}

// DMOPC: offloaded to the DMA like dmsrc, which latches it for the next
// transfers
static inline iss_reg_t dmopc_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    IssOffloadInsn<iss_reg_t> offload_insn = {
        .opcode=insn->opcode,
        .arg_a=(iss_reg_t)REG_GET(0),
        .arg_b=(iss_reg_t)REG_GET(1),
    };
    iss->offload.offload_insn(&offload_insn);
    return iss_insn_next(iss, insn, pc);
}

// COPIFT conversions and comparison, on FP registers only: the 32-bit
// integers are in the low bits of the FP registers

static inline iss_reg_t fcvt_d_w_copift_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    FREG_SET(0, LIB_FF_CALL2(lib_flexfloat_cvt_ff_w_round, (iss_reg_t)(uint32_t)FREG_GET(0), 11, 52,
        UIM_GET(0)));
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t fcvt_d_wu_copift_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    FREG_SET(0, LIB_FF_CALL2(lib_flexfloat_cvt_ff_wu_round, (iss_reg_t)(uint32_t)FREG_GET(0), 11, 52,
        UIM_GET(0)));
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t flt_d_copift_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    FREG_SET(0, LIB_FF_CALL2(lib_flexfloat_lt, FREG_GET(0), FREG_GET(1), 11, 52));
    return iss_insn_next(iss, insn, pc);
}
