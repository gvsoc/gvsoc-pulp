
#
# Copyright (C) 2020 ETH Zurich and University of Bologna
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

#
# Authors: Germain Haugou (germain.haugou@gmail.com)
#

from config_tree import cfg_field
from pulp.cpu.iss.cva6_config import Cva6Config

class Cva6V2Config(Cva6Config):
    """Configuration of Cva6V2: the Cva6Config fields plus the frontend model ones."""
    branch_prediction: bool = cfg_field(default=True, dump=True, desc=(
        "True to model the CVA6 frontend: fetch of one 32-bit word per cycle, BHT/BTB/RAS "
        "branch prediction and the instruction queue. False keeps the plain single-line "
        "prefetcher, with no fetch or branch cost."
    ))
    bht_entries: int = cfg_field(default=128, dump=True, desc=(
        "Number of BHT 2-bit counters (BHTEntries), indexed by pc[log2(entries):1]."
    ))
    btb_entries: int = cfg_field(default=32, dump=True, desc=(
        "Number of BTB entries (BTBEntries), indexed by pc[log2(entries):1]."
    ))
    ras_depth: int = cfg_field(default=2, dump=True, desc=(
        "Depth of the return address stack (RASDepth)."
    ))
    fetch_queue_depth: int = cfg_field(default=8, dump=True, desc=(
        "Number of instructions the instruction queue holds between fetch and decode."
    ))
    fetch_queue_cf_depth: int = cfg_field(default=2, dump=True, desc=(
        "Number of predicted control flows the instruction queue holds (address FIFO depth)."
    ))
    fetch_queue_restart: int = cfg_field(default=1, dump=True, desc=(
        "Cycles between the instruction queue getting room and the next word being fetched."
    ))
    fetch_line_size: int = cfg_field(default=16, dump=True, desc=(
        "Bytes of an I$ line (ICACHE_LINE_WIDTH / 8): a predicted taken control flow whose "
        "next word starts a line missing in the I$ is redirected one cycle later."
    ))
    fetch_queue_cf_restart: int = cfg_field(default=5, dump=True, desc=(
        "Cycles between a predicted control flow leaving the instruction queue, which held "
        "fetch_queue_cf_depth of them and took no word meanwhile, and the next instruction "
        "being ready to issue: the word is fetched again (request, response, queue, decode)."
    ))
    mispredict_penalty: int = cfg_field(default=6, dump=True, desc=(
        "Cycles between the dispatch of a mispredicted control flow and the dispatch of the "
        "first instruction on the right path."
    ))
    issue_window: int = cfg_field(default=8, dump=True, desc=(
        "Scoreboard entries (NrScoreboardEntries): instructions commit in order, so an "
        "instruction does not issue this many instructions or more after the oldest one not "
        "finished (a load waiting for its data), 0 for no limit. With branch_prediction."
    ))
    issue_window_release: int = cfg_field(default=3, dump=True, desc=(
        "Cycles between a load getting its data and its scoreboard entry taking another "
        "instruction (commit, then issue)."
    ))
    misaligned_trap: bool = cfg_field(default=True, dump=True, desc=(
        "True if a misaligned load or store traps (load / store address misaligned, the "
        "address in mtval and stval), as on the RTL, which has no hardware support for them; "
        "False to perform them."
    ))
    misaligned_load_trap_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles a misaligned load takes more than other exceptions to trap: the load unit "
        "reports it through its pipeline register (NrLoadPipeRegs)."
    ))
    misaligned_store_trap_cycles: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a misaligned store takes more than other exceptions to trap: the store unit "
        "reports it a cycle later."
    ))
    wrong_path_kill: int = cfg_field(default=4, dump=True, desc=(
        "Cycles after the dispatch of a mispredicted control flow during which the frontend "
        "still fetches on the predicted path (with the fetch_probe port bound to the I$). The "
        "fetch timeline has the cycles instructions can be dispatched, the I$ is asked for them "
        "a few cycles earlier, which this window includes."
    ))
    icache_outstanding_kill: bool = cfg_field(default=False, dump=True, desc=(
        "True for an I$ which leaves a killed miss outstanding (SupportOutstandingKillReq: "
        "the I$ of std_cache_subsystem, whose AXI wrapper drops the stale refill): a miss "
        "killed on the wrong path no longer holds the fetch of the right path. False for the "
        "I$ of wt_cache_subsystem, which waits for the refill of a killed miss (KILL_MISS)."
    ))
    wrong_path_restart: int = cfg_field(default=1, dump=True, desc=(
        "Cycles between the I$ getting free after a miss killed on the wrong path and the "
        "fetch of the right path."
    ))
    fu_latencies: bool = cfg_field(default=True, dump=True, desc=(
        "True to model the latencies of the functional units of pulp-v3 (with "
        "branch_prediction, which brings the CVA6 events): the multiplier, the serial "
        "divider, fpnew's pipeline registers and its iterative divide / square root, and "
        "the structural hazards per unit at issue."
    ))
    redirect_penalty: int = cfg_field(default=6, dump=True, desc=(
        "Cycles before the frontend fetches the target of a redirect it did not predict (a "
        "trap, an interrupt or an xret, taken at commit on CVA6)."
    ))
    irq_delay: int = cfg_field(default=5, dump=True, desc=(
        "Cycles from an interrupt line rising to the core seeing it in mip and taking it (the "
        "registers on the way and the taking at commit)."
    ))
    tlb_entries: int = cfg_field(default=16, dump=True, desc=(
        "Entries of the ITLB and of the DTLB (fully associative, tree-PLRU: cva6_tlb.sv), 0 "
        "for no TLB timing. The shared TLB of pulp-v3 is not used (UseSharedTlb is 0)."
    ))
    tlb_walk_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles of a page-table walk besides its PTE reads (cva6_ptw.sv)."
    ))
    tlb_walk_level_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles of a page-table walk per level read: the grant and the D$ hit of its PTE."
    ))
    sfence_cycles: int = cfg_field(default=133, dump=True, desc=(
        "Cycles sfence.vma holds the page-table walks: the flush of the shared TLB, two cycles "
        "for each of its 64 sets, with or without an address (cva6_shared_tlb.sv)."
    ))
    csr_stall: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a CSR instruction holds the issue on top of its own (the access is done at "
        "commit, csr_buffer.sv)."
    ))
    csr_latency: int = cfg_field(default=2, dump=True, desc=(
        "Cycles more before a dependent instruction can use the value a CSR instruction read."
    ))
    csr_flush_stall: int = cfg_field(default=6, dump=True, desc=(
        "Cycles a write to a CSR whose write flushes the pipeline (fflags, frm, fcsr, "
        "sstatus, satp, mstatus: csr_regfile.sv) holds the issue, instead of csr_stall."
    ))
    mul_stall: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a multiply holds the issue on top of its own (its result shares the write-back "
        "port of the next instruction)."
    ))
    fp_comp_d_latency: int = cfg_field(default=3, dump=True, desc=(
        "Cycles more before an instruction can use the result of a double add / sub / mul / "
        "FMA (LAT_COMP_FP64 pipeline registers); independent instructions still issue."
    ))
    fp_comp_s_latency: int = cfg_field(default=2, dump=True, desc=(
        "Same for single precision (LAT_COMP_FP32)."
    ))
    fp_noncomp_latency: int = cfg_field(default=1, dump=True, desc=(
        "Same for the non-computational ops: sign injection, min / max, compares, classify, "
        "moves (LAT_NONCOMP)."
    ))
    fp_conv_latency: int = cfg_field(default=2, dump=True, desc=(
        "Same for the conversions (LAT_CONV)."
    ))
    fdivsqrt_d_cycles: int = cfg_field(default=18, dump=True, desc=(
        "Cycles a double divide / square root keeps the iterative unit of fpnew busy: the "
        "next one waits in the hold register of fpu_wrap, which holds the FPU ops meanwhile."
    ))
    fdivsqrt_s_cycles: int = cfg_field(default=11, dump=True, desc=(
        "Same for single precision."
    ))
    fdivsqrt_exact_cycles: int = cfg_field(default=6, dump=True, desc=(
        "Same for a divide / square root with an exact result (it ends early)."
    ))
    fdivsqrt_result_latency: int = cfg_field(default=3, dump=True, desc=(
        "Cycles more, after the divide / square root frees its unit, before an instruction "
        "can use its result (the output registers of fpnew)."
    ))
    lsu_outstanding: int = cfg_field(default=1, dump=True, desc=(
        "Number of data accesses in flight. 1 serialises an access answered with a "
        "latency with the next one."
    ))
    lsu_outstanding_loads: int = cfg_field(default=0, dump=True, desc=(
        "Number of the lsu_outstanding accesses which can be loads to an integer register "
        "(NrLoadBufEntries). 0: all of them."
    ))
