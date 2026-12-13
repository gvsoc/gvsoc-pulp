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

#include "idma_axi_write.hpp"



IdmaAxiWrite::IdmaAxiWrite(vp::Component *top, std::string itf_name, IdmaBackend *be,
    const IdmaBackendParams &params, const IdmaAxiConfig &cfg)
:   vp::Block(top, itf_name),
    be(be),
    bus(&IdmaAxiWrite::retry_meth, &IdmaAxiWrite::resp_meth),
    width(params.width),
    num_ax_in_flight(params.num_ax_in_flight),
    raw_coupling(params.raw_coupling),
    sig_w_addr(*this, "w_addr", 32, vp::SignalCommon::ResetKind::HighZ),
    sig_w_size(*this, "w_size", 8, vp::SignalCommon::ResetKind::HighZ),
    sig_w_last(*this, "w_last", 1, vp::SignalCommon::ResetKind::HighZ),
    sig_w_wait(*this, "w_wait", 1, vp::SignalCommon::ResetKind::HighZ),
    sig_b(*this, "b", 8, vp::SignalCommon::ResetKind::HighZ)
{
    top->new_master_port(itf_name, &this->bus, this);

    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->user_width = cfg.user_width;
    this->write_addr_ahead = cfg.write_addr_ahead;
    this->req_allocator = vp::IoReqAllocator::get(0, this->user_width);

    int log2_width = 0;
    while ((1 << log2_width) < this->width)
    {
        log2_width++;
    }
    int page_bits = log2_width + cfg.burst_len;
    if (page_bits > 12)
    {
        page_bits = 12;
    }
    this->page_size = (uint64_t)1 << page_bits;

    // A burst lives from its AW to its B: at most meta_fifo_depth of them
    // (the w_last FIFO bounds them), plus one for same-cycle recycling
    int nb_ctxs = (params.meta_fifo_depth > 0 ? params.meta_fifo_depth
        : params.num_ax_in_flight + 3) + 1;
    this->ctxs.resize(nb_ctxs);
    this->sig_burst.reserve(nb_ctxs);
    for (int i = 0; i < nb_ctxs; i++)
    {
        this->sig_burst.emplace_back(*this, "burst_" + std::to_string(i), 32,
            vp::SignalCommon::ResetKind::HighZ);
        this->ctxs[i].slot = i;
        this->ctxs[i].stage.resize(this->page_size + this->width);
        this->ctxs[i].strb.resize(this->page_size + this->width);
        this->ctxs[i].aw_user.resize(this->user_width);
    }
}



void IdmaAxiWrite::reset(bool active)
{
    if (active)
    {
        this->free_ctxs.clear();
        for (WriteCtx &ctx: this->ctxs)
        {
            ctx.in_use = false;
            this->free_ctxs.push_back(&ctx);
        }
        this->data_queue.clear();
        this->aw_waiting.clear();
        this->aw_held.clear();
        this->aw_credits = 0;
        if (this->held_beat != nullptr)
        {
            this->held_beat->free();
            this->held_beat = nullptr;
        }
        this->held_ctx = nullptr;
        this->w_waiting = false;
        this->perf_aw_done = 0;
        this->perf_aw_bytes = 0;
        this->perf_w_done = 0;
        this->perf_w_bytes = 0;
        this->perf_b_done = 0;
    }
}



uint32_t IdmaAxiWrite::bytes_to_page_boundary(uint64_t addr)
{
    return this->page_size - (addr & (this->page_size - 1));
}



// AW channel readiness as the legalizer sees it. io_v2 has no separate
// address phase (a write burst is its beats), so without the coupler an AW
// is never refused; with the coupler (idma_channel_coupler) the AW store of
// depth num_ax_in_flight holds the addresses waiting for a read credit.
bool IdmaAxiWrite::aw_ready()
{
    if (this->free_ctxs.empty())
    {
        return false;
    }
    // With the coupler the AW store holds num_ax_in_flight addresses waiting
    // for their read credit; without it the fall-through register never
    // blocks since io_v2 has no address phase to be refused
    if (this->raw_coupling)
    {
        return (int)this->aw_waiting.size() < this->num_ax_in_flight;
    }
    return true;
}



void IdmaAxiWrite::issue_aw(const IdmaSplit &split)
{
    WriteCtx *ctx = this->free_ctxs.back();
    this->free_ctxs.pop_back();
    ctx->in_use = true;
    ctx->beats_sent = 0;
    ctx->num_beats = split.num_beats;
    ctx->aw_issued = true;
    ctx->aw_accepted = !this->write_addr_ahead;
    ctx->error = false;
    ctx->addr = split.addr;
    ctx->user = split.req->user;

    if (this->raw_coupling && !split.decouple_aw)
    {
        // The AW leaves when a read burst delivered its first beat
        if (this->aw_credits > 0)
        {
            this->aw_credits--;
        }
        else
        {
            ctx->aw_issued = false;
            this->aw_waiting.push_back(ctx);
        }
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE,
        "Issuing write burst (slot: %d, addr: 0x%lx, beats: %d, aw_issued: %d)\n",
        ctx->slot, split.addr, split.num_beats, ctx->aw_issued);

    this->sig_burst[ctx->slot].set(split.addr);

    this->data_queue.push_back(ctx);

    if (ctx->aw_issued)
    {
        this->aw_sent(ctx);
    }
}


void IdmaAxiWrite::aw_sent(WriteCtx *ctx)
{
    if (!this->write_addr_ahead)
    {
        return;
    }
    // The addresses go out in issue order: behind the ones still held
    if (!this->aw_held.empty() || !this->send_aw(ctx))
    {
        this->aw_held.push_back(ctx);
    }
}



// AW handshake of an address-only write request. GRANTED: accepted, the
// target keeps no pointer to the request. DENIED: held, re-sent on retry.
// DONE: only legal as an inline error, the burst is then reported invalid.
bool IdmaAxiWrite::send_aw(WriteCtx *ctx)
{
    vp::IoReq *req = &ctx->aw_req;
    req->prepare();
    req->set_is_write(true);
    req->set_addr(ctx->addr);
    req->set_size((uint64_t)ctx->num_beats * this->width);
    req->set_data(NULL);
    req->is_first = true;
    req->is_last = false;
    req->burst_id = ctx->slot;
    req->initiator = ctx;
    req->set_user(NULL);
    if (this->user_width > 0)
    {
        for (int i = 0; i < this->user_width; i++)
        {
            ctx->aw_user[i] = i < 8 ? (uint8_t)(ctx->user >> (8 * i)) : 0;
        }
        req->set_user(ctx->aw_user.data());
    }
    req->set_resp_status(vp::IO_RESP_OK);

    vp::IoReqStatus status = this->bus.req(req);
    if (status == vp::IO_REQ_DENIED)
    {
        return false;
    }
    if (status == vp::IO_REQ_DONE)
    {
        if (req->get_resp_status() != vp::IO_RESP_INVALID)
        {
            this->trace.fatal("Write address answered inline without error (slot: %d, "
                "addr: 0x%lx)\n", ctx->slot, ctx->addr);
        }
        this->trace.force_warning("Invalid write address (slot: %d, addr: 0x%lx)\n",
            ctx->slot, ctx->addr);
        ctx->error = true;
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Write address accepted (slot: %d, addr: 0x%lx)\n",
        ctx->slot, ctx->addr);
    ctx->aw_accepted = true;
    return true;
}



// Coupler credit: the first response beat of a read burst releases one
// waiting AW, or is remembered for the next one (the RTL aw_to_send counter).
// The back-end calls this for every read burst not flagged decouple_aw.
void IdmaAxiWrite::on_read_first_beat()
{
    if (!this->raw_coupling)
    {
        return;
    }

    if (!this->aw_waiting.empty())
    {
        WriteCtx *ctx = this->aw_waiting.front();
        this->aw_waiting.pop_front();
        ctx->aw_issued = true;
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Coupled AW released (slot: %d)\n", ctx->slot);
        this->aw_sent(ctx);
        // The legalizer may have been waiting for the AW store
        this->be->wake();
    }
    else
    {
        this->aw_credits++;
    }
}



// W channel handshake. GRANTED: the target owns the beat (and frees it, or
// answers the burst later with one data-less ack). DENIED: w_ready low, the
// beat is held and re-sent from retry_meth. DONE: only legal on the last
// beat (inline burst ack) or as an inline error on any beat.
bool IdmaAxiWrite::send_beat(vp::IoReq *beat)
{
    WriteCtx *ctx = (WriteCtx *)beat->initiator;
    bool is_last = beat->is_last;
    bool is_first = beat->is_first;
    // A granted beat belongs to the target: read what is traced before
    uint64_t addr = beat->get_addr();
    uint64_t size = beat->get_size();

    vp::IoReqStatus status = this->bus.req(beat);

    if (status == vp::IO_REQ_DENIED)
    {
        this->held_beat = beat;
        this->held_ctx = ctx;
        this->w_waiting = true;
        this->sig_w_wait.set(true);
        return false;
    }

    if (this->w_waiting)
    {
        this->w_waiting = false;
        this->sig_w_wait.release();
    }
    this->sig_w_addr.set_and_release(addr);
    this->sig_w_size.set_and_release(size);
    if (is_first)
    {
        this->perf_aw_done++;
        this->perf_aw_bytes += (uint64_t)ctx->num_beats * this->width;
    }
    this->perf_w_done++;
    this->perf_w_bytes += size;
    if (is_last)
    {
        this->sig_w_last.set_and_release(true);
    }

    if (status == vp::IO_REQ_DONE)
    {
        // Inline burst ack on the last beat; an inline answer on another beat
        // is the target refusing it as invalid: keep sending the rest of the
        // burst so the pipeline drains, and report the error on the ack
        vp::IoRespStatus resp_status = beat->get_resp_status();
        if (!is_last && resp_status != vp::IO_RESP_INVALID)
        {
            this->trace.fatal("Non-last write beat answered inline (slot: %d, addr: 0x%lx)\n",
                ctx->slot, beat->get_addr());
        }
        if (resp_status == vp::IO_RESP_INVALID)
        {
            this->trace.force_warning("Invalid access during write beat (slot: %d, "
                "addr: 0x%lx)\n", ctx->slot, beat->get_addr());
            ctx->error = true;
        }
        beat->free();
        if (is_last)
        {
            this->complete(ctx, ctx->error ? vp::IO_RESP_INVALID : vp::IO_RESP_OK);
        }
    }

    return true;
}



// One data beat per cycle at most (idma_axi_write ready_to_write): the
// burst heading the data queue must have its AW issued, and the buffer
// must hold every byte the beat strobes. The beat covers the contiguous run
// of strobed bytes, its data aliasing the per-burst staging buffer, which
// lives until the burst is acknowledged.
bool IdmaAxiWrite::tick(int64_t now)
{
    if (this->held_beat != nullptr || this->data_queue.empty())
    {
        return false;
    }

    WriteCtx *ctx = this->data_queue.front();
    if (!ctx->aw_issued || !ctx->aw_accepted)
    {
        return false;
    }

    IdmaSplit *split;
    int beat_idx;
    IdmaBeatBytes bytes;
    if (!this->be->write_beat_ready(this, &split, &beat_idx, &bytes, now))
    {
        return false;
    }

    // The split lives in the back-end FIFO and goes away with its last beat
    uint64_t split_addr = split->addr;
    bool is_last = beat_idx == split->num_beats - 1;

    uint8_t *bus_word = ctx->stage.data() + beat_idx * this->width;
    uint8_t *strb = ctx->strb.data() + beat_idx * this->width;
    bool masked = this->be->write_beat_take(this, bus_word, now, strb);

    int first = bytes.first;
    int count = bytes.count;

    vp::IoReq *beat = this->req_allocator->alloc();
    beat->prepare();
    beat->set_is_write(true);
    beat->set_addr((split_addr & ~(uint64_t)(this->width - 1)) + beat_idx * this->width + first);
    beat->set_size(count);
    beat->set_data(bus_word + first);
    if (masked)
    {
        beat->set_strb(strb + first);
    }
    beat->is_first = beat_idx == 0;
    beat->is_last = is_last;
    if (this->user_width > 0)
    {
        // The request's user bits on the AW, i.e. the first beat; a pool
        // beat keeps the bytes of its last use, so the others are cleared.
        uint64_t user = beat->is_first ? split->req->user : 0;
        uint8_t *bytes = beat->get_user();
        for (int i = 0; i < this->user_width; i++)
        {
            bytes[i] = i < 8 ? (uint8_t)(user >> (8 * i)) : 0;
        }
    }
    beat->burst_id = ctx->slot;
    beat->initiator = ctx;
    beat->set_resp_status(vp::IO_RESP_OK);

    this->trace.msg(vp::Trace::LEVEL_TRACE,
        "Sending write beat (slot: %d, addr: 0x%lx, size: %d, first: %d, last: %d)\n",
        ctx->slot, beat->get_addr(), count, beat->is_first, is_last);

    this->traces.declare_access(beat->get_addr(), count, true);

    ctx->beats_sent++;
    if (is_last)
    {
        this->data_queue.pop_front();
    }

    this->send_beat(beat);

    return true;
}



void IdmaAxiWrite::retry_meth(vp::Block *__this, vp::IoRetryChannel channel)
{
    IdmaAxiWrite *_this = (IdmaAxiWrite *)__this;

    if (channel != vp::IO_RETRY_ANY && channel != vp::IO_RETRY_WRITE)
    {
        return;
    }

    bool progress = false;

    // The held data beat, then the held addresses: they are independent, a
    // refused address never stops the data of the bursts before it
    if (_this->held_beat != nullptr)
    {
        vp::IoReq *beat = _this->held_beat;
        _this->held_beat = nullptr;
        _this->held_ctx = nullptr;
        progress = _this->send_beat(beat);
    }

    while (!_this->aw_held.empty() && _this->send_aw(_this->aw_held.front()))
    {
        _this->aw_held.pop_front();
        progress = true;
    }

    if (progress)
    {
        // Next beat next cycle
        _this->be->wake();
    }
}



vp::IoRespAck IdmaAxiWrite::resp_meth(vp::Block *__this, vp::IoReq *ack)
{
    IdmaAxiWrite *_this = (IdmaAxiWrite *)__this;
    WriteCtx *ctx = (WriteCtx *)ack->initiator;

    if (!ack->is_last || ack->get_data() != NULL)
    {
        _this->trace.fatal("Malformed write burst ack (slot: %d, last: %d, data: %p)\n",
            ctx->slot, ack->is_last, ack->get_data());
    }

    vp::IoRespStatus status = ack->get_resp_status();
    ack->free();
    _this->complete(ctx, status);

    return vp::IO_RESP_ACCEPTED;
}



void IdmaAxiWrite::complete(WriteCtx *ctx, vp::IoRespStatus status)
{
    if (status == vp::IO_RESP_INVALID)
    {
        this->trace.force_warning("Write burst failed (slot: %d)\n", ctx->slot);
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Write burst acknowledged (slot: %d)\n", ctx->slot);

    ctx->in_use = false;
    this->sig_burst[ctx->slot].release();
    this->sig_b.set_and_release(ctx->slot);
    this->perf_b_done++;
    this->free_ctxs.push_back(ctx);

    this->be->write_burst_done(this, status == vp::IO_RESP_INVALID);
}



bool IdmaAxiWrite::busy()
{
    return this->free_ctxs.size() != this->ctxs.size();
}
