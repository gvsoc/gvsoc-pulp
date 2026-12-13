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

#pragma once

#include <deque>
#include <string>
#include <vector>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/signal.hpp>
#include "idma_manager.hpp"
#include "idma_be.hpp"
#include <ips/pulp/idma_v3/protocol_config/idma_axi_config.hpp>

/**
 * @brief AXI write manager (idma_axi_write + its AW channel, optionally the
 * idma_channel_coupler), an io_v2 beat master.
 *
 * - A split is one write burst. Without the coupler its AW is issued at
 *   once; with the RAW coupler (Spatz) it waits for the first response beat
 *   of a read burst (one credit per read burst whose request was not
 *   decoupled), and at most num_ax_in_flight AWs wait. By default io_v2 has
 *   no address phase: the address goes with the first data beat. With
 *   write_addr_ahead the issued AW is sent as an io_v2 address-only write
 *   request (data NULL, is_first, not is_last), in issue order; the first
 *   data beat of the burst waits until it is accepted, a denied one is
 *   re-sent on retry while the data of earlier bursts keeps flowing.
 * - Data beats: one per cycle when the buffer holds every byte the beat
 *   strobes; the beat covers the contiguous strobed run, carries
 *   is_first / is_last / burst_id and the same initiator for the whole
 *   burst; the target owns granted beats, a denied beat is held and re-sent
 *   on retry. Data is staged per burst so it lives until the burst ack.
 * - The burst ack (one data-less last beat, or an inline done on the last
 *   beat) is the B response: it retires the burst in the back-end.
 */
class IdmaAxiWrite : public vp::Block, public IdmaWriteManager
{
public:
    /// @param top              Owning component; the master port is created on
    ///                         it under @p itf_name.
    /// @param itf_name         Port and block name (axi_write).
    /// @param be               Back-end the data beats are popped from.
    /// @param params           Back-end parameters: the data path width (the
    ///                         beat size), num_ax_in_flight (depth of the
    ///                         coupler's AW store), meta_fifo_depth (bursts
    ///                         alive from AW to B, 0 derives it from
    ///                         num_ax_in_flight) and raw_coupling (insert the
    ///                         read/write channel coupler).
    /// @param cfg              AXI parameters (burst length).
    IdmaAxiWrite(vp::Component *top, std::string itf_name, IdmaBackend *be,
        const IdmaBackendParams &params, const IdmaAxiConfig &cfg);

    /// Hardware reset: frees every burst context and held beat.
    void reset(bool active) override;

    // IdmaWriteManager (see idma_manager.hpp)
    int protocol() override { return IDMA_PROT_AXI; }
    bool not_bursting() override { return false; }
    uint32_t bytes_to_page_boundary(uint64_t addr) override;
    bool aw_ready() override;
    void issue_aw(const IdmaSplit &split) override;
    bool tick(int64_t now) override;
    void on_read_first_beat() override;
    bool busy() override;

    /// The bus master, for a component binding it to one of its own blocks.
    vp::IoMaster &master() { return this->bus; }

    /// Handshakes since reset, for performance counters: AW (the first beat
    /// of a burst), bytes of the accepted bursts, W beats and their bytes, B.
    uint64_t perf_aw_done = 0;
    uint64_t perf_aw_bytes = 0;
    uint64_t perf_w_done = 0;
    uint64_t perf_w_bytes = 0;
    uint64_t perf_b_done = 0;

private:
    /// One write burst, alive from its AW to its response.
    struct WriteCtx
    {
        /// Staged data of the burst, one bus word per beat; the data beats
        /// point into it, so it lives until the burst is acknowledged.
        std::vector<uint8_t> stage;
        /// Byte strobe of the staged data, for the beats a compute operation
        /// masks (transpose edge tiles).
        std::vector<uint8_t> strb;
        /// Index in the pool, reported as burst_id.
        int slot = 0;
        bool in_use = false;
        /// AW sent (always true without the coupler).
        bool aw_issued = false;
        /// write_addr_ahead: the address-only write request of the burst
        /// (owned here, the target keeps no pointer to it), its user bytes,
        /// and whether the bus accepted it (always true without
        /// write_addr_ahead).
        vp::IoReq aw_req;
        std::vector<uint8_t> aw_user;
        bool aw_accepted = false;
        /// Address of the burst and its user bits (AWUSER).
        uint64_t addr = 0;
        uint64_t user = 0;
        /// Beats sent so far and beats of the burst.
        int beats_sent = 0;
        int num_beats = 0;
        /// A beat of the burst was refused inline as invalid.
        bool error = false;
    };

    /// Bus retry: re-sends the held data beat.
    static void retry_meth(vp::Block *__this, vp::IoRetryChannel channel);
    /// Burst acknowledgement (the data-less last beat, B channel).
    static vp::IoRespAck resp_meth(vp::Block *__this, vp::IoReq *req);

    /// The AW of this burst is issued: with write_addr_ahead, send its
    /// address-only write request, after the ones still held.
    void aw_sent(WriteCtx *ctx);
    /// Send the address-only write request of a burst; returns false when
    /// the bus denied it.
    bool send_aw(WriteCtx *ctx);
    /// Send a prepared beat; returns false when the bus denied it.
    bool send_beat(vp::IoReq *beat);
    /// The burst of this context is acknowledged.
    void complete(WriteCtx *ctx, vp::IoRespStatus status);

    IdmaBackend *be;
    vp::Trace trace;
    /// The io_v2 beat master (AW + W + B).
    vp::IoMaster bus;
    /// Send the address of each write burst ahead of its data, as an io_v2
    /// address-only write request (IdmaAxiConfig::write_addr_ahead).
    bool write_addr_ahead;
    /// Address-only write requests refused by the bus, in issue order,
    /// re-sent on retry.
    std::deque<WriteCtx *> aw_held;
    /// Pool of size-0 requests the beats are taken from, with user_width
    /// user bytes.
    vp::IoReqAllocator *req_allocator;
    /// Bytes of AXI user bits on the AW (IdmaAxiConfig::user_width).
    int user_width;

    /// Data path width in bytes.
    int width;
    /// Boundary a burst may not cross, in bytes.
    uint64_t page_size;
    /// Depth of the coupler's AW store.
    int num_ax_in_flight;
    /// The read/write channel coupler is present.
    bool raw_coupling;

    /// Burst contexts and the free ones.
    std::vector<WriteCtx> ctxs;
    std::vector<WriteCtx *> free_ctxs;
    /// Bursts in issue order whose data beats are not all sent.
    std::deque<WriteCtx *> data_queue;
    /// Coupler: AWs waiting for a read credit, and unused credits.
    std::deque<WriteCtx *> aw_waiting;
    int aw_credits = 0;
    /// Data beat refused by the bus, re-sent on retry, and its burst.
    vp::IoReq *held_beat = nullptr;
    WriteCtx *held_ctx = nullptr;

    // GUI signals, high-Z when nothing happens. w_addr / w_size pulse on every
    // data beat the bus takes (w_last on the last one of a burst), w_wait is
    // up while the bus refuses a beat; b pulses with the slot of a burst when
    // it is acknowledged; burst[slot] holds the address of an outstanding
    // burst from the legalizer's split to its acknowledgement.
    vp::Signal<uint32_t> sig_w_addr;
    vp::Signal<uint32_t> sig_w_size;
    vp::Signal<bool> sig_w_last;
    vp::Signal<bool> sig_w_wait;
    bool w_waiting = false;
    vp::Signal<uint32_t> sig_b;
    std::vector<vp::Signal<uint32_t>> sig_burst;
};
