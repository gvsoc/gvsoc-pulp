// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com), spatz_tcdm_interco
//          Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it), MAGIA version
//
// HCI interconnect of the MAGIA tile (hw/tile/magia_hci_interconnect.sv,
// hci 2.6.3). Derived from the MAGIA TCDM interconnect (tcdm_interco.cpp).
//
// Structure of the RTL:
//
//   - narrow ports (hci_log_interconnect): per bank, round-robin among the
//     narrow masters that want the bank;
//   - wide ports (hci_router): an access spans several consecutive banks and
//     is granted only when it wins all of them in the same cycle;
//   - the wide leaves go through a binary tree of hci_arbiter
//     (magia_hci_arbiter_tree):
//
//         arbiter 1: DMA0 (high) against DMA1 (low)
//         arbiter 2: DMA2 (high) against DMA3 (low)
//         arbiter 3: winner of 1 (high) against winner of 2 (low)
//         arbiter 4: winner of 3 (high) against RedMulE (low)
//
//   - arbiter 0 puts the wide side (high) against the narrow one (low).
//
// One hci_arbiter, each cycle, for every bank:
//
//   1. The high side wins the bank if it wants it, otherwise the low side
//      gets it. invert_prio swaps the two sides.
//   2. A cycle where both sides want the same bank, on any bank, is a
//      conflict and moves a counter, which wraps at the denominator.
//   3. While the counter is in [numerator, denominator) and there is a
//      conflict, the high side is stopped on every bank, also where the low
//      side does not want the bank: that bank stays idle.
//   4. A denominator of 0 in ARB_CTRL means the default ratio
//      (magia_tile_pkg HCI_QOS_NUM / HCI_QOS_DEN, 1/2: on conflicts the two
//      sides alternate). A numerator of 0 gives a fixed priority.
//
// A bank the tree gives to a wide access is busy for the cycle, even when the
// access loses another of its banks and is not granted: the RTL drives the
// request to that bank anyway (hci_router_reorder ANDs the grants).
//
// Requests follow the deny/retry scheme of tcdm_interco.cpp: a request is
// DENIED on arrival and recorded (one bit per (input, bank) on the narrow
// side, address and size on the wide side). The arbiter is an event
// enqueued with no delay, so it runs after the events already scheduled in
// the cycle: it sees every request of the cycle, as the combinational
// arbiters of the RTL do, whatever order they came in. It calls retry() on
// the winners, which re-issue inline and are served by the IoV2Sync banks.
// A request that shows up after the arbiter already ran in this cycle only
// gets the banks still free.

#include <algorithm>
#include <memory>
#include <vector>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/debug_mem.hpp>
#include <pulp/chips/magia_common/hci_interconnect/hci_interconnect/magia_hci_interconnect_config.hpp>

// Pulse a GUI signal to `v` now (+`delay` sub-cycle offset) and back to high-Z
// one cycle later, so each bank access shows as a one-cycle marker in the GUI.
static inline void gui_pulse(vp::Signal<uint64_t> &s, uint64_t v,
                             int64_t delay, int64_t period)
{
    s.set(v, (int64_t)0, delay);
    s.release(0, delay + period);
}


class MagiaHciInterconnect;

// Bit set of a fixed number of bits, one per master or one per bank.
class Mask
{
public:
    void resize(int nb_bits)
    {
        this->nb_bits = nb_bits;
        this->words.assign((nb_bits + 63) / 64, 0);
    }
    void clear() { std::fill(this->words.begin(), this->words.end(), 0); }
    void set(int bit) { this->words[bit >> 6] |= 1ULL << (bit & 63); }
    void reset(int bit) { this->words[bit >> 6] &= ~(1ULL << (bit & 63)); }
    bool test(int bit) const { return (this->words[bit >> 6] >> (bit & 63)) & 1; }
    bool any() const
    {
        for (uint64_t word : this->words) if (word) return true;
        return false;
    }
    int count() const
    {
        int count = 0;
        for (uint64_t word : this->words) count += __builtin_popcountll(word);
        return count;
    }
    // First set bit at or after `from`, wrapping around; -1 if none.
    int first_from(int from) const
    {
        int nb_words = (int)this->words.size();
        int word_id = from >> 6;
        uint64_t word = this->words[word_id] & (~0ULL << (from & 63));
        for (int i = 0; i <= nb_words; i++)
        {
            if (word)
            {
                int bit = (word_id << 6) + __builtin_ctzll(word);
                if (bit < this->nb_bits) return bit;
            }
            word_id = (word_id + 1) % nb_words;
            word = this->words[word_id];
            // Back in the start word after wrapping: only the bits below
            // `from` remain to be scanned.
            if (i == nb_words - 1) word &= (from & 63) ? ~(~0ULL << (from & 63)) : 0;
        }
        return -1;
    }

private:
    int nb_bits = 0;
    std::vector<uint64_t> words;
};

// Leaves of the wide tree, in the order of magia_hci_interconnect: the 4 DMA
// channels, then RedMulE
enum Leaf
{
    LEAF_DMA0 = 0,      // iDMA reads the L1 (OUT_CH_READ)
    LEAF_DMA1 = 1,      // iDMA writes the L1 (OUT_CH_WRITE)
    LEAF_DMA2 = 2,      // wide NoC input, reads (IN_CH_READ)
    LEAF_DMA3 = 3,      // wide NoC input, writes (IN_CH_WRITE)
    LEAF_HWPE = 4,      // RedMulE
    NB_LEAVES_MAX = 5,
};

// Wide ports, as in hci_interconnect.py
enum WidePort
{
    WIDE_IDMA_READ  = 0,
    WIDE_IDMA_WRITE = 1,
    WIDE_NOC        = 2,
    WIDE_REDMULE    = 3,
};

// Owner of a bank in the arbitration arrays: a leaf id, the narrow side, or
// nobody
static const int OWNER_NONE   = -1;
static const int OWNER_NARROW = NB_LEAVES_MAX;

struct InputState
{
    InputState(MagiaHciInterconnect *top, int id);
    MagiaHciInterconnect *top;
    int id;
    vp::IoSlave itf;
};

struct WideInputState
{
    WideInputState(MagiaHciInterconnect *top, int id);
    MagiaHciInterconnect *top;
    int id;
    vp::IoSlave itf;
    // True when this input holds a denied request waiting for election.
    bool pending = false;
    // Leaf of the pending request, and the banks it spans
    int leaf = 0;
    Mask claim;
};

struct BankState
{
    BankState(MagiaHciInterconnect *top, int id);
    MagiaHciInterconnect *top;
    int id;
    vp::IoMaster itf;
    // Bit i set means narrow input i has a pending (denied) request to this bank.
    Mask pending_mask;
    // Next round-robin scan start (in [0, nb_masters)).
    int rr_next = 0;
    // GUI trace: the address of the access currently served by this bank.
    vp::Signal<uint64_t> gui_addr;
};

// One hci_arbiter
struct Arbiter
{
    // ARB_CTRL, from the HCI control registers
    uint32_t ctrl = 0;
    // priority_cnt_q
    uint32_t cnt = 0;
    // Value of cnt at the start of the cycle it was last moved in, so the
    // arbiter decides on the same value when it runs twice in a cycle
    uint32_t cnt_at_cycle_start = 0;
    int64_t cnt_cycle = -1;
    vp::WireSlave<uint32_t> ctrl_itf;
};


class MagiaHciInterconnect : public vp::Component, public vp::DebugMemIf
{
    friend struct InputState;
    friend struct WideInputState;
    friend struct BankState;

public:
    MagiaHciInterconnect(vp::ComponentConf &conf);
    void reset(bool active) override;

    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;

    MagiaHciInterconnectConfig cfg;
    vp::Trace trace;

private:
    static vp::IoReqStatus input_req      (vp::Block *__this, vp::IoReq *req, int id);
    static vp::IoReqStatus wide_input_req (vp::Block *__this, vp::IoReq *req, int id);
    static vp::IoRespAck   output_resp    (vp::Block *__this, vp::IoReq *req, int id);
    static void            output_retry   (vp::Block *__this, int id, vp::IoRetryChannel);
    static void            fsm_handler    (vp::Block *__this, vp::ClockEvent *event);
    static void            arb_ctrl_sync  (vp::Block *__this, uint32_t value, int id);

    int       decode_bank   (uint64_t offset) const;
    uint64_t  decode_offset (uint64_t offset) const;
    void      gui_log_bank  (int bank_id, uint64_t addr);
    // Banks spanned by a wide access, one bit per bank, into `claim`.
    void      wide_claim_mask(uint64_t addr, uint64_t size, Mask &claim) const;
    // Serve a wide request inline: one granule chunk per spanned bank.
    vp::IoReqStatus forward_wide(vp::IoReq *req, int id);
    // Refresh `banks_busy` for the current cycle and return it.
    Mask     &banks_busy_now();
    // One hci_arbiter on every bank: `high` against `low` into `out`
    void      arbitrate(int arb_id, const std::vector<int> &high,
                        const std::vector<int> &low, std::vector<int> &out);
    // Serve the narrow winner of a bank, round-robin
    void      serve_narrow(BankState *bank);
    // Run the tree and the root arbiter on the pending requests and the
    // banks still free this cycle, into final_owner
    void      elect();
    // True if wide input `in` won all its banks in final_owner
    bool      wide_won(WideInputState *in) const;

    int slave_bits = 0;
    int nb_leaves = 0;
    std::vector<std::unique_ptr<InputState>> inputs;
    std::vector<std::unique_ptr<WideInputState>> wide_inputs;
    std::vector<std::unique_ptr<BankState>>  banks;
    std::vector<std::unique_ptr<Arbiter>> arbiters;
    // Wide input holding a pending request on each leaf, -1 if none
    int leaf_port[NB_LEAVES_MAX];
    // True while the FSM is calling retry() on the narrow winners.
    bool in_election = false;
    // Wide input currently being retried by the FSM (-1 otherwise).
    int wide_retrying = -1;
    // Banks already used during the current cycle, and the cycle.
    Mask     banks_busy;
    int64_t  banks_busy_cycle = -1;
    // Scratch request used to slice a wide access into per-bank accesses.
    vp::IoReq wide_chunk_req;

    // Owner of every bank at each level of the tree
    std::vector<int> leaf_owner[NB_LEAVES_MAX];
    std::vector<int> node_owner[NB_LEAVES_MAX - 1];
    std::vector<int> narrow_owner;
    std::vector<int> final_owner;

    std::vector<vp::DebugMemIf *> bank_debug_mem;
    bool bank_debug_mem_resolved = false;

    vp::ClockEvent fsm_event;

    vp::Signal<uint64_t> gui_active;
    int64_t gui_last_cycle = -1;
    int     gui_nb_same_cycle = 0;
};


static int ceil_log2_u(unsigned int n)
{
    if (n <= 1) return 0;
    return 32 - __builtin_clz(n - 1);
}


InputState::InputState(MagiaHciInterconnect *top, int id)
    : top(top), id(id),
      itf(id, &MagiaHciInterconnect::input_req)
{
}

WideInputState::WideInputState(MagiaHciInterconnect *top, int id)
    : top(top), id(id),
      itf(id, &MagiaHciInterconnect::wide_input_req)
{
}

BankState::BankState(MagiaHciInterconnect *top, int id)
    : top(top), id(id),
      itf(id, &MagiaHciInterconnect::output_retry, &MagiaHciInterconnect::output_resp),
      gui_addr(*(vp::Block *)top, "output_" + std::to_string(id) + "/addr", 64,
               vp::SignalCommon::ResetKind::HighZ)
{
}


MagiaHciInterconnect::MagiaHciInterconnect(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
      fsm_event(this, &MagiaHciInterconnect::fsm_handler),
      gui_active(*this, "active", 1, vp::SignalCommon::ResetKind::HighZ)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    int nb_masters = (int)this->cfg.nb_masters;
    int nb_slaves  = (int)this->cfg.nb_slaves;
    this->slave_bits = ceil_log2_u((unsigned int)nb_slaves);
    this->nb_leaves = this->cfg.redmule ? 5 : 4;

    vp_assert_always(nb_masters > 0, &this->trace,
        "nb_masters must be positive, got %d\n", nb_masters);

    this->banks_busy.resize(nb_slaves);
    for (int l = 0; l < NB_LEAVES_MAX; l++)
    {
        this->leaf_owner[l].assign(nb_slaves, OWNER_NONE);
        this->leaf_port[l] = -1;
    }
    for (int n = 0; n < NB_LEAVES_MAX - 1; n++)
    {
        this->node_owner[n].assign(nb_slaves, OWNER_NONE);
    }
    this->narrow_owner.assign(nb_slaves, OWNER_NONE);
    this->final_owner.assign(nb_slaves, OWNER_NONE);

    for (int i = 0; i < nb_slaves; i++)
    {
        auto b = std::make_unique<BankState>(this, i);
        b->pending_mask.resize(nb_masters);
        this->new_master_port("output_" + std::to_string(i), &b->itf);
        this->banks.push_back(std::move(b));
    }

    for (int i = 0; i < nb_masters; i++)
    {
        auto in = std::make_unique<InputState>(this, i);
        this->new_slave_port("input_" + std::to_string(i), &in->itf);
        this->inputs.push_back(std::move(in));
    }

    int nb_wide = this->cfg.redmule ? 4 : 3;
    for (int i = 0; i < nb_wide; i++)
    {
        auto in = std::make_unique<WideInputState>(this, i);
        in->claim.resize(nb_slaves);
        this->new_slave_port("wide_input_" + std::to_string(i), &in->itf);
        this->wide_inputs.push_back(std::move(in));
    }

    // Arbiter 0 is the root, then one per node of the tree
    for (int a = 0; a < this->nb_leaves; a++)
    {
        auto arb = std::make_unique<Arbiter>();
        arb->ctrl_itf.set_sync_meth_muxed(&MagiaHciInterconnect::arb_ctrl_sync, a);
        this->new_slave_port("arb_ctrl_" + std::to_string(a), &arb->ctrl_itf);
        this->arbiters.push_back(std::move(arb));
    }
}

void MagiaHciInterconnect::reset(bool active)
{
    if (active)
    {
        this->in_election = false;
        this->wide_retrying = -1;
        this->banks_busy.clear();
        this->banks_busy_cycle = -1;
        for (auto &b : this->banks)
        {
            b->pending_mask.clear();
            b->rr_next = 0;
        }
        for (auto &w : this->wide_inputs)
        {
            w->pending = false;
        }
        for (int l = 0; l < NB_LEAVES_MAX; l++)
        {
            this->leaf_port[l] = -1;
        }
        for (auto &arb : this->arbiters)
        {
            arb->ctrl = 0;
            arb->cnt = 0;
            arb->cnt_cycle = -1;
        }
    }
}

void MagiaHciInterconnect::arb_ctrl_sync(vp::Block *__this, uint32_t value, int id)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;
    _this->arbiters[id]->ctrl = value;
}


void MagiaHciInterconnect::gui_log_bank(int bank_id, uint64_t addr)
{
    int64_t cycles = this->clock.get_cycles();
    if (cycles > this->gui_last_cycle)
    {
        this->gui_nb_same_cycle = 0;
        this->gui_last_cycle = cycles;
    }
    int64_t period = this->clock.get_period();
    int64_t delay = this->gui_nb_same_cycle > 0
        ? period - (period >> this->gui_nb_same_cycle) : 0;
    this->gui_nb_same_cycle++;

    gui_pulse(this->banks[bank_id]->gui_addr, addr, delay, period);
    gui_pulse(this->gui_active, 1, delay, period);
}


int MagiaHciInterconnect::decode_bank(uint64_t offset) const
{
    if (this->slave_bits == 0) return 0;
    int mask = (1 << this->slave_bits) - 1;
    return (int)((offset >> this->cfg.interleaving_width) & (uint64_t)mask);
}

uint64_t MagiaHciInterconnect::decode_offset(uint64_t offset) const
{
    uint64_t iw = (uint64_t)this->cfg.interleaving_width;
    uint64_t iw_mask  = (iw == 0) ? 0 : ((((uint64_t)1) << iw) - 1);
    uint64_t hi_shift = (uint64_t)this->slave_bits + iw;
    return ((offset >> hi_shift) << iw) | (offset & iw_mask);
}

Mask &MagiaHciInterconnect::banks_busy_now()
{
    int64_t now = this->clock.get_cycles();
    if (this->banks_busy_cycle != now)
    {
        this->banks_busy_cycle = now;
        this->banks_busy.clear();
    }
    return this->banks_busy;
}


//
// Forward path
//

vp::IoReqStatus MagiaHciInterconnect::input_req(vp::Block *__this, vp::IoReq *req, int id)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;

    uint64_t addr = req->get_addr();
    int bank_id = _this->decode_bank(addr);

    if (_this->in_election)
    {
        // The FSM elected this input and is calling its retry(): forward
        // the re-issued request inline to the IoV2Sync bank.
        uint64_t bank_offset = _this->decode_offset(addr);

        _this->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Forwarding (input: %d, addr: 0x%llx -> bank %d bank_addr: 0x%llx)\n",
            id, (unsigned long long)addr, bank_id, (unsigned long long)bank_offset);

        _this->gui_log_bank(bank_id, addr);

        req->set_addr(bank_offset);
        vp::IoReqStatus st = _this->banks[bank_id]->itf.req(req);
        vp_assert_always(st == vp::IO_REQ_DONE, &_this->trace,
            "IoV2Sync output returned a non-DONE status (%d)\n", (int)st);
        return vp::IO_REQ_DONE;
    }

    _this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Req arrived, denying (input: %d, addr: 0x%llx, size: 0x%llx, write: %d, bank: %d)\n",
        id, (unsigned long long)addr, (unsigned long long)req->get_size(),
        req->get_is_write() ? 1 : 0, bank_id);

    _this->banks[bank_id]->pending_mask.set(id);
    _this->fsm_event.enqueue(0);
    return vp::IO_REQ_DENIED;
}

void MagiaHciInterconnect::wide_claim_mask(uint64_t addr, uint64_t size, Mask &claim) const
{
    uint64_t granule = 1ULL << this->cfg.interleaving_width;
    claim.clear();
    while (size > 0)
    {
        claim.set(this->decode_bank(addr));
        uint64_t chunk = granule - (addr & (granule - 1));
        if (chunk > size) chunk = size;
        addr += chunk;
        size -= chunk;
    }
}

vp::IoReqStatus MagiaHciInterconnect::forward_wide(vp::IoReq *req, int id)
{
    uint64_t granule = 1ULL << this->cfg.interleaving_width;
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *data = req->get_data();
    // The byte strobe is sliced along with the data
    uint8_t *strb = req->get_strb();
    int64_t max_latency = 0;

    vp_assert_always(req->get_opcode() == vp::IoReqOpcode::READ ||
        req->get_opcode() == vp::IoReqOpcode::WRITE, &this->trace,
        "Atomics are not supported on wide inputs\n");

    this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Forwarding wide (input: %d, addr: 0x%llx, size: 0x%llx, write: %d)\n",
        id, (unsigned long long)addr, (unsigned long long)size,
        req->get_is_write() ? 1 : 0);

    while (size > 0)
    {
        int bank_id = this->decode_bank(addr);
        uint64_t chunk = granule - (addr & (granule - 1));
        if (chunk > size) chunk = size;

        this->gui_log_bank(bank_id, addr);

        vp::IoReq *sub = &this->wide_chunk_req;
        sub->prepare();
        sub->set_resp_status(vp::IO_RESP_OK);
        sub->set_addr(this->decode_offset(addr));
        sub->set_size(chunk);
        sub->set_data(data);
        sub->set_strb(strb);
        sub->set_opcode(req->get_opcode());

        vp::IoReqStatus st = this->banks[bank_id]->itf.req(sub);
        vp_assert_always(st == vp::IO_REQ_DONE, &this->trace,
            "IoV2Sync output returned a non-DONE status (%d)\n", (int)st);

        if (sub->get_resp_status() != vp::IO_RESP_OK)
        {
            req->set_resp_status(sub->get_resp_status());
        }
        if (sub->get_full_latency() > max_latency)
        {
            max_latency = sub->get_full_latency();
        }

        addr += chunk;
        if (data != nullptr) data += chunk;
        if (strb != nullptr) strb += chunk;
        size -= chunk;
    }

    req->inc_latency(max_latency);
    return vp::IO_REQ_DONE;
}

vp::IoReqStatus MagiaHciInterconnect::wide_input_req(vp::Block *__this, vp::IoReq *req, int id)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;

    if (_this->wide_retrying == id)
    {
        // Elected by the FSM, which is calling its retry(): all its banks
        // are won for this cycle.
        return _this->forward_wide(req, id);
    }

    WideInputState *in = _this->wide_inputs[id].get();

    // The wide NoC input carries two leaves of the RTL: the read and the
    // write channel of axi_rw_split
    int leaf;
    switch (id)
    {
        case WIDE_IDMA_READ:  leaf = LEAF_DMA0; break;
        case WIDE_IDMA_WRITE: leaf = LEAF_DMA1; break;
        case WIDE_NOC:        leaf = req->get_is_write() ? LEAF_DMA3 : LEAF_DMA2; break;
        default:              leaf = LEAF_HWPE; break;
    }

    _this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Wide req arrived, denying (input: %d, leaf: %d, addr: 0x%llx, size: 0x%llx, write: %d)\n",
        id, leaf, (unsigned long long)req->get_addr(), (unsigned long long)req->get_size(),
        req->get_is_write() ? 1 : 0);

    in->pending = true;
    in->leaf = leaf;
    if (leaf == LEAF_HWPE && _this->cfg.hwpe_banks > 0)
    {
        // The HWPE port is hwpe_banks wide: the router requests all of them,
        // from the bank of the address, whatever the size of the access
        int first = _this->decode_bank(req->get_addr());
        in->claim.clear();
        for (int i = 0; i < (int)_this->cfg.hwpe_banks; i++)
        {
            in->claim.set((first + i) % (int)_this->cfg.nb_slaves);
        }
    }
    else
    {
        _this->wide_claim_mask(req->get_addr(), req->get_size(), in->claim);
    }
    _this->leaf_port[leaf] = id;

    _this->fsm_event.enqueue(0);
    return vp::IO_REQ_DENIED;
}

bool MagiaHciInterconnect::wide_won(WideInputState *in) const
{
    for (int b = 0; b < (int)this->banks.size(); b++)
    {
        if (in->claim.test(b) && this->final_owner[b] != in->leaf) return false;
    }
    return true;
}

void MagiaHciInterconnect::arbitrate(int arb_id, const std::vector<int> &high,
    const std::vector<int> &low, std::vector<int> &out)
{
    Arbiter *arb = this->arbiters[arb_id].get();
    int nb_banks = (int)this->banks.size();
    int64_t now = this->clock.get_cycles();

    // An unprogrammed register (denominator 0) falls back to the default
    // ratio of magia_hci_interconnect
    uint32_t invert = arb->ctrl & 1;
    uint32_t num = (arb->ctrl >> 8) & 0xFF;
    uint32_t den = (arb->ctrl >> 16) & 0xFF;
    if (den == 0)
    {
        num = this->cfg.qos_num;
        den = this->cfg.qos_den;
    }

    bool conflict = false;
    for (int b = 0; b < nb_banks; b++)
    {
        if (high[b] != OWNER_NONE && low[b] != OWNER_NONE)
        {
            conflict = true;
            break;
        }
    }

    // The counter value of this cycle, also when the arbiter already ran
    // and moved it earlier in the cycle
    uint32_t cnt = arb->cnt_cycle == now ? arb->cnt_at_cycle_start : arb->cnt;

    // The low-priority service window: the high side is stopped on all banks
    bool suppress = num > 0 && cnt >= num && cnt < den && conflict;

    // With invert_prio the low input is the high-priority side
    const std::vector<int> &first = invert ? low : high;
    const std::vector<int> &second = invert ? high : low;
    for (int b = 0; b < nb_banks; b++)
    {
        out[b] = (!suppress && first[b] != OWNER_NONE) ? first[b] : second[b];
    }

    if (conflict && arb->cnt_cycle != now)
    {
        arb->cnt_at_cycle_start = arb->cnt;
        arb->cnt_cycle = now;
        arb->cnt = arb->cnt >= den - 1 ? 0 : arb->cnt + 1;
    }
}

void MagiaHciInterconnect::serve_narrow(BankState *bank)
{
    int nb = (int)this->cfg.nb_masters;
    int winner = bank->pending_mask.first_from(bank->rr_next);
    bank->pending_mask.reset(winner);
    bank->rr_next = (winner + 1) % nb;

    this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Round-robin pick (bank: %d, winner: %d, remaining: %d)\n",
        bank->id, winner, bank->pending_mask.count());

    // The master re-issues inside retry(), input_req forwards it inline
    this->in_election = true;
    this->inputs[winner]->itf.retry();
    this->in_election = false;
}

void MagiaHciInterconnect::elect()
{
    Mask &busy = this->banks_busy_now();
    int nb_banks = (int)this->banks.size();

    // Banks wanted by each leaf, minus the ones already used this cycle
    for (int l = 0; l < this->nb_leaves; l++)
    {
        std::vector<int> &owner = this->leaf_owner[l];
        int port = this->leaf_port[l];
        WideInputState *in = port >= 0 ? this->wide_inputs[port].get() : nullptr;
        bool active = in != nullptr && in->pending && in->leaf == l;
        for (int b = 0; b < nb_banks; b++)
        {
            owner[b] = (active && in->claim.test(b) && !busy.test(b)) ? l : OWNER_NONE;
        }
    }

    // The tree of magia_hci_arbiter_tree
    std::vector<int> *leaf = this->leaf_owner;
    std::vector<int> *node = this->node_owner;
    this->arbitrate(1, leaf[LEAF_DMA0], leaf[LEAF_DMA1], node[0]);
    this->arbitrate(2, leaf[LEAF_DMA2], leaf[LEAF_DMA3], node[1]);
    this->arbitrate(3, node[0], node[1], node[2]);
    std::vector<int> *wide = &node[2];
    if (this->nb_leaves == 5)
    {
        this->arbitrate(4, node[2], leaf[LEAF_HWPE], node[3]);
        wide = &node[3];
    }

    // The narrow side, then the root arbiter
    for (int b = 0; b < nb_banks; b++)
    {
        bool wants = this->banks[b]->pending_mask.any() && !busy.test(b);
        this->narrow_owner[b] = wants ? OWNER_NARROW : OWNER_NONE;
    }
    this->arbitrate(0, *wide, this->narrow_owner, this->final_owner);
}

void MagiaHciInterconnect::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;
    Mask &busy = _this->banks_busy_now();
    int nb_banks = (int)_this->banks.size();
    bool any_remaining = false;

    bool any_wide = false;
    for (auto &w : _this->wide_inputs)
    {
        if (w->pending) any_wide = true;
    }

    if (!any_wide)
    {
        // Narrow side only: nothing to arbitrate in the tree, and the root
        // arbiter sees no conflict
        for (auto &bank : _this->banks)
        {
            if (!bank->pending_mask.any()) continue;
            if (busy.test(bank->id))
            {
                any_remaining = true;
                continue;
            }
            busy.set(bank->id);
            _this->serve_narrow(bank.get());
            if (bank->pending_mask.any()) any_remaining = true;
        }
    }
    else
    {
        _this->elect();

        // Every bank given to somebody is used this cycle
        for (int b = 0; b < nb_banks; b++)
        {
            if (_this->final_owner[b] != OWNER_NONE) busy.set(b);
        }

        // A wide access goes only if it won all its banks
        for (auto &w : _this->wide_inputs)
        {
            if (!w->pending) continue;
            if (!_this->wide_won(w.get()))
            {
                any_remaining = true;
                continue;
            }

            _this->trace.msg(vp::Trace::LEVEL_DEBUG,
                "Wide pick (input: %d, leaf: %d, banks: %d)\n",
                w->id, w->leaf, w->claim.count());

            w->pending = false;
            _this->leaf_port[w->leaf] = -1;
            _this->wide_retrying = w->id;
            w->itf.retry();
            _this->wide_retrying = -1;
        }

        for (auto &bank : _this->banks)
        {
            if (!bank->pending_mask.any()) continue;
            if (_this->final_owner[bank->id] == OWNER_NARROW)
            {
                _this->serve_narrow(bank.get());
            }
            if (bank->pending_mask.any()) any_remaining = true;
        }
    }

    if (any_remaining)
    {
        _this->fsm_event.enqueue(1);
    }
}


//
// Response path: the IoV2Sync bank must never drive these.
//

vp::IoRespAck MagiaHciInterconnect::output_resp(vp::Block *__this, vp::IoReq * /*req*/, int id)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;
    _this->trace.fatal("Unexpected async resp() from IoV2Sync bank %d "
                       "(the synchronous sub-protocol forbids it)\n", id);
    return vp::IO_RESP_ACCEPTED;
}

void MagiaHciInterconnect::output_retry(vp::Block *__this, int id, vp::IoRetryChannel)
{
    MagiaHciInterconnect *_this = (MagiaHciInterconnect *)__this;
    _this->trace.fatal("Unexpected retry() from IoV2Sync bank %d "
                       "(the synchronous sub-protocol forbids it)\n", id);
}


//
// Backdoor debug access
//

int MagiaHciInterconnect::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
    bool is_write)
{
    if (!this->bank_debug_mem_resolved)
    {
        this->bank_debug_mem_resolved = true;
        this->bank_debug_mem.assign(this->banks.size(), nullptr);
        for (size_t i = 0; i < this->banks.size(); i++)
        {
            std::vector<vp::SlavePort *> finals =
                this->banks[i]->itf.get_final_ports();
            if (!finals.empty() && finals[0]->get_owner() != nullptr)
            {
                this->bank_debug_mem[i] = finals[0]->get_owner()->debug_mem_if();
            }
        }
    }

    uint64_t granule = 1ULL << this->cfg.interleaving_width;
    while (size > 0)
    {
        int bank = this->decode_bank(addr);
        uint64_t chunk = granule - (addr & (granule - 1));
        if (chunk > size)
        {
            chunk = size;
        }

        if (this->bank_debug_mem[bank] == nullptr ||
            this->bank_debug_mem[bank]->debug_mem_access(
                this->decode_offset(addr), data, chunk, is_write))
        {
            return -1;
        }

        addr += chunk;
        data += chunk;
        size -= chunk;
    }

    return 0;
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new MagiaHciInterconnect(config);
}
