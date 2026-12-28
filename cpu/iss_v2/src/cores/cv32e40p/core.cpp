// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Marco Paci (marco.paci@chips.it)

#include <cpu/iss_v2/include/iss.hpp>
#include <cpu/iss_v2/include/cores/cv32e40p/cosim_model.hpp>

Cv32e40pCore::Cv32e40pCore(Iss &iss)
: Core(iss), iss(iss)
{
    /* mstatus resets with MPP=M and FS=Off in every configuration. This is
     * set after the Core constructor, which puts FS Dirty in the reset value. */
    this->iss.csr.mstatus.reset_val = 0x00001800;
}

// apu_lat of the decoder (cv32e40p_decoder.sv): 1 for a single-cycle unit,
// 2 for one pipeline register, 3 for a multi-cycle operation
static int cv32e40p_apu_lat(int pipe_regs)
{
    return pipe_regs < 2 ? pipe_regs + 1 : 3;
}

// Tags the instructions of a tag as APU operations of latency lat
static void cv32e40p_tag_apu(Iss &iss, const char *tag, int lat, int lat_fp16)
{
    std::vector<iss_decoder_item_t *> *items = iss.decode.get_insns_from_tag(tag);
    if (items == NULL)
    {
        return;
    }
    for (iss_decoder_item_t *item : *items)
    {
        std::string label = item->u.insn.label;
        // FP16 operations (C_LAT_FP16 of cv32e40p_pkg.sv)
        bool fp16 = label.size() > 2 && label.compare(label.size() - 2, 2, ".h") == 0;
        int l = fp16 ? lat_fp16 : lat;
        item->u.insn.flags &= ~(uint64_t)CV32E40P_INSN_APU_MASK;
        item->u.insn.flags |= (uint64_t)l << CV32E40P_INSN_APU_SHIFT;
    }
}

void Cv32e40pCore::start()
{
    // mulh, mulhsu and mulhu run the 4 extra steps of the multiplier FSM
    // (cv32e40p_mult.sv), counted by Cv32e40pEvents::event_insn_latency_account.
    if (!__iss_isa_set.initialized)
    {
        __iss_isa_set.initialized = true;
        for (iss_decoder_item_t *item : *this->iss.decode.get_insns_from_tag("mulh"))
        {
            item->u.insn.latency = 4;
        }

        // Operations of the FPU, with the apu_lat the decoder gives them
        // (cv32e40p_decoder.sv): ADDMUL from FPU_ADDMUL_LAT, NONCOMP and CONV
        // from FPU_OTHERS_LAT, DIVSQRT always multi-cycle. FP16 additions and
        // multiplications have C_LAT_FP16 = 0. Loads, stores and moves do not
        // go to the FPU.
        int addmul = cv32e40p_apu_lat(CONFIG_GVSOC_ISS_CV32E40P_FPU_ADDMUL_LAT);
        int others = cv32e40p_apu_lat(CONFIG_GVSOC_ISS_CV32E40P_FPU_OTHERS_LAT);
        int fp16 = cv32e40p_apu_lat(0);
        for (const char *tag : {"fadd", "fmadd", "fmul", "sfadd", "sfmadd", "sfmul"})
        {
            cv32e40p_tag_apu(this->iss, tag, addmul, fp16);
        }
        for (const char *tag : {"fconv", "fother", "fnoncomp", "sfconv", "sfother"})
        {
            cv32e40p_tag_apu(this->iss, tag, others, others);
        }
        for (const char *tag : {"fdiv", "sfdiv"})
        {
            cv32e40p_tag_apu(this->iss, tag, 3, 3);
        }

        std::vector<iss_decoder_item_t *> *loads = this->iss.decode.get_insns_from_tag("load");
        if (loads != NULL)
        {
            for (iss_decoder_item_t *item : *loads)
            {
                item->u.insn.flags |= CV32E40P_INSN_LOAD | CV32E40P_INSN_MEM;
            }
        }
        for (const char *tag : {"store", "fload"})
        {
            std::vector<iss_decoder_item_t *> *items = this->iss.decode.get_insns_from_tag(tag);
            if (items != NULL)
            {
                for (iss_decoder_item_t *item : *items)
                {
                    item->u.insn.flags |= CV32E40P_INSN_MEM;
                }
            }
        }
        // The accesses without a tag: FP stores, CORE-V stores and atomics
        for (auto &it : __iss_isa_set.insns)
        {
            iss_decoder_item_t *item = it.second;
            if (item == NULL || item->is_insn == false)
            {
                continue;
            }
            std::string label = item->u.insn.label;
            if (label == "fsw" || label == "cv.sb" || label == "cv.sh" || label == "cv.sw" ||
                label.rfind("amo", 0) == 0 || label == "lr.w" || label == "sc.w")
            {
                item->u.insn.flags |= CV32E40P_INSN_MEM;
            }
        }

        // CSR instructions, which wait for the FPU (csr_apu_stall)
        for (const char *label : {"csrrw", "csrrs", "csrrc", "csrrwi", "csrrsi", "csrrci"})
        {
            iss_decoder_item_t *item = this->iss.decode.get_insn(label);
            if (item != NULL)
            {
                item->u.insn.flags |= CV32E40P_INSN_CSR;
            }
        }
    }
}

void Cv32e40pCore::reset(bool active)
{
    this->Core::reset(active);
    if (active)
    {
        // The FF register file resets every integer and floating-point
        // register to zero (cv32e40p_register_file_ff.sv), and an interrupt
        // handler that saves the registers stores that value.
        for (int reg = 1; reg < ISS_NB_REGS + ISS_NB_FREGS; ++reg)
            this->iss.regfile.set_reg(reg, 0);
    }
}

iss_reg_t Cv32e40pCore::mret_handle()
{
    /* In debug mode MRET jumps to dm_exception_addr without changing any
     * status register, and the hart stays in debug mode (user manual,
     * debug.rst). */
    if (this->iss.exec.debug_mode)
    {
        this->iss.exec.switch_to_full_mode();
        return this->iss.exception.debug_exception_handler_addr & ~(iss_reg_t)0x3;
    }

    /* mcause keeps its value across MRET until the next trap or CSR write,
     * but the generic handler clears it. */
    iss_reg_t mcause = this->iss.csr.mcause.value;
    iss_reg_t pc = this->Core::mret_handle();
    this->iss.csr.mcause.value = mcause;
    // The generic handler writes the status fields without a CSR access, so
    // report mstatus here.
    if (this->iss.exec.cosim->enabled())
    {
        this->iss.exec.cosim->csr(0x300, CV32E40P_COSIM_CSR_INSN);
    }
    return pc;
}
