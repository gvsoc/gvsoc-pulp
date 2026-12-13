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

#include <algorithm>
#include "idma_legalizer.hpp"
#include "idma_be.hpp"



IdmaLegalizer::IdmaLegalizer(IdmaBackend *be, int width)
:   be(be), width(width)
{
    this->log2_width = 0;
    while ((1 << this->log2_width) < width)
    {
        this->log2_width++;
    }
}



void IdmaLegalizer::reset()
{
    this->r = Side();
    this->w = Side();
    this->req = nullptr;
    this->rm = nullptr;
    this->wm = nullptr;
    this->coupled = false;
    this->last_take_cycle = -1;
}



// Descriptor of one burst of one side (the RTL r_dp_req / w_dp_req fields):
// offset and tailer bound the valid bytes of the first and last beat,
// num_beats is the AXI AxLEN + 1 of the word-aligned burst.
IdmaSplit IdmaLegalizer::make_split(const Side &side, uint32_t num_bytes)
{
    IdmaSplit split;
    split.addr = side.addr;
    split.num_bytes = num_bytes;
    split.offset = side.addr & (this->width - 1);
    split.tailer = (num_bytes + split.offset) & (this->width - 1);
    split.shift = side.shift;
    split.num_beats = ((num_bytes + split.offset - 1) >> this->log2_width) + 1;
    split.is_single = split.num_beats == 1;
    split.last = side.length == num_bytes;
    split.super_last = split.last && this->req->super_last;
    split.decouple_aw = this->req->decouple_aw;
    split.req = this->req;
    return split;
}



// The RTL page splitter of a side reducing its burst length: 2^(offset +
// max_llen) bytes instead of the protocol page, capped at the 4 KiB AXI page.
uint64_t IdmaLegalizer::bytes_to_boundary(const Side &side, uint32_t manager_bytes,
    bool not_bursting)
{
    if (!side.reduce_len || not_bursting)
    {
        return manager_bytes;
    }
    int bits = std::min(this->log2_width + side.max_llen, 12);
    uint64_t page = (uint64_t)1 << bits;
    return std::min<uint64_t>(manager_bytes, page - (side.addr & (page - 1)));
}



bool IdmaLegalizer::sides_ready(int64_t now)
{
    // The read side: no address held back by the bus (the AR register), room
    // in the read datapath FIFO. The write side: room in its datapath and
    // last FIFOs and in the manager's address channel.
    bool r = this->rm == nullptr || (this->be->r_fifo.can_push(now) && !this->rm->ar_held());
    bool w = this->wm == nullptr || (this->be->w_fifo.can_push(now)
        && this->be->wlast.can_push(now) && this->wm->aw_ready());
    return r && w;
}



bool IdmaLegalizer::take_request(int64_t now, bool sides_ready)
{
    // The mid-end hands over at most one 1D request per cycle
    if (this->last_take_cycle == now)
    {
        return false;
    }

    // The write side of the previous requests may still hold as many splits as
    // its address FIFO, no more (2 on the RTL before iDMA 5fdba1b): on a protocol without an address channel the hardware only takes a
    // split when the word is written, so a request with several words is not
    // finished until its data is there. This is what costs one read latency
    // per line of an ND transfer into the TCDM. Measured on the RTL: an ND
    // transfer of one-word lines keeps three lines in flight (three read
    // addresses in a row, the next three once the first is written), and one
    // of 64-byte lines issues the next line's read before the previous line's
    // last beat.
    if (this->wm != nullptr && this->wm->aw_unissued() > this->wm->aw_depth())
    {
        return false;
    }

    // The RTL loads the next request only in a cycle where both sides are
    // ready (ready_o = r_done & w_done & r_ready_i & w_ready_i). While the bus
    // holds a read address back, its register (the AR fall-through register)
    // is full, and the next request waits; behind a crossbar which takes the
    // address late, the write side fills up meanwhile with the words of the
    // stalled burst, and the next line of an ND transfer then waits for its
    // data: a single line in flight instead of two.
    if (!sides_ready)
    {
        return false;
    }

    Idma1dReq *req = this->be->me->peek_1d(now);
    if (req == nullptr)
    {
        return false;
    }

    this->last_take_cycle = now;
    this->be->me->take_1d(now);

    if (req->length == 0)
    {
        // Zero-length requests are rejected by the back-end: answered in the
        // same cycle with an error response flagged last, without going
        // through the legalizer (idma_backend RejectZeroTransfers).
        this->be->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Rejecting zero-length request (src: 0x%lx, dst: 0x%lx)\n", req->src, req->dst);
        this->be->me->complete_1d(req, true);
        return true;
    }

    IdmaReadManager *rm = this->be->read_manager(req->src_prot);
    IdmaWriteManager *wm = this->be->write_manager(req->dst_prot);
    if (rm == nullptr || wm == nullptr)
    {
        this->be->trace.fatal("Unsupported protocol pair on this stream "
            "(src_prot: %d, dst_prot: %d, src: 0x%lx, dst: 0x%lx)\n",
            req->src_prot, req->dst_prot, req->src, req->dst);
        return true;
    }

    this->req = req;
    this->rm = rm;
    this->wm = wm;

    this->r.valid = true;
    this->r.addr = req->src;
    this->r.length = req->length;
    this->r.shift = req->src & (this->width - 1);
    this->r.reduce_len = req->src_reduce_len;
    this->r.max_llen = req->src_max_llen;

    // read_shift = src % width and write_shift = -(dst % width): with these
    // the byte at transfer offset n always sits in lane (n % width) of the
    // buffer, on both sides, whatever the two alignments
    this->w.valid = true;
    this->w.addr = req->dst;
    this->w.length = req->length;
    this->w.shift = (this->width - (req->dst & (this->width - 1))) & (this->width - 1);
    this->w.reduce_len = req->dst_reduce_len;
    this->w.max_llen = req->dst_max_llen;

    // The read and write machines run in lock-step unless software decoupled
    // them or one side does not burst (OBI / INIT), in which case the RTL
    // lets each side advance on its own.
    this->coupled = !req->decouple_rw && !rm->not_bursting() && !wm->not_bursting();

    if (!this->be->params.enable_compute)
    {
        // No compute engine: DMOPC operations are plain copies
        req->compute = IdmaComputeCfg();
    }
    if (req->compute.op != IDMA_COMPUTE_NONE)
    {
        this->setup_compute(req);
    }
    this->be->compute_track(req);

    this->be->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Taking request (src: 0x%lx, dst: 0x%lx, length: 0x%lx, src_prot: %d, dst_prot: %d, "
        "coupled: %d, super_last: %d)\n", req->src, req->dst, req->length, req->src_prot,
        req->dst_prot, this->coupled, req->super_last);

    return true;
}



// A compute transfer decouples both sides, the write side's length follows
// the operation's byte ratio (MX: 128 or 64 bytes per 33-byte block), and
// both addresses must be beat-aligned (the engine takes and gives whole
// beats)
void IdmaLegalizer::setup_compute(Idma1dReq *req)
{
    uint64_t in_bytes = 0, out_bytes = 0;
    switch (req->compute.op)
    {
        case IDMA_COMPUTE_MXQUANT: in_bytes = 128; out_bytes = 33; break;
        case IDMA_COMPUTE_MXQUANT_FP16: in_bytes = 64; out_bytes = 33; break;
        case IDMA_COMPUTE_MXDEQUANT: in_bytes = 33; out_bytes = 128; break;
        case IDMA_COMPUTE_MXDEQUANT_FP16: in_bytes = 33; out_bytes = 64; break;
        default: break;
    }
    if (in_bytes != 0)
    {
        if (req->length % in_bytes != 0)
        {
            this->be->trace.fatal("Compute transfer length 0x%lx not a multiple of %lu bytes\n",
                req->length, in_bytes);
        }
        this->w.length = req->length / in_bytes * out_bytes;
    }

    if ((req->src | req->dst) & (this->width - 1))
    {
        this->be->trace.fatal("Compute transfer not beat-aligned (src: 0x%lx, dst: 0x%lx)\n",
            req->src, req->dst);
    }

    this->coupled = false;
    req->decouple_rw = true;
    req->decouple_aw = true;
}



bool IdmaLegalizer::step(int64_t now)
{
    bool active = false;

    if (!this->r.valid && !this->w.valid)
    {
        // Idle: a request taken now produces its first split next cycle
        return this->take_request(now, this->sides_ready(now));
    }

    // A zero-length request queued behind the current one bypasses the
    // legalizer altogether in the RTL: it is rejected right away.
    Idma1dReq *next = this->be->me->peek_1d(now);
    if (next != nullptr && next->length == 0 && this->last_take_cycle != now)
    {
        this->last_take_cycle = now;
        this->be->me->take_1d(now);
        this->be->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Rejecting zero-length request (src: 0x%lx, dst: 0x%lx)\n", next->src, next->dst);
        this->be->me->complete_1d(next, true);
        active = true;
    }

    // The RTL flow control: r_ready = r_dp_req_in_ready & ar_ready,
    // w_ready = w_dp_req_in_ready & aw_ready & w_last_ready
    bool ready_before = this->sides_ready(now);
    bool r_ready = this->r.valid && this->be->r_fifo.can_push(now) && this->rm->ar_ready();
    bool w_ready = this->w.valid && this->be->w_fifo.can_push(now)
        && this->be->wlast.can_push(now) && this->wm->aw_ready();

    // Each side may go up to the next boundary its protocol imposes (the RTL
    // page splitter: 2^(offset + burst_len) for AXI, one word when not
    // bursting, 2^(offset + max_llen) when the transfer reduces the burst
    // length), and no further than the end of the transfer
    uint64_t r_bytes = 0;
    uint64_t w_bytes = 0;
    if (this->r.valid)
    {
        r_bytes = std::min<uint64_t>(this->r.length, this->bytes_to_boundary(this->r,
            this->rm->bytes_to_page_boundary(this->r.addr), this->rm->not_bursting()));
    }
    if (this->w.valid)
    {
        w_bytes = std::min<uint64_t>(this->w.length, this->bytes_to_boundary(this->w,
            this->wm->bytes_to_page_boundary(this->w.addr), this->wm->not_bursting()));
    }

    bool r_go, w_go;
    if (this->coupled)
    {
        // Both sides take the shorter burst and advance only together
        uint64_t bytes = std::min(r_bytes, w_bytes);
        r_bytes = bytes;
        w_bytes = bytes;
        r_go = w_go = r_ready && w_ready;
    }
    else
    {
        r_go = r_ready;
        w_go = w_ready;
    }

    if (r_go)
    {
        IdmaSplit split = this->make_split(this->r, r_bytes);
        this->be->trace.msg(vp::Trace::LEVEL_TRACE,
            "Read split (addr: 0x%lx, size: 0x%x, beats: %d, offset: %d, tailer: %d, shift: %d)\n",
            split.addr, split.num_bytes, split.num_beats, split.offset, split.tailer, split.shift);
        void *token = this->rm->issue_ar(split);
        this->be->r_fifo.push({split, this->rm, token}, now);
        this->r.addr += r_bytes;
        this->r.length -= r_bytes;
        this->r.valid = this->r.length != 0;
        active = true;
    }

    if (w_go)
    {
        IdmaSplit split = this->make_split(this->w, w_bytes);
        this->be->trace.msg(vp::Trace::LEVEL_TRACE,
            "Write split (addr: 0x%lx, size: 0x%x, beats: %d, offset: %d, tailer: %d, shift: %d, "
            "last: %d)\n", split.addr, split.num_bytes, split.num_beats, split.offset,
            split.tailer, split.shift, split.last);
        this->be->w_fifo.push({split, this->wm}, now);
        this->be->wlast.push({this->req, split.last}, now);
        this->wm->issue_aw(split);
        this->w.addr += w_bytes;
        this->w.length -= w_bytes;
        this->w.valid = this->w.length != 0;
        active = true;
    }

    if (!this->r.valid && !this->w.valid)
    {
        // Last split: the next request is taken in the same cycle
        this->req = nullptr;
        this->take_request(now, ready_before);
    }

    return active;
}
