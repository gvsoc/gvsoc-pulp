// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <cpu/iss_v2/include/iss.hpp>

Ri5ky::Ri5ky(Iss &iss)
: iss(iss)
{
}

void Ri5ky::start()
{
    // RI5CY's MULH / MULHU / MULHSU run a 4-step multiplier FSM
    // (riscv_mult.sv: IDLE -> STEP0 -> STEP1 -> STEP2 -> FINISH) behind
    // a structurally serialised issue port: mult_ready stays low for
    // the 4 STEPx cycles, which gates ex_ready_o (riscv_ex_stage.sv:
    // 598-601), which gates id_ready_o (riscv_id_stage.sv:1781). The
    // follower in ID is therefore stuck regardless of any data
    // dependency on the result.
    //
    // Encode that by attaching the 4 extra stall cycles to the decoder
    // items for the "mulh" tag (isa_riscv_gen.py:651-653 — the same
    // tag covers all three MULH variants). The generic iss_v2 exec
    // path delivers the value to Ri5kyEvents::event_insn_latency_account,
    // which turns it into an unconditional stall_cycles_inc().
    if (!__iss_isa_set.initialized)
    {
        __iss_isa_set.initialized = true;
        for (iss_decoder_item_t *item :
             *this->iss.decode.get_insns_from_tag("mulh"))
        {
            item->u.insn.latency = 4;
        }

        // The instructions executed by the FPU (fpnew behind the cluster
        // APU interconnect), as in the v1 core (pulp_iss_wrapper.cpp). The
        // tagging is common to every core of this ISA; what it costs (the
        // FPU sharing and the FP32 FMA pipeline registers, attributes
        // nb_fpu and fp32_latency) is the core's own, see
        // Ri5kyEvents::start.
        static const char *fpu_tags[] = {
            "fadd", "fmadd", "fmul", "fconv", "fother",
            "sfmadd", "sfadd", "sfmul", "sfconv", "sfother",
        };
        for (const char *tag : fpu_tags)
        {
            bool fp32_arith = std::string(tag) == "fadd" || std::string(tag) == "fmadd" ||
                std::string(tag) == "fmul";
            for (iss_decoder_item_t *item : *this->iss.decode.get_insns_from_tag(tag))
            {
                std::string label = item->u.insn.label;
                item->u.insn.resource_id = fp32_arith && label.size() > 2 &&
                    label.compare(label.size() - 2, 2, ".s") == 0 ?
                    Ri5kyEvents::RESOURCE_FPU_FP32 : Ri5kyEvents::RESOURCE_FPU;
            }
        }
        // The divides and square roots, on the divide / square-root unit:
        // FP32 (and the vectorial ones), and the smaller formats, which take
        // fewer iterations
        this->iss.resources.attach_tag("fdiv", Ri5kyEvents::RESOURCE_DIVSQRT);
        this->iss.resources.attach_tag("sfdiv", Ri5kyEvents::RESOURCE_DIVSQRT_SMALL);
        // The Int64 instructions, on the 64-bit ALU
        this->iss.resources.attach_tag("int64", Ri5kyEvents::RESOURCE_INT64);
        // The 32-bit divides, on the shared divider when the core has one,
        // their cost set by Ri5kyEvents::event_div_account
        this->iss.resources.attach_tag("div", Ri5kyEvents::RESOURCE_INT_DIV);
    }
}
