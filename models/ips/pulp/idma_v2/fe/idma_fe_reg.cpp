/*
 * Copyright (C) 2024 ETH Zurich and University of Bologna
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
 * Authors: Germain Haugou, ETH Zurich (germain.haugou@iis.ee.ethz.ch)
 */

#include <vp/vp.hpp>
#include "idma_fe_reg.hpp"



IDmaFeReg::IDmaFeReg(vp::Component *idma, IdmaTransferConsumer *me)
    : Block(idma, "fe"),
    src(*this, "src", 32),
    dst(*this, "dst", 32),
    length(*this, "length", 32),
    src_stride(*this, "src_stride", 32),
    dst_stride(*this, "dst_stride", 32),
    reps(*this, "reps", 32),
    next_transfer_id(*this, "next_transfer_id", 32, true, 1),
    completed_id(*this, "completed_id", 32, true, 0),
    do_transfer_grant(*this, "do_transfer_grant", 1),
    trace_busy(*this, "busy", 1, vp::SignalCommon::ResetKind::HighZ),
    trace_src(*this, "src", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_dst(*this, "dst", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_length(*this, "length", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_src_stride(*this, "src_stride", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_dst_stride(*this, "dst_stride", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_reps(*this, "reps", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_id(*this, "id", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_done(*this, "done", 32, vp::SignalCommon::ResetKind::HighZ),
    trace_irq(*this, "irq", 1, vp::SignalCommon::ResetKind::HighZ)
{
    // Middle-end will be used later for interaction
    this->me = me;

    // Declare our own trace so that we can individually activate traces
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    // v2 IoSlave is constructed with its req method, so no set_req_meth call.
    idma->new_slave_port("input", &this->input_itf, this);

    idma->new_master_port("irq", &this->irq_itf, this);
}



vp::IoReqStatus IDmaFeReg::req(vp::Block *__this, vp::IoReq *req)
{
    IDmaFeReg *_this = (IDmaFeReg *)__this;

    if (req->get_size() != 4)
    {
        req->set_resp_status(vp::IO_RESP_INVALID);
        return vp::IO_REQ_DONE;
    }

    uint32_t value = *(uint32_t *)req->get_data();

    switch (req->get_addr())
    {
        case 0x08:
            break;

        case 0x10:
        {
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Trigger transfer\n");
            // A zero-size (or zero-rep 2D) transfer moves no data and needs no
            // mid-end slot, so it always completes immediately. Any other
            // transfer needs the mid-end to accept it; if it cannot right now,
            // back-pressure the trigger (return DENIED) and re-send it via
            // retry() once the mid-end is ready. This mirrors the HW register
            // frontend, whose next_id read stalls until the backend grants, so
            // the transfer queue can never silently overflow.
            bool zero_size = _this->length.get() == 0 || _this->reps.get() == 0;
            if (!zero_size && !_this->me->can_accept_transfer())
            {
                _this->trace.msg(vp::Trace::LEVEL_TRACE,
                    "Middle-end not ready, back-pressuring trigger\n");
                _this->do_transfer_grant.set(true);   // retry pending
                return vp::IO_REQ_DENIED;
            }
            *(uint32_t *)req->get_data() = _this->enqueue_copy();
            break;
        }

        case 0x18:
            *(uint32_t *)req->get_data() = _this->completed_id.get();
            break;

        case 0xd0:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received dst address (addr: 0x%llx)\n",
                value);
            _this->dst.set(value);
            break;
        case 0xd8:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received src address (addr: 0x%llx)\n",
                value);
            _this->src.set(value);
            break;
        case 0xe0:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received length (length: 0x%lx)\n", value);
            _this->length.set(value);
            break;
        case 0xe8:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received destination stride (stride: 0x%lx)\n",
                value);
            _this->dst_stride.set(value);
            break;
        case 0xf0:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received source stride (stride: 0x%lx)\n",
                value);
            _this->src_stride.set(value);
            break;
        case 0xf8:
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received number of repetition (reps: 0x%lx)\n",
                value);
            _this->reps.set(value);
            break;
    }

    req->set_resp_status(vp::IO_RESP_OK);
    return vp::IO_REQ_DONE;
}



uint32_t IDmaFeReg::enqueue_copy()
{
    // Allocate transfer ID
    uint32_t transfer_id = this->next_transfer_id.get();
    this->next_transfer_id.set(transfer_id + 1);

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Allocated transfer ID (id: %d)\n", transfer_id);

    // Allocate a new transfer and fill it from registers
    IdmaTransfer *transfer = new IdmaTransfer();
    transfer->src = this->src.get();
    transfer->dst = this->dst.get();
    transfer->size = this->length.get();
    transfer->src_stride = this->src_stride.get();
    transfer->dst_stride = this->dst_stride.get();
    transfer->reps = this->reps.get();
    transfer->config = 1 << 1;

    this->trace_src.set_and_release(this->src.get());
    this->trace_dst.set_and_release(this->dst.get());
    this->trace_length.set_and_release(this->length.get());
    this->trace_src_stride.set_and_release(this->src_stride.get());
    this->trace_dst_stride.set_and_release(this->dst_stride.get());
    this->trace_reps.set_and_release(this->reps.get());
    this->trace_id.set_and_release(transfer_id);
    this->trace_busy = true;

    this->trace.msg(vp::Trace::LEVEL_INFO, "Enqueuing transfer (id: %d, src: %llx, dst: %llx, "
        "size: %llx, src_stride: %llx, dst_stride: %llx, reps: %llx, config: %llx)\n",
        transfer_id, transfer->src, transfer->dst, transfer->size, transfer->src_stride,
        transfer->dst_stride, transfer->reps, transfer->config);

    // In case size is 0 or reps is 0 with 2d transfer, directly terminate the
    // transfer: there is just no data to move.
    if (this->length == 0 || ((transfer->config >> 1) & 1) && transfer->reps == 0)
    {
        this->ack_transfer(transfer);
        return transfer_id;
    }

    // The caller only reaches here once the mid-end has been checked to accept
    // (non-accepting triggers are back-pressured with IO_REQ_DENIED instead).
    this->me->enqueue_transfer(transfer);

    return transfer_id;
}



// Called by middle-end when a transfer is done
void IDmaFeReg::ack_transfer(IdmaTransfer *transfer)
{
    this->completed_id.inc(1);
    this->trace_done.set_and_release(this->completed_id.get());
    delete transfer;

    if (this->completed_id == this->next_transfer_id - 1)
    {
        this->trace_busy = false;
    }

    this->trace_irq.set_and_release(true);
    if (this->irq_itf.is_bound())
    {
        this->irq_itf.sync(true);
    }
}



// Called by middle-end when something has been updated to check if we must take any action
void IDmaFeReg::update()
{
    // If a trigger was back-pressured (DENIED) and the middle-end can now
    // accept, re-send it: retry() re-submits the held trigger request
    // synchronously, so req() runs again and this time enqueues it.
    if (this->do_transfer_grant.get() && this->me->can_accept_transfer())
    {
        this->do_transfer_grant.set(false);

        this->trace.msg(vp::Trace::LEVEL_TRACE, "Middle-end got ready, retrying trigger\n");

        this->input_itf.retry();
    }
}



void IDmaFeReg::reset(bool active)
{
}
