/*
 * Copyright (C) 2026 ETH Zurich and University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Authors: Germain Haugou (germain.haugou@gmail.com)
 */

/*
 * PULP axi_llc (v0.3.0): a timing model of its tags, the data staying in the memories behind
 * (see axi_llc.py). Every access is synchronous: the LLC adds its cycles to the latency of
 * the request, from the state of its tags at the cycle the request reaches it.
 */

#include <vector>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/debug_mem.hpp>
#include <ips/pulp/axi_llc/axi_llc/axi_llc_config.hpp>

// Registers, 64 bits each, accessed as two 32-bit halves or whole (axi_llc_reg_pkg.sv)
#define LLC_CFG_SPM      0x00
#define LLC_CFG_FLUSH    0x08
#define LLC_COMMIT_CFG   0x10
#define LLC_FLUSHED      0x18
#define LLC_BIST_OUT     0x20
#define LLC_SET_ASSO     0x28
#define LLC_NUM_LINES    0x30
#define LLC_NUM_BLOCKS   0x38
#define LLC_VERSION      0x40
#define LLC_BIST_STATUS  0x48
#define LLC_REGS_SIZE    0x50

class AxiLlc : public vp::Component, public vp::DebugMemIf
{
public:
    AxiLlc(vp::ComponentConf &config);

    AxiLlcConfig cfg;

    void reset(bool active) override;

    // Backdoor debug accesses: the memories behind hold the current data
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size, bool is_write) override;

private:
    struct Line
    {
        uint64_t tag;
        bool valid;
        bool dirty;
        // Cycle its refill is over
        int64_t ready;
    };

    static vp::IoReqStatus input_req(vp::Block *__this, vp::IoReq *req);
    static vp::IoReqStatus spm_req(vp::Block *__this, vp::IoReq *req);
    static vp::IoReqStatus regs_req(vp::Block *__this, vp::IoReq *req);
    // The memories behind are synchronous: never called
    static void out_retry(vp::Block *__this, vp::IoRetryChannel channel) {}
    static vp::IoRespAck out_resp(vp::Block *__this, vp::IoReq *req) { return vp::IO_RESP_ACCEPTED; }

    // Applies the end of the flush, if it is over at cycle `now`
    void update(int64_t now);
    // Cycles an access arriving at `now` waits for the end of a flush (the port is isolated)
    int64_t isolation(int64_t now);
    void commit(int64_t now);
    // The lookup of one line of a cached access at cycle `now`: its cycles over a hit
    int64_t access_line(uint64_t addr, bool is_write, int64_t now);
    // The way the eviction box gives to a miss of set `index` at cycle `now`, and the cycles
    // it waits for it
    int evict_way(int index, int64_t now, int64_t *wait);
    uint64_t reg_read(uint64_t offset);
    void reg_write(uint64_t offset, uint64_t value);
    Line &line(int way, int index) { return this->tags[way * this->cfg.lines + index]; }

    vp::Trace trace;
    vp::IoSlave input_itf{&AxiLlc::input_req};
    vp::IoSlave spm_input_itf{&AxiLlc::spm_req};
    vp::IoSlave regs_itf{&AxiLlc::regs_req};
    vp::IoMaster dram_itf{&AxiLlc::out_retry, &AxiLlc::out_resp};
    vp::IoMaster spm_itf{&AxiLlc::out_retry, &AxiLlc::out_resp};

    uint64_t ways_mask;
    int line_shift;
    uint64_t way_size;
    std::vector<Line> tags;

    // Registers
    uint64_t cfg_spm;
    uint64_t cfg_flush;
    uint64_t flushed;
    // The SPM ways in effect, CfgSpm of the last commit
    uint64_t spm_lock;
    // End of the flush in progress, its state applied by update()
    bool flushing;
    int64_t flush_end;
    // The one-hot pointer of the eviction box: way `ptr` at cycle `ptr_cycle`, then one way
    // down every cycle
    int ptr;
    int64_t ptr_cycle;
    // The cached accesses are served in order: cycle the next one can start
    int64_t busy_until;
    // Cycle the atomics unit in front of the LLC is free
    int64_t amo_busy_until;

    // The atomics unit, for an access arriving at `now`: reports its cycles as the duration
    // of an AMO (not of an LR or an SC)
    void atomics(vp::IoReq *req, int64_t now);
};

AxiLlc::AxiLlc(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->input_itf);
    this->new_slave_port("spm_input", &this->spm_input_itf);
    this->new_slave_port("regs", &this->regs_itf);
    this->new_master_port("dram", &this->dram_itf);
    this->new_master_port("spm", &this->spm_itf);

    this->ways_mask = this->cfg.ways >= 64 ? ~0ULL : (1ULL << this->cfg.ways) - 1;
    this->line_shift = __builtin_ctzll(this->cfg.line_size);
    this->way_size = (uint64_t)this->cfg.lines * this->cfg.line_size;
    this->tags.resize(this->cfg.ways * this->cfg.lines);
    this->reset(true);
}

void AxiLlc::reset(bool active)
{
    if (active)
    {
        for (Line &line : this->tags)
        {
            line.valid = false;
            line.dirty = false;
            line.ready = 0;
        }
        this->busy_until = 0;
        this->amo_busy_until = 0;
        this->cfg_spm = this->cfg.reset_spm & this->ways_mask;
        this->cfg_flush = 0;
        this->flushed = this->cfg_spm;
        this->spm_lock = this->cfg_spm;
        this->flushing = false;
        this->flush_end = 0;
        this->ptr = 0;
        this->ptr_cycle = 0;
    }
}

void AxiLlc::update(int64_t now)
{
    if (this->flushing && now >= this->flush_end)
    {
        this->flushing = false;
        this->cfg_flush = 0;
        this->flushed = this->spm_lock;
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Flush done (flushed: 0x%lx)\n", this->flushed);
    }
}

int64_t AxiLlc::isolation(int64_t now)
{
    this->update(now);
    return this->flushing && this->flush_end > now ? this->flush_end - now : 0;
}

void AxiLlc::commit(int64_t now)
{
    // A commit while a flush is in progress is taken once it is over
    int64_t start = std::max(now, this->flushing ? this->flush_end : now) + this->cfg.commit_cycles;
    this->update(start);

    this->spm_lock = this->cfg_spm;
    uint64_t to_flush = (this->cfg_flush | this->cfg_spm) & ~this->flushed & this->ways_mask;
    // The ways are flushed one after the other, from way 0, a descriptor per line through the
    // tag lookup (flush_way_cycles a way). A dirty line goes to the eviction unit, busy
    // flush_dirty_cycles with it: the next dirty line waits for it, the walk with it. A way is
    // over once its last eviction is (axi_llc_config.sv, FsmWaitFlush).
    int64_t cycles = 0;
    for (int way = 0; way < this->cfg.ways; way++)
    {
        if (!((to_flush >> way) & 1)) continue;

        int64_t stall = 0;
        int64_t evict_free = 0;
        for (int index = 0; index < this->cfg.lines; index++)
        {
            Line &line = this->line(way, index);
            if (line.valid && line.dirty)
            {
                int64_t walk = (int64_t)index * this->cfg.flush_way_cycles / this->cfg.lines + stall;
                int64_t start = std::max(walk, evict_free);
                stall += start - walk;
                evict_free = start + this->cfg.flush_dirty_cycles;
            }
            line.valid = false;
            line.dirty = false;
        }
        cycles += std::max((int64_t)this->cfg.flush_way_cycles + stall, evict_free);
    }

    this->flushing = true;
    this->flush_end = start + cycles;
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Commit (spm: 0x%lx, to_flush: 0x%lx, end: %ld)\n",
        this->cfg_spm, to_flush, this->flush_end);
}

int AxiLlc::evict_way(int index, int64_t now, int64_t *wait)
{
    int nb_ways = this->cfg.ways;
    uint64_t occupied = this->spm_lock;
    for (int way = 0; way < nb_ways; way++)
    {
        if (this->line(way, index).valid) occupied |= 1ULL << way;
    }
    bool full = occupied == this->ways_mask;
    if ((this->spm_lock & this->ways_mask) == this->ways_mask)
    {
        this->trace.fatal("Miss with no cache way (spm: 0x%lx, flushed: 0x%lx)\n",
            this->spm_lock, this->flushed);
        *wait = 0;
        return 0;
    }

    int64_t elapsed = now > this->ptr_cycle ? now - this->ptr_cycle : 0;
    int ptr = (int)((((int64_t)this->ptr - elapsed) % nb_ways + nb_ways) % nb_ways);
    int64_t cycles = 0;
    // A free cache way if there is one, else any cache way
    while (full ? (this->spm_lock >> ptr) & 1 : (occupied >> ptr) & 1)
    {
        ptr = ptr == 0 ? nb_ways - 1 : ptr - 1;
        cycles++;
    }
    // The pointer holds during the cycle of its grant
    this->ptr = ptr;
    this->ptr_cycle = now + cycles + 1;
    *wait = cycles;
    return ptr;
}

int64_t AxiLlc::access_line(uint64_t addr, bool is_write, int64_t now)
{
    int index = (addr >> this->line_shift) & (this->cfg.lines - 1);
    uint64_t tag = addr >> this->line_shift;

    for (int way = 0; way < this->cfg.ways; way++)
    {
        if ((this->spm_lock >> way) & 1) continue;
        Line &line = this->line(way, index);
        if (line.valid && line.tag == tag)
        {
            line.dirty |= is_write;
            // A line still being refilled: the access waits for it, and the next ones with it
            int64_t wait = line.ready > now ? line.ready - now : 0;
            this->busy_until = std::max(this->busy_until, now + wait);
            this->trace.msg(vp::Trace::LEVEL_TRACE, "Hit (addr: 0x%lx, way: %d, index: %d, "
                "wait: %ld)\n", addr, way, index, wait);
            return wait;
        }
    }

    int64_t wait;
    int way = this->evict_way(index, now, &wait);
    Line &line = this->line(way, index);
    int64_t cycles = wait + this->cfg.miss_latency;
    bool evict = line.valid && line.dirty;
    if (evict)
    {
        cycles += this->cfg.evict_latency;
    }
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Miss (addr: 0x%lx, way: %d, index: %d, wait: %ld, "
        "evict: %d)\n", addr, way, index, wait, evict);
    line.tag = tag;
    line.valid = true;
    line.dirty = is_write;
    line.ready = now + this->cfg.fill_cycles;
    return cycles;
}

void AxiLlc::atomics(vp::IoReq *req, int64_t now)
{
    vp::IoReqOpcode opcode = req->get_opcode();
    if (opcode == vp::READ || opcode == vp::WRITE || opcode == vp::LR || opcode == vp::SC)
    {
        return;
    }
    int64_t start = std::max(now, this->amo_busy_until);
    this->amo_busy_until = start + this->cfg.amo_occupancy;
    req->set_duration(start - now + this->cfg.amo_latency);
}

vp::IoReqStatus AxiLlc::input_req(vp::Block *__this, vp::IoReq *req)
{
    AxiLlc *_this = (AxiLlc *)__this;
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    bool is_write = req->get_opcode() != vp::READ;
    int64_t now = _this->clock.get_cycles() + req->get_latency();

    int64_t latency = _this->isolation(now);
    // The cycles from `now` on, once out of the isolation
    int64_t isolation = latency;
    now += latency;

    // All ways flushed: the bypass. The access is past the end of any flush, which leaves
    // Flushed equal to the SPM ways of the last commit
    if (_this->spm_lock != _this->ways_mask && size > 0)
    {
        // In order, after the accesses before it
        if (_this->busy_until > now)
        {
            latency += _this->busy_until - now;
        }
        latency += is_write ? _this->cfg.write_hit_latency : _this->cfg.read_hit_latency;
        uint64_t first = addr >> _this->line_shift;
        uint64_t last = (addr + size - 1) >> _this->line_shift;
        for (uint64_t line = first; line <= last; line++)
        {
            latency += _this->access_line(line << _this->line_shift, is_write,
                now + latency - isolation);
        }
    }

    req->set_addr(addr - _this->cfg.cached_base);
    vp::IoReqStatus status = _this->dram_itf.req(req);
    _this->atomics(req, now + latency - isolation);
    req->inc_latency(latency);
    return status;
}

vp::IoReqStatus AxiLlc::spm_req(vp::Block *__this, vp::IoReq *req)
{
    AxiLlc *_this = (AxiLlc *)__this;
    uint64_t addr = req->get_addr() - _this->cfg.spm_base;
    uint64_t size = req->get_size();
    int64_t now = _this->clock.get_cycles() + req->get_latency();

    int64_t latency = _this->isolation(now);

    // The SPM of a way configured as cache does not answer
    uint64_t first = addr / _this->way_size;
    uint64_t last = (addr + (size ? size - 1 : 0)) / _this->way_size;
    for (uint64_t way = first; way <= last; way++)
    {
        if (way >= (uint64_t)_this->cfg.ways || !((_this->spm_lock >> way) & 1))
        {
            _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Access to the SPM of a cache way (addr: "
                "0x%lx, size: 0x%lx)\n", addr, size);
            req->inc_latency(latency);
            req->set_resp_status(vp::IO_RESP_INVALID);
            return vp::IO_REQ_DONE;
        }
    }

    req->set_addr(addr);
    vp::IoReqStatus status = _this->spm_itf.req(req);
    _this->atomics(req, now + latency);
    req->inc_latency(latency);
    return status;
}

static vp::DebugMemIf *downstream_debug_mem(vp::IoMaster &itf)
{
    std::vector<vp::SlavePort *> finals = itf.get_final_ports();
    if (finals.empty() || finals[0]->get_owner() == nullptr)
    {
        return nullptr;
    }
    return finals[0]->get_owner()->debug_mem_if();
}

int AxiLlc::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size, bool is_write)
{
    vp::IoMaster *itf;
    uint64_t offset;
    if (addr >= this->cfg.cached_base && addr + size <= this->cfg.cached_base + this->cfg.cached_size)
    {
        itf = &this->dram_itf;
        offset = addr - this->cfg.cached_base;
    }
    else if (addr >= this->cfg.spm_base &&
        addr + size <= this->cfg.spm_base + this->cfg.ways * this->way_size)
    {
        itf = &this->spm_itf;
        offset = addr - this->cfg.spm_base;
    }
    else
    {
        return -1;
    }

    vp::DebugMemIf *child = downstream_debug_mem(*itf);
    if (child == nullptr)
    {
        return -1;
    }
    return child->debug_mem_access(offset, data, size, is_write);
}

uint64_t AxiLlc::reg_read(uint64_t offset)
{
    switch (offset)
    {
        case LLC_CFG_SPM:     return this->cfg_spm;
        case LLC_CFG_FLUSH:   return this->cfg_flush;
        // The FSM clears it as soon as it takes the commit
        case LLC_COMMIT_CFG:  return 0;
        case LLC_FLUSHED:     return this->flushed;
        case LLC_BIST_OUT:    return 0;
        case LLC_SET_ASSO:    return this->cfg.ways;
        case LLC_NUM_LINES:   return this->cfg.lines;
        case LLC_NUM_BLOCKS:  return this->cfg.line_size / 8;
        case LLC_VERSION:     return this->cfg.version;
        case LLC_BIST_STATUS: return 1;
        default:              return 0;
    }
}

void AxiLlc::reg_write(uint64_t offset, uint64_t value)
{
    switch (offset)
    {
        // Only taken while the LLC is idle
        case LLC_CFG_SPM:
            if (!this->flushing) this->cfg_spm = value & this->ways_mask;
            break;
        case LLC_CFG_FLUSH:
            if (!this->flushing) this->cfg_flush = value & this->ways_mask;
            break;
        default:
            break;
    }
}

vp::IoReqStatus AxiLlc::regs_req(vp::Block *__this, vp::IoReq *req)
{
    AxiLlc *_this = (AxiLlc *)__this;
    uint64_t offset = req->get_addr();
    uint64_t size = req->get_size();
    bool is_write = req->get_is_write();
    uint8_t *data = req->get_data();
    int64_t now = _this->clock.get_cycles() + req->get_latency();

    if ((size != 4 && size != 8) || (offset & (size - 1)) != 0 || offset + size > LLC_REGS_SIZE)
    {
        _this->trace.warning("Invalid access (offset: 0x%lx, size: 0x%lx)\n", offset, size);
        req->set_resp_status(vp::IO_RESP_INVALID);
        return vp::IO_REQ_DONE;
    }

    _this->update(now);

    uint64_t reg = offset & ~7ULL;
    int shift = (offset & 4) * 8;
    uint64_t mask = size == 8 ? ~0ULL : 0xffffffffULL << shift;

    if (is_write)
    {
        uint64_t value = size == 8 ? *(uint64_t *)data : (uint64_t)*(uint32_t *)data << shift;
        _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Register write (offset: 0x%lx, value: 0x%lx)\n",
            offset, value >> shift);
        if (reg == LLC_COMMIT_CFG)
        {
            if (value & mask & 1) _this->commit(now);
        }
        else
        {
            _this->reg_write(reg, (_this->reg_read(reg) & ~mask) | (value & mask));
        }
    }
    else
    {
        uint64_t value = _this->reg_read(reg);
        if (size == 8)
        {
            *(uint64_t *)data = value;
        }
        else
        {
            *(uint32_t *)data = value >> shift;
        }
    }

    return vp::IO_REQ_DONE;
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new AxiLlc(config);
}
