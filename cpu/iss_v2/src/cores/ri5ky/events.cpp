// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <cpu/iss_v2/include/cores/ri5ky/csr.hpp>
#include <cpu/iss_v2/include/iss.hpp>
#include <pulp/cpu/iss/ri5ky/ri5ky_config.hpp>

void Ri5kyEvents::start()
{
    Events::start();

    // The FPU of the core: one of the nb_fpu FPUs of the parent component
    // (the cluster), core hart_id on FPU fpu_id, by default hart_id % nb_fpu,
    // which accepts one instruction per cycle, as in the v1 core, or a
    // private one. The FP32 add / mul / FMA results leave its pipeline
    // registers fp32_latency cycles later.
    const Ri5kyConfig *config = this->iss.get_tree_config<Ri5kyConfig>();
    bool shared = config->nb_fpu > 0;
    std::string parent = this->iss.get_parent()->get_path();
    std::string scope = shared ? parent : this->iss.get_path();
    int nb_fpu = shared ? config->nb_fpu : 1;
    int fpu = !shared ? 0 : config->fpu_id >= 0 ? config->fpu_id :
        config->hart_id % config->nb_fpu;
    int bandwidth = shared ? 1 : 0;
    this->iss.resources.bind(RESOURCE_FPU, scope, "fpu", nb_fpu, fpu, bandwidth, 0);
    this->iss.resources.bind(RESOURCE_FPU_FP32, scope, "fpu", nb_fpu, fpu, bandwidth,
        config->fp32_latency);

    // The divide / square-root unit, one for all the cores of the parent
    // component: iterative, it takes a new FP32 operation divsqrt_bandwidth
    // cycles after the previous one, and the core waits for the result,
    // divsqrt_stall cycles after the instruction; divsqrt_small_* for the
    // smaller formats. Without it the divides cost nothing more than another
    // FP instruction.
    if (config->divsqrt_bandwidth > 0)
    {
        this->iss.resources.bind(RESOURCE_DIVSQRT, parent, "divsqrt", 1, 0,
            config->divsqrt_bandwidth, 0, config->divsqrt_stall);
        this->iss.resources.bind(RESOURCE_DIVSQRT_SMALL, parent, "divsqrt", 1, 0,
            config->divsqrt_small_bandwidth, 0, config->divsqrt_small_stall);
        // An exact FP32 result, if the unit ends early on it
        this->divsqrt_exact_bandwidth = config->divsqrt_exact_bandwidth;
        this->divsqrt_exact_stall = config->divsqrt_exact_stall;
    }

    // The 64-bit ALU and the divider of the APU, shared by the cores of the
    // FPU (same instance) when the FPUs are: the 64-bit ALU takes one
    // instruction per cycle; what a divide costs depends on its dividend,
    // see event_div_account
    if (shared && config->shared_int64)
    {
        this->iss.resources.bind(RESOURCE_INT64, scope, "int64", nb_fpu, fpu, 1, 0);
    }
    this->iss.resources.set_nonblocking(config->apu_nonblocking);
    if (shared && config->shared_div_chunk_bits > 0)
    {
        this->iss.resources.bind(RESOURCE_INT_DIV, scope, "int_div", nb_fpu, fpu, 0, 0);
        this->div_chunk_bits = config->shared_div_chunk_bits;
        this->div_stall = config->shared_div_stall;
        this->rem_stall = config->shared_rem_stall;
    }
}

void Ri5kyEvents::reset(bool active)
{
    Events::reset(active);
    if (active) {
        this->cycles_start_cyclestamp = -1;
        this->prev_dest_reg = -1;
    } else {
        // Anchor the cycle counter at reset deassert so PCCR[0] starts
        // counting from cycle 0 regardless of whether the core ever
        // enters/leaves WFI. Without this, `flush_cycles` (called on
        // PCCR/PCER/PCMR reads) would see -1 and silently skip the
        // accumulation, leaving PCCR[0] at 0 for continuously-running
        // workloads — which doesn't match the RTL behaviour.
        this->cycles_start_cyclestamp = this->iss.clock.get_cycles();
    }
}

void Ri5kyEvents::flush_cycles()
{
    if (this->cycles_start_cyclestamp != -1) {
        this->iss.csr.pccr_account(CSR_PCER_CYCLES,
            this->iss.clock.get_cycles() - this->cycles_start_cyclestamp);
        this->cycles_start_cyclestamp = this->iss.clock.get_cycles();
    }
}
