// SPDX-License-Identifier: Apache-2.0
// MXCore HWPE. Register input, clocked FSM and completion follow LightRedmule's
// component structure; register semantics and the data path follow MXCore RTL.
#include "mxcore.hpp"
#include "mxdotp.hpp"
#include "quantizer.hpp"
#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <vp/itf/io.hpp>
#include <vp/itf/wire.hpp>
#include <vp/register.hpp>
#include <vp/vp.hpp>

#include <boost/multiprecision/cpp_int.hpp>

namespace mxcore {

// Two logical rows, following mxcore_b_buffer_ctrl for vectors B and ScaleB.
// A narrow row is loaded from a slice of the current HCI response without
// consuming that response until its last slice has been loaded.
class BBuffer {
  public:
    using Row = std::vector<uint8_t>;

    void configure(unsigned beat_bytes, unsigned row_bytes, unsigned reuse,
                   unsigned scale_factor, bool short_matrix = false) {
        if (!beat_bytes || !row_bytes || !reuse || !scale_factor ||
            (beat_bytes >= row_bytes ? beat_bytes % row_bytes : row_bytes % beat_bytes)) {
            throw std::invalid_argument("MXCore B buffer requires integral row/beat widths");
        }
        this->beat_bytes = beat_bytes;
        this->row_bytes = row_bytes;
        this->reuse = reuse;
        this->scale_factor = scale_factor;
        this->short_matrix = short_matrix;
        for (auto &row : this->rows) {
            row.assign(row_bytes, 0);
        }
        this->clear();
    }

    void clear() {
        this->full.fill(false);
        this->write_row = this->read_row = 0;
        this->write_word = this->write_slice = 0;
        this->reuse_count = this->scale_count = 0;
    }

    bool input_ready(bool input_valid) const {
        if (this->full[this->write_row]) {
            return false;
        }
        if (this->row_bytes < this->beat_bytes) {
            // RTL SLICE mode asserts ready only when the whole beat is used.
            return input_valid && (this->short_matrix ||
                                  this->write_slice + 1 == this->beat_bytes / this->row_bytes);
        }
        return true;
    }

    bool valid() const { return this->full[this->read_row]; }

    const Row &peek() const {
        if (!this->valid()) {
            throw std::logic_error("MXCore B buffer read before a complete row");
        }
        return this->rows[this->read_row];
    }

    bool empty() const {
        return !this->full[0] && !this->full[1] && !this->write_word && !this->write_slice;
    }

    // Clock both sides using old row_full, as in the RTL always_comb block.
    // Returns whether the upstream response was consumed at this edge.
    bool clock(const uint8_t *beat, bool consume_row) {
        const bool valid_before = this->valid();
        const bool load = beat && !this->full[this->write_row];
        const bool consume_beat = beat && this->input_ready(true);
        if (consume_row && !valid_before) {
            throw std::logic_error("MXCore B buffer consumption without valid");
        }

        if (load) {
            Row &row = this->rows[this->write_row];
            if (this->row_bytes < this->beat_bytes) {
                std::copy_n(beat + this->write_slice * this->row_bytes, this->row_bytes, row.begin());
                this->full[this->write_row] = true;
                this->write_row ^= 1;
                this->write_slice = consume_beat ? 0 : this->write_slice + 1;
            } else {
                std::copy_n(beat, this->beat_bytes, row.begin() + this->write_word * this->beat_bytes);
                if (++this->write_word == this->row_bytes / this->beat_bytes) {
                    this->write_word = 0;
                    this->full[this->write_row] = true;
                    this->write_row ^= 1;
                }
            }
        }

        if (consume_row && ++this->reuse_count == this->reuse) {
            this->reuse_count = 0;
            if (++this->scale_count == this->scale_factor) {
                this->scale_count = 0;
                this->full[this->read_row] = false;
                this->read_row ^= 1;
            }
        }
        return consume_beat;
    }

  private:
    unsigned beat_bytes = 0;
    unsigned row_bytes = 0;
    unsigned reuse = 1;
    unsigned scale_factor = 1;
    bool short_matrix = false;
    std::array<Row, 2> rows;
    std::array<bool, 2> full{};
    unsigned write_row = 0, read_row = 0;
    unsigned write_word = 0, write_slice = 0;
    unsigned reuse_count = 0, scale_count = 0;
};

// Clocked control of one RTL hci_core_fifo channel. Queue entries identify
// requests owned by MXCore; the payload and memory callbacks stay in MXCore.
struct HciFifo {
    static constexpr unsigned Depth = 2;

    std::deque<unsigned> requests;
    std::deque<unsigned> responses;
    int held_response = -1; // hci_core_fifo's tcdm_initiator_r_valid_q register.
    int64_t request_popped_at = -1;

    void clear() {
        requests.clear();
        responses.clear();
        held_response = -1;
        request_popped_at = -1;
    }

    bool empty() const {
        return requests.empty() && responses.empty() && held_response < 0;
    }

    bool request_push_ready(int64_t cycle) const {
        // A callback can deliver grant before the FSM runs at the same edge.
        // Reconstruct the old occupancy instead of allowing full/pop bypass.
        return requests.size() + unsigned(request_popped_at == cycle) < Depth;
    }

    void push_request(unsigned slot, int64_t cycle) {
        if (!request_push_ready(cycle)) {
            throw std::logic_error("MXCore HCI request FIFO overflow");
        }
        requests.push_back(slot);
    }

    void pop_request(unsigned slot, int64_t cycle) {
        if (requests.empty() || requests.front() != slot) {
            throw std::logic_error("MXCore HCI request FIFO order mismatch");
        }
        requests.pop_front();
        request_popped_at = cycle;
    }

    bool can_issue(bool response_valid, bool consumer_ready) const {
        // hci_core_fifo.sv: req = outgoing.valid & incoming.not_full &
        // ~(incoming.almost_full & r_valid & ~target.r_ready).
        return !requests.empty() && responses.size() < Depth &&
               !(responses.size() == Depth - 1 && response_valid && !consumer_ready);
    }

    // Advance the incoming FIFO and its response holding register at one edge.
    // All ready/valid decisions use the old occupancy: a full FIFO cannot push
    // on the edge that pops it, and a new response cannot bypass an empty FIFO.
    // Returns the old head accepted by the downstream consumer, or -1.
    int clock_response(int arrival, bool consumer_ready) {
        if (arrival >= 0 && held_response >= 0) {
            throw std::logic_error("MXCore HCI response holding register overflow");
        }
        const bool push_ready = responses.size() < Depth;
        const int source = arrival >= 0 ? arrival : held_response;
        int popped = -1;
        if (consumer_ready && !responses.empty()) {
            popped = int(responses.front());
            responses.pop_front();
        }
        if (source >= 0 && push_ready) {
            responses.push_back(unsigned(source));
            held_response = -1;
        } else if (arrival >= 0) {
            held_response = arrival;
        }
        return popped;
    }
};

// The IO interface transfers ownership even on DENIED. A target can opt in
// to HCI req withdrawal by installing this callback while awaiting grant.
// Successful withdrawal releases ownership without grant/response callbacks.
// after_clock_edge=true preserves the last edge's grant/bank side effects
// before withdrawal. A target that has already accepted must return false
// and deliver its ordinary response; it clears the callback before grant.
TcdmRequest::TcdmRequest() : vp::IoReq(0, nullptr, 0, false) {}

void TcdmRequest::prepare(bool byte_addressed) {
    vp::IoReq::prepare();
    this->byte_addressed = byte_addressed;
    set_withdraw_callback(nullptr, nullptr);
}

bool TcdmRequest::try_withdraw(bool after_clock_edge) {
    if (!this->withdraw_callback ||
        !this->withdraw_callback(this->withdraw_context, this, after_clock_edge)) {
        return false;
    }
    set_withdraw_callback(nullptr, nullptr);
    return true;
}

// Keep the RTL lane arrays where they support the job layout.
static bool needs_repacking(unsigned vs, unsigned npe, unsigned reuse, unsigned bandwidth,
                            unsigned m, unsigned k, unsigned n, unsigned input_bits,
                            unsigned input_block_bytes, unsigned result_bits, bool preload,
                            bool standalone, unsigned c_bits) {
    if ((!standalone && input_block_bytes != DefaultInputBlockBytes) ||
        vs > DefaultInputBlockBytes || npe < 32 || npe > 512 || reuse > 512 || bandwidth < vs ||
        m == 1024 || n == 1024 || (input_bits == 4 && !standalone && vs != 32)) return true;
    const uint64_t ar = m / reuse, bc = n / npe;
    const unsigned block = DefaultInputBlockBytes * 8 / input_bits;
    const unsigned elements = vs * 8 / input_bits;
    const unsigned kb = (k + block - 1) / block;
    const uint64_t sarow = uint64_t(reuse) * kb, samat = uint64_t(m) * kb, sbmat = uint64_t(n) * kb;
    if (ar > 15 || bc > 31 || k / vs > 127 || kb > 127 || samat % 4 || sbmat % 4) return true;
    if (uint64_t(m) * n * result_bits / 8 % bandwidth ||
        ((preload || standalone) && uint64_t(m) * n * c_bits / 8 % bandwidth)) return true;
    if (preload && npe * 4 < bandwidth) return true;
    if (result_bits <= 8 && (bandwidth < npe / 32 ||
        (uint64_t(m) * n / 32 >= bandwidth && uint64_t(m) * n / 32 % bandwidth))) return true;
    if (standalone) return false;
    return uint64_t(reuse) * k * input_bits / 8 % bandwidth ||
        uint64_t(n) * k * input_bits / 8 % bandwidth || (sbmat >= bandwidth && sbmat % bandwidth) ||
        (reuse > bandwidth && ar != 1) ||
        (reuse <= bandwidth && sarow % bandwidth && (bc > 1 || samat > bandwidth)) ||
        (sbmat < bandwidth && uint64_t(kb) * bc * ar != 1) ||
        (k % block && !(k < block && ar == 1 && bc == 1)) ||
        uint64_t(k / elements) * reuse > 65535;
}

// Byte streams for geometries that are not constrained by the RTL lane arrays.
// Each segment is a logical tile replay; its final transfer must not pull bytes
// from the following region/replay into the consumer's queue.
struct FlexibleStream {
    std::vector<std::pair<uint32_t, uint32_t>> segments;
    std::deque<uint8_t> bytes;
    unsigned segment = 0, offset = 0, last_bytes = 0, capacity = 0;

    void configure(unsigned window, unsigned bandwidth) {
        segments.clear();
        bytes.clear();
        segment = offset = last_bytes = 0;
        capacity = 2 * std::max(window, bandwidth);
    }

    void add(uint32_t address, uint32_t length) {
        if (length) segments.emplace_back(address, length);
    }

    uint32_t beats(unsigned bandwidth) const {
        uint64_t total = 0;
        for (const auto &part : segments) total += (uint64_t(part.second) + bandwidth - 1) / bandwidth;
        if (total > UINT32_MAX) throw std::invalid_argument("flexible stream count overflow");
        return uint32_t(total);
    }

    uint32_t next(unsigned bandwidth) {
        if (segment >= segments.size()) throw std::logic_error("flexible stream exhausted");
        const auto part = segments[segment];
        const uint64_t address = uint64_t(part.first) + offset;
        last_bytes = std::min(bandwidth, part.second - offset);
        if (address + last_bytes > uint64_t(UINT32_MAX) + 1)
            throw std::invalid_argument("flexible stream address overflow");
        offset += last_bytes;
        if (offset == part.second) { ++segment; offset = 0; }
        return uint32_t(address);
    }

    bool ready(unsigned bandwidth) const { return bytes.size() + bandwidth <= capacity; }
    bool valid(unsigned length) const { return bytes.size() >= length; }

    std::vector<uint8_t> peek(unsigned length) const {
        if (!valid(length)) throw std::logic_error("flexible input underflow");
        return {bytes.begin(), bytes.begin() + length};
    }

    void push(const uint8_t *data, unsigned length) {
        if (bytes.size() + length > capacity) throw std::logic_error("flexible input overflow");
        bytes.insert(bytes.end(), data, data + length);
    }

    void pop(unsigned length) {
        if (!valid(length)) throw std::logic_error("flexible input underflow");
        bytes.erase(bytes.begin(), bytes.begin() + length);
    }
};

struct FlexibleResult { uint32_t bits; uint8_t status; };

// All finite products and the FP32 feedback are exact integers in units 2^-512.
// This covers the complete E8M0 exponent range, including cancellation between
// differently scaled blocks inside one vector, before one FP32 RNE rounding.
inline FlexibleResult flexible_dotp(const uint8_t *a, const uint8_t *b, unsigned vector_bytes,
                                    unsigned block_bytes,
                                    const uint8_t *sa, const uint8_t *sb, unsigned sb_stride,
                                    InputFormat format, uint32_t accumulator) {
    using boost::multiprecision::cpp_int;
    constexpr int unit_exponent = -512;
    const bool packed = format == InputFormat::E2M1;
    const unsigned elements = vector_bytes * (packed ? 2 : 1);
    std::vector<InputInfo> da(elements), db(elements);
    bool nan_scale = false;
    cpp_int sum = 0;
    for (unsigned i = 0; i < elements; ++i) {
        const unsigned shift = packed ? (i % 2) * 4 : 0;
        const unsigned byte = packed ? i / 2 : i;
        da[i] = classify_input(a[byte] >> shift, format);
        db[i] = classify_input(b[byte] >> shift, format);
        const unsigned group = byte / block_bytes;
        const uint8_t as = sa[group], bs = sb[group * sb_stride];
        nan_scale |= as == 255 || bs == 255;
        if (da[i].classification != FpClass::Normal && da[i].classification != FpClass::Subnormal) continue;
        if (db[i].classification != FpClass::Normal && db[i].classification != FpClass::Subnormal) continue;
        const int exponent = da[i].unbiased_exponent + db[i].unbiased_exponent -
                             2 * int(InputFractionBits) + int(as) + int(bs) - 254;
        cpp_int product = da[i].significand * db[i].significand;
        product <<= unsigned(exponent - unit_exponent);
        sum += da[i].sign != db[i].sign ? -product : product;
    }
    const auto acc = decode_fp32(accumulator);
    const auto special = special_cases(da.data(), db.data(), elements, acc);
    if (nan_scale || (special & 8)) {
        return {nan_scale || !(special & 2) ? 0x7fc00000u :
                    0x7f800000u | ((special & 1u) << 31), uint8_t(special & 4 ? FpStatus::NV : 0)};
    }
    if (acc.normal || acc.subnormal) {
        cpp_int integer = (uint32_t(acc.normal) << 23) | acc.fraction;
        integer <<= unsigned((acc.normal ? int(acc.exponent) - 150 : -149) - unit_exponent);
        sum += acc.sign ? -integer : integer;
    }
    if (sum == 0) return {0, 0};
    const bool sign = sum < 0;
    if (sign) sum = -sum;
    int exponent = int(boost::multiprecision::msb(sum)) + unit_exponent;
    const int shift = std::max(-149 - unit_exponent, exponent - 23 - unit_exponent);
    cpp_int rounded = sum >> shift;
    const cpp_int remainder = sum - (rounded << shift);
    const cpp_int half = cpp_int(1) << (shift - 1);
    const bool inexact = remainder != 0;
    if (remainder > half || (remainder == half && bool(rounded & 1))) ++rounded;
    if (exponent >= -126 && rounded >= (cpp_int(1) << 24)) { rounded >>= 1; ++exponent; }
    if (exponent > 127) return {(uint32_t(sign) << 31) | 0x7f800000u, uint8_t(FpStatus::OF | FpStatus::NX)};
    uint32_t magnitude = rounded.convert_to<uint32_t>();
    if (exponent >= -126) magnitude = (uint32_t(exponent + 127) << 23) | (magnitude & 0x7fffff);
    const uint8_t flags = uint8_t((inexact ? FpStatus::NX : 0) |
                                  (inexact && magnitude < 0x800000 ? FpStatus::UF : 0));
    return {(uint32_t(sign) << 31) | magnitude, flags};
}

} // namespace mxcore

/************************************************************
 *                      Type Definition                       *
 ************************************************************/

typedef uint8_t fp8e4m3;
typedef uint8_t fp8e5m2;
using Bytes = std::vector<uint8_t>;
using FifoLanes = std::vector<std::deque<Bytes>>;
using mxcore::FpStatus;
using mxcore::InputFormat;
using mxcore::OutputFormat;
using mxcore::MXDotp;

enum mxcore_state : uint8_t {
    IDLE,
    PRELOAD,
    ROUTINE,
    STORING
};

enum mxcore_stream : unsigned {
    STREAM_A,
    STREAM_B,
    STREAM_SA,
    STREAM_SB,
    STREAM_Z,
    STREAM_SZ,
    STREAM_C,
    NB_STREAMS
};

enum mxcore_req_state {
    REQ_FREE,
    REQ_QUEUED,
    REQ_PENDING,
    REQ_RETURNED,
    REQ_BUFFERED
};

static constexpr unsigned NB_INPUT_STREAMS = 4;
static constexpr unsigned NB_OUTPUT_STREAMS = 2;
static constexpr unsigned NB_TCDM_CHANNELS = 6;
static constexpr unsigned STREAM_FIFO_DEPTH = 2;
static_assert(STREAM_FIFO_DEPTH == mxcore::HciFifo::Depth, "RTL HCI FIFO depth");
static constexpr unsigned NB_IO_REGS = 16;
static constexpr unsigned MAX_CORES = 16;
static constexpr unsigned NB_EVENTS = 2;

/************************************************************
 *                    Function Declaration                    *
 ************************************************************/

uint8_t matmul_fp8e4m3(uint32_t *z, const uint32_t *d, const fp8e4m3 *a, const fp8e4m3 *b,
                       const uint8_t *scale_a, const uint8_t *scale_b, unsigned m_size, unsigned k_size,
                       unsigned vs, unsigned npe, unsigned reuse, const MXDotp &dotp);

uint8_t matmul_fp8e5m2(uint32_t *z, const uint32_t *d, const fp8e5m2 *a, const fp8e5m2 *b,
                       const uint8_t *scale_a, const uint8_t *scale_b, unsigned m_size, unsigned k_size,
                       unsigned vs, unsigned npe, unsigned reuse, const MXDotp &dotp);

uint8_t matmul_fp4(uint32_t *z, const uint32_t *d, const uint8_t *a, const uint8_t *b,
                   const uint8_t *scale_a, const uint8_t *scale_b,
                   unsigned vs, unsigned npe, const MXDotp &dotp);

/************************************************************
 *                      Class Definition                      *
 ************************************************************/

class MXCore : public vp::Component {
  public:
    MXCore(vp::ComponentConf &config);
    ~MXCore() override;
    void reset(bool active) override;

  private:
    // Peripheral input, clocked state machine and memory callbacks.
    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req);
    static void            fsm_handler(vp::Block *__this, vp::ClockEvent *event);
    static void            fsm_update(vp::Block *__this, vp::ClockEvent *event);
    static void            tcdm_response(vp::Block *__this, vp::IoReq *req);
    static void            tcdm_grant(vp::Block *__this, vp::IoReq *req);

    int32_t acquire();
    void    commit(bool start, unsigned core);
    void    start_next_job(bool overlap = false);
    void    launch_job();
    void    try_start_job();
    bool    output_compatible() const;
    void    discard_input_padding();
    void    soft_clear(uint32_t value);
    bool    clock_soft_clear();
    void    clear_register_file();
    static bool clear_at(const std::deque<int64_t> &windows, int64_t cycle);
    void    clear_engine(bool reset_controller = true);
    void    clear_events();
    void    complete_compute(bool notify = true);
    void    note_compute_done(bool clearing = false);
    void    clock_job_registers();
    void    finish_job();
    void    check_completion();
    void    init_mxcore_meta_data();
    void    init_flexible_meta_data();
    void    check_state();
    void    process_compute(bool clearing = false);
    bool    preload_can_push() const;
    void    process_preload(const uint8_t *beat);
    bool    standalone_can_push() const;
    void    process_standalone(bool clearing = false);
    void    push_result_row(const std::vector<uint32_t> &row, uint64_t owner = 0);
    void    retire_result(std::vector<uint32_t> result, uint8_t flags);
    bool    finished();

    uint32_t next_addr(unsigned stream);
    uint32_t calculate_tile_base_address(uint32_t base, uint32_t tile_bytes, unsigned tiles_per_row,
                                         unsigned i, unsigned j) const;
    uint32_t inc_addr(uint32_t addr, uint32_t stride) const;
    bool     next_iteration(bool count_in, bool count_out);
    uint32_t get_routine_access_block_number();
    uint32_t get_storing_access_block_number();
    unsigned process_iter_instruction(uint8_t *buf, unsigned instr);
    bool     stream_done(unsigned stream) const;

    void             init_input_buffers();
    FifoLanes       &get_input_buffer(unsigned stream);
    const FifoLanes &get_input_buffer(unsigned stream) const;
    bool             input_can_push(unsigned stream) const;
    bool             input_valid(unsigned stream) const;
    Bytes            input_peek(unsigned stream) const;
    void             input_pop(unsigned stream);
    unsigned         scale_groups_per_vector() const { return std::max(1u, vs / input_block_bytes); }

    void                     init_output_buffers();
    std::deque<Bytes>       &get_output_buffer(unsigned output);
    const std::deque<Bytes> &get_output_buffer(unsigned output) const;
    bool                     output_can_push(unsigned output) const;
    bool                     result_ready() const;
    void                     output_push(unsigned output, Bytes row);
    bool                     output_valid(unsigned output, bool final) const;
    unsigned                 output_peek(unsigned output, uint8_t *data) const;
    void                     output_pop(unsigned output);

    bool     issue_slot_gate_ok(unsigned stream);
    static unsigned hci_channel(unsigned stream);
    int      response_arrival(unsigned channel);
    bool     response_consumer_ready(unsigned channel) const;
    void     init_req_slot(unsigned slot_id);
    unsigned alloc_req_slot(unsigned stream);
    void     free_req_slot(unsigned slot_id);
    void     check_response_deadlines();
    void     enqueue_read_requests();
    void     enqueue_preload_request();
    void     enqueue_write_request(bool result_valid, bool scale_valid);
    int      arbitrate_request();
    void     issue_request(unsigned slot_id);
    void     accept_request(unsigned slot_id);
    void     handle_response(unsigned slot_id, int64_t response_cycle);
    void     process_responses();
    void     trace_compute_state();
    void     trace_responses();
    static void trace_pulse(vp::Event &event, uint32_t value = 1);

    static bool                      power_of_two(unsigned value);
    static void                      append32(Bytes &bytes, uint32_t value);

    // MXCore interfaces
    vp::Trace            trace;
    vp::IoSlave          input_itf;
    vp::WireMaster<bool> done;
    vp::WireMaster<bool> events[MAX_CORES][NB_EVENTS];
    vp::IoMaster         tcdm_itf;

    // MXCore FSM
    vp::ClockEvent        *fsm_event;
    vp::ClockEvent        *fsm_update_event;
    vp::Register<uint32_t> reg_fsm_state;
    vp::Register<uint32_t> reg_busy;
    // State snapshots use registers; handshake/completion pulses use events.
    vp::Event wave_req, wave_gnt, wave_rsp;
    vp::Register<uint32_t> wave_addr, wave_stream;
    vp::Event wave_dotp_fire;
    vp::Register<uint32_t> wave_pipe_valid;
    vp::Event wave_result_fire;
    vp::Register<uint32_t> wave_preload_wait, wave_preload_count;
    vp::Event wave_events;
    uint32_t wave_event_bits = 0;
    uint32_t               tcdm_block_total = 0; // Planned memory transfers for this job.
    uint32_t               fsm_counter = 0;      // Transfers submitted to the TCDM port.
    int64_t                next_bus_cycle = 0;
    int64_t                fsm_updated_at = -1; // Last edge whose FIFO/state updates have settled.
    uint64_t               num_matmul = 0;

    // HWPE job control
    enum class StartupPhase { NONE, COMMITTED, ADDRESS_FIFO };
    StartupPhase startup_phase = StartupPhase::NONE;
    int64_t startup_edge = 0;
    bool startup_overlap = false;
    unsigned pending_contexts = 0, pending_contexts_before_edge = 0;
    std::array<unsigned, 2> context_cores{};
    bool compute_acknowledged = false;
    int64_t deferred_ack_at = -1, next_dispatch_at = 0;
    uint64_t next_output_id = 1, compute_output_id = 0;
    struct OutputJob {
        uint64_t id, rows, generated = 0;
        unsigned core;
        OutputFormat format;
        bool quantized, poison, standalone, bf16, repacked;
        uint32_t z_addr, sz_addr;
        std::array<uint32_t, 2> total{}, issued{};
        bool done = false, notify = false;
        int64_t notify_at = -1, start_cycle = 0;
    };
    std::deque<OutputJob> output_jobs;
    struct StandaloneFrame { uint64_t id, rows, converted = 0; };
    std::deque<StandaloneFrame> standalone_frames;
    OutputJob &compute_output() {
        for (auto &job : output_jobs) if (job.id == compute_output_id) return job;
        throw std::logic_error("MXCore compute context has no output owner");
    }
    bool finish_pending = false; // Output event precedes the registered idle state.
    bool compute_done_seen = false;
    bool data_drained = false, scale_drained = false;
    // Streamer clear stops its sources/sinks without resetting HWPE state_q.
    bool streamers_cleared = true;
    uint32_t compute_tile = 0; // HWPE tile_count_q survives a streamer clear.
    std::array<uint32_t, 3> compute_config_before_edge{}; // CTRL, tile counts, ITER_COUNT.
    uint8_t  job_id_counter = 0;
    int      job_state = 0;      // 0: free to acquire; -2: acquired, not committed.
    uint8_t  running_job_id = 0; // Readable RTL RUNNING word, modulo 256.
    uint8_t  finished_count = 0;
    uint32_t context_status = 0; // STATUS storage; survives nonzero SOFT_CLEAR.
    int64_t  running_job_update_at = -1;
    int64_t  finished_access_at = -1;
    int64_t  job_registers_clocked_at = -1;
    // Registered MMIO reads sample pre-edge FINISHED, STATUS and RUNNING.
    std::array<uint32_t, 3> job_registers_before_edge{};
    // hwpe_ctrl_slave has independent data-path and zero-write regfile clear
    // sequencers. A write at T clears consumers at T+2, T+3 and T+4.
    std::deque<int64_t> engine_clear_windows, regfile_clear_windows;
    int64_t engine_clear_requested_at = -1, regfile_clear_requested_at = -1;
    unsigned offloading_core = 0;
    bool     event_pending = false;
    uint8_t  sw_evt = 0;

    // MXCore configuration
    unsigned tcdm_bank_width;
    unsigned tcdm_bank_number;
    unsigned vs;
    unsigned npe;
    unsigned reuse;
    unsigned input_block_bytes = mxcore::DefaultInputBlockBytes;
    unsigned pipe_regs;
    unsigned preload_threshold;
    unsigned num_cores; // CPU cores with completion-event outputs.
    unsigned bandwidth;
    bool repack_streams = false;
    std::array<mxcore::FlexibleStream, NB_STREAMS> repack_streams_inputs;
    MXDotp   dotp;

    // MXCore registers
    // Software configures pointer_context; the engine sees running_context.
    std::array<std::array<uint32_t, NB_IO_REGS>, 2> config_banks{};
    unsigned pointer_context = 0, running_context = 0;
    bool slave_triggered = false, slave_working = false;
    int64_t source_enqueue_at = 0, sink_enqueue_at = 0;
    int64_t running_context_update_at = -1;
    std::array<uint32_t, NB_IO_REGS> &reg_file() { return this->config_banks[this->running_context]; }
    unsigned                         m_size = 0;
    unsigned                         n_size = 0;
    unsigned                         k_size = 0;
    uint32_t                         a_addr = 0;
    uint32_t                         b_addr = 0;
    uint32_t                         scale_a_addr = 0;
    uint32_t                         scale_b_addr = 0;
    uint32_t                         preload_addr = 0;
    uint32_t                         z_addr = 0;
    uint32_t                         scale_z_addr = 0;
    InputFormat                      src_fmt = InputFormat::E5M2;
    unsigned                         elements_per_dotp = 0;
    unsigned                         input_block_elements = mxcore::DefaultInputBlockBytes;
    OutputFormat                     output_format = OutputFormat::FP32;
    unsigned                         result_bits = 32;
    bool                             quantize_mx = false;
    bool                             block_poison = false;
    bool                             preload = false;
    bool                             standalone = false;
    bool                             standalone_input_bf16 = false;

    // MXCore meta data
    // Programmed tile counts and tile sizes in bits; checked against M/N/K, VS, NPE and Reuse.
    unsigned a_row_tiles = 0;
    unsigned b_col_tiles = 0;
    unsigned inner_tiles = 0; // Programmed K/VS, distinct from FP4 compute chunks K/(2*VS).
    unsigned inner_blocks = 0;
    unsigned sa_vec_per_block = 0;
    uint32_t a_tile_size = 0;
    uint32_t b_tile_size = 0;
    uint32_t result_tile_size = 0;
    unsigned iter_count = 0;
    unsigned in_count = 0;
    unsigned out_count = 0;

    // Next byte address of each stream; advanced when a request is enqueued.
    uint32_t                         iter_a_addr = 0;
    uint32_t                         iter_b_addr = 0;
    uint32_t                         iter_scale_a_addr = 0;
    uint32_t                         iter_scale_b_addr = 0;
    uint32_t                         iter_z_addr = 0;
    uint32_t                         iter_scale_z_addr = 0;
    uint32_t                         iter_preload_addr = 0;
    std::array<uint32_t, NB_STREAMS> stream_total{};
    std::array<uint32_t, NB_STREAMS> stream_issued{}; // Beats enqueued; drives address progression.
    uint32_t                         a_row_tile_bytes = 0;
    uint32_t                         b_matrix_bytes = 0;
    uint32_t                         scale_a_row_tile_bytes = 0;
    uint32_t                         scale_b_matrix_bytes = 0;

    uint64_t expected_bundles = 0;
    uint64_t compute_count = 0;
    uint64_t retired_count = 0;
    uint64_t expected_rows = 0;
    uint8_t  status = 0;
    unsigned partial_read_row = 0;
    unsigned partial_write_row = 0;
    unsigned result_read_row = 0;

    // Input stream metadata; array order is A, B, Scale A, Scale B.
    std::array<unsigned, NB_INPUT_STREAMS>              input_width{};
    std::array<unsigned, NB_INPUT_STREAMS>              input_push_lane{};
    std::array<unsigned, NB_INPUT_STREAMS>              input_slice{};
    std::array<unsigned, NB_INPUT_STREAMS>              input_row{};
    std::array<unsigned, NB_INPUT_STREAMS>              input_scale_repeat{};
    std::array<unsigned, NB_INPUT_STREAMS>              input_block{};
    std::array<bool, NB_INPUT_STREAMS> input_push_ready{}; // FIFO readiness sampled before the edge.
    std::array<bool, NB_INPUT_STREAMS> input_pop_pending{}; // B/SB read and write clock together.
    bool                               scale_b_short = false;

    // Output stream metadata; array order is result data, result scales.
    std::array<unsigned, NB_OUTPUT_STREAMS> output_row_bytes{};
    std::array<unsigned, NB_OUTPUT_STREAMS> output_lanes{};
    std::array<unsigned, NB_OUTPUT_STREAMS> output_slice{};
    bool                                    result_rr_counter = false;

    // MXCore buffers
    FifoLanes                           a_buffer;
    mxcore::BBuffer                     b_buffer;
    FifoLanes                           scale_a_buffer;
    mxcore::BBuffer                     scale_b_buffer;
    
    // one NPE-wide result, exception status and valid bit per stage.
    std::vector<std::vector<uint32_t>> dotp_result_buffer;
    std::vector<uint8_t>               dotp_result_status;
    std::vector<bool>                  dotp_result_valid;
    
    //Reuse x NPE FP32 bits, row validity and final-row flags.
    std::vector<std::vector<uint32_t>> partial_sum_buffer;
    std::vector<bool>                  partial_sum_valid;
    std::vector<bool>                  partial_sum_final;
    std::vector<uint64_t>              partial_sum_owner;
    std::deque<Bytes>                  result_buffer;
    std::deque<Bytes>                  result_scale_buffer;
    unsigned                           preload_row = 0;
    unsigned                           preload_word = 0;
    unsigned                           preload_count = 0;
    unsigned                           preload_final_count = 0;
    bool                               preload_wait = false;
    bool                               preload_push_ready = false;

    // Standalone input repacking bypasses the accumulation buffer and MXDOTP.
    FifoLanes                          standalone_buffer;
    unsigned                           standalone_push_lane = 0;
    unsigned                           standalone_slice = 0;
    uint32_t                           standalone_input_count = 0;
    bool                               standalone_input_done = false;

    struct ReqSlot {
        mxcore::TcdmRequest *req;
        uint8_t         *buf;
        unsigned         stream;
        mxcore_req_state state;
        uint64_t epoch;
        uint64_t owner = 0;
        int64_t  issued_at;
        int64_t  granted_at;
        int64_t available_at;
        bool response_traced = false;
    };

    std::vector<ReqSlot> req_slots;
    std::array<mxcore::HciFifo, NB_TCDM_CHANNELS> hci_fifos;
    int      denied_req_slot = -1; // Denied request awaiting grant; -1 means none.
    bool     withdrawal_warning_reported = false;
    uint64_t epoch = 0;
    int64_t last_granted_at = -1, last_response_at = -1;
    int64_t response_edge_waiting_at = -1;
};

/************************************************************
 *              Component Construction and Reset              *
 ************************************************************/

extern "C" vp::Component *gv_new(vp::ComponentConf &config) {
    return new MXCore(config);
}

MXCore::MXCore(vp::ComponentConf &config)
    : vp::Component(config), reg_fsm_state(*this, "state", 2, true, IDLE),
      reg_busy(*this, "busy", 1, true, 0),
      wave_req(*this, "timing/tcdm_req", 1),
      wave_gnt(*this, "timing/tcdm_gnt", 1),
      wave_rsp(*this, "timing/tcdm_rsp", 1),
      wave_addr(*this, "timing/tcdm_addr", 32, true, 0),
      wave_stream(*this, "timing/tcdm_stream", 3, true, 0),
      wave_dotp_fire(*this, "timing/dotp_fire", 2),
      wave_pipe_valid(*this, "timing/pipe_valid", 4, true, 0),
      wave_result_fire(*this, "timing/result_fire", 1),
      wave_preload_wait(*this, "timing/preload_wait", 1, true, 0),
      wave_preload_count(*this, "timing/preload_count", 32, true, 0),
      wave_events(*this, "timing/events", 2),
      // MXDotp has no default constructor; its arithmetic/configuration is unchanged.
      dotp(get_js_config()->get("vector_size")->get_int()) {

    // Initialize configuration.
    this->tcdm_bank_width = get_js_config()->get("tcdm_bank_width")->get_int();
    this->tcdm_bank_number = get_js_config()->get("tcdm_bank_number")->get_int();
    this->vs = get_js_config()->get("vector_size")->get_int();
    this->npe = get_js_config()->get("npe")->get_int();
    this->reuse = get_js_config()->get("reuse")->get_int();
    if (auto *block = get_js_config()->get("input_block_bytes")) {
        this->input_block_bytes = block->get_int();
    }
    this->pipe_regs = get_js_config()->get("num_pipe_regs")->get_int();
    this->preload_threshold = get_js_config()->get("preload_threshold")->get_int();
    this->num_cores = get_js_config()->get("num_cores")->get_int();
    this->bandwidth = this->tcdm_bank_width * this->tcdm_bank_number;

    if (this->pipe_regs != 4) {
        throw std::invalid_argument("MXCore requires four pipeline stages to match fpnew_mxdotp_multi_opt");
    }
    if (!mxcore::valid_input_block_bytes(this->input_block_bytes)) {
        throw std::invalid_argument("MXCore input_block_bytes must be a power of two in [2,1024]");
    }

    if (!power_of_two(this->vs) || this->vs < 2 || this->vs > 1024u || !power_of_two(this->npe) ||
        this->npe < 2u || this->npe > 1024u || !power_of_two(this->reuse) || this->reuse < 2 ||
        this->reuse > 1024u || !power_of_two(this->bandwidth) ||
        this->bandwidth < 4u ||
        this->bandwidth > 512 || this->preload_threshold > this->reuse ||
        !this->num_cores || this->num_cores > MAX_CORES) {
        throw std::invalid_argument("Unsupported MXCore VS/NPE/Reuse/pipeline/TCDM configuration");
    }

    // Initialize interfaces and the clocked FSM
    this->fsm_event = this->event_new(&MXCore::fsm_handler);
    this->fsm_update_event = this->event_new(&MXCore::fsm_update);
    this->input_itf.set_req_meth(&MXCore::req);
    this->new_slave_port("input", &this->input_itf);
    this->new_master_port("done_irq", &this->done);

    for (unsigned core = 0; core < this->num_cores; ++core) {
        for (unsigned event = 0; event < NB_EVENTS; ++event) {
            this->new_master_port("event_" + std::to_string(core) + "_" + std::to_string(event),
                                  &this->events[core][event]);
        }
    }

    this->new_master_port("tcdm", &this->tcdm_itf);
    this->tcdm_itf.set_resp_meth(&MXCore::tcdm_response);
    this->tcdm_itf.set_grant_meth(&MXCore::tcdm_grant);
    this->traces.new_trace("trace", &this->trace);
    
    this->req_slots.resize(NB_TCDM_CHANNELS * STREAM_FIFO_DEPTH);
    for (unsigned i = 0; i < this->req_slots.size(); ++i) {
        this->init_req_slot(i);
    }

    this->dotp_result_buffer.resize(this->pipe_regs);
    this->dotp_result_status.resize(this->pipe_regs);
    this->dotp_result_valid.assign(this->pipe_regs, false);
}

MXCore::~MXCore() {
    if (this->fsm_event->is_enqueued()) {
        this->event_cancel(this->fsm_event);
    }
    delete this->fsm_event;
    if (this->fsm_update_event->is_enqueued()) {
        this->event_cancel(this->fsm_update_event);
    }
    delete this->fsm_update_event;
    for (auto &slot : this->req_slots) {
        delete slot.req;
        delete[] slot.buf;
    }
}

void MXCore::clear_events() {
    if (this->done.is_bound()) {
        this->done.sync(false);
    }

    for (unsigned core = 0; core < this->num_cores; ++core) {
        for (unsigned event = 0; event < NB_EVENTS; ++event) {
            if (this->events[core][event].is_bound()) {
                this->events[core][event].sync(false);
            }
        }
    }

    this->event_pending = false;
    this->sw_evt = 0;
    this->wave_event_bits = 0;
    this->wave_events.dump(reinterpret_cast<uint8_t *>(&this->wave_event_bits));
}

void MXCore::reset(bool active) {
    if (active) {
        this->engine_clear_windows.clear();
        this->regfile_clear_windows.clear();
        this->engine_clear_requested_at = this->regfile_clear_requested_at = -1;
        this->clear_engine();
        this->clear_register_file();
        this->offloading_core = 0;
        this->num_matmul = 0;
    }
}

void MXCore::clear_engine(bool reset_controller) {
    ++this->epoch;
    this->startup_phase = StartupPhase::NONE;
    this->startup_edge = 0;
    this->pointer_context = this->running_context = 0;
    this->running_context_update_at = -1;
    this->slave_triggered = this->slave_working = false;
    this->pending_contexts = 0;
    this->deferred_ack_at = -1;
    this->compute_acknowledged = false;
    this->startup_overlap = false;
    this->source_enqueue_at = this->sink_enqueue_at = 0;
    this->fsm_updated_at = -1;
    this->response_edge_waiting_at = -1;
    this->streamers_cleared = true;
    if (reset_controller) {
        this->finish_pending = false;
        this->reg_fsm_state.set(IDLE);
        this->reg_busy.set(0);
        this->preload_wait = false;
        this->compute_tile = 0;
        this->compute_done_seen = false;
        this->data_drained = this->scale_drained = false;
        this->output_jobs.clear();
        this->standalone_frames.clear();
        this->compute_output_id = 0;
        this->next_output_id = 1;
    }

    if (this->fsm_event->is_enqueued()) {
        this->event_cancel(this->fsm_event);
    }
    if (this->fsm_update_event->is_enqueued()) {
        this->event_cancel(this->fsm_update_event);
    }

    if (this->denied_req_slot >= 0) {
        const unsigned slot_id = unsigned(this->denied_req_slot);
        if (this->req_slots[slot_id].req->try_withdraw(!reset_controller)) {
            this->denied_req_slot = -1;
            this->free_req_slot(slot_id);
            this->next_bus_cycle = this->clock.get_cycles() + 1;
        } else if (this->denied_req_slot == int(slot_id) && !this->withdrawal_warning_reported) {
            // The target may have granted while completing the clearing edge.
            // Otherwise keep its request alive until it releases ownership.
            this->trace.force_warning_no_error(
                "TCDM target cannot withdraw denied request; clear may leave an old memory access pending\n");
            this->withdrawal_warning_reported = true;
        }
    }

    for (auto &fifo : this->hci_fifos) {
        fifo.clear();
    }
    this->result_rr_counter = false;

    for (unsigned i = 0; i < this->req_slots.size(); ++i) {
        if (this->req_slots[i].state != REQ_PENDING &&
            !(this->req_slots[i].state == REQ_RETURNED &&
              this->req_slots[i].available_at > this->clock.get_cycles())) {
            this->free_req_slot(i);
        }
    }

    for (auto &input : this->repack_streams_inputs) input.bytes.clear();
    for (auto &lane : this->a_buffer) lane.clear();
    this->b_buffer.clear();
    for (auto &lane : this->scale_a_buffer) lane.clear();
    this->scale_b_buffer.clear();
    this->input_pop_pending.fill(false);
    // clear_i resets the output-buffer controller, not its RAM or MXDOTP.
    // Keep the row geometry so surviving pipeline results can still retire.
    if (reset_controller) {
        for (auto &row : this->partial_sum_buffer) std::fill(row.begin(), row.end(), 0);
    }
    std::fill(this->partial_sum_valid.begin(), this->partial_sum_valid.end(), false);
    std::fill(this->partial_sum_final.begin(), this->partial_sum_final.end(), false);
    this->in_count = this->out_count = this->partial_read_row = this->partial_write_row =
        this->result_read_row = 0;
    this->result_buffer.clear();
    this->result_scale_buffer.clear();
    this->preload_row = this->preload_word = this->preload_count = this->preload_final_count = 0;
    this->preload_push_ready = false;
    this->standalone_buffer.clear();
    this->standalone_push_lane = this->standalone_slice = this->standalone_input_count = 0;
    this->standalone_input_done = false;

    if (reset_controller) {
        for (auto &stage : this->dotp_result_buffer) stage.clear();
        this->dotp_result_valid.assign(this->pipe_regs, false);
    }
    this->job_state = 0;
    this->clear_events();
    uint32_t zero = 0;
    for (vp::Event *event : {&this->wave_req, &this->wave_gnt, &this->wave_rsp,
                            &this->wave_dotp_fire, &this->wave_result_fire}) {
        event->dump(reinterpret_cast<uint8_t *>(&zero));
    }
    this->wave_addr.set(0);
    this->wave_stream.set(0);
    this->trace_compute_state();
}

void MXCore::clear_register_file() {
    for (auto &bank : this->config_banks) bank.fill(0);
    this->context_status = 0;
    this->job_id_counter = 0;
    this->running_job_id = 0;
    this->finished_count = 0;
    this->running_job_update_at = -1;
    this->finished_access_at = -1;
    this->job_registers_clocked_at = -1;
    this->job_registers_before_edge.fill(0);
}

bool MXCore::clear_at(const std::deque<int64_t> &windows, int64_t cycle) {
    return std::any_of(windows.begin(), windows.end(), [cycle](int64_t start) {
        return start <= cycle && cycle <= start + 2;
    });
}

void MXCore::soft_clear(uint32_t value) {
    const auto now = this->clock.get_cycles();
    // s_clear is 01/10/11 after the first three edges and returns to 00
    // after the fourth. Writes sampled while it is nonzero do not restart it.
    if (this->engine_clear_requested_at < 0 || now >= this->engine_clear_requested_at + 4) {
        this->engine_clear_windows.push_back(now + 2);
        this->engine_clear_requested_at = now;
    }
    if (value == 0 && (this->regfile_clear_requested_at < 0 ||
                      now >= this->regfile_clear_requested_at + 4)) {
        this->regfile_clear_windows.push_back(now + 2);
        this->regfile_clear_requested_at = now;
    }
    this->check_state();
}

bool MXCore::clock_soft_clear() {
    const auto now = this->clock.get_cycles();
    for (auto *windows : {&this->engine_clear_windows, &this->regfile_clear_windows}) {
        while (!windows->empty() && windows->front() + 2 < now) windows->pop_front();
    }
    const bool clear_engine_now = clear_at(this->engine_clear_windows, now);
    if (clear_engine_now) {
        // state_q has no soft-clear input. A pending context can still launch
        // at this edge, even though clear wins inside the streamers themselves.
        if (this->startup_phase == StartupPhase::COMMITTED && now >= this->startup_edge) {
            this->launch_job();
        }
        // Both MXDOTP and the RAM sample old handshakes on this edge. Only
        // afterwards does clear win in FIFO/status/counter registers.
        if (!this->standalone && !this->partial_sum_buffer.empty()) {
            this->preload_push_ready = this->preload_can_push();
            this->process_compute(true);
        } else if (this->standalone && !this->streamers_cleared) {
            this->preload_push_ready = this->standalone_can_push();
            this->process_standalone(true);
        }
        this->clear_engine(false);
    }
    if (clear_at(this->regfile_clear_windows, now)) this->clear_register_file();
    // clear_engine() cancels old FSM events. Continue clocking every edge of
    // both pulses, including independently started zero-write regfile clears.
    if (!this->engine_clear_windows.empty() || !this->regfile_clear_windows.empty() ||
        this->running_job_update_at >= 0 ||
        std::any_of(this->dotp_result_valid.begin(), this->dotp_result_valid.end(),
                    [](bool valid) { return valid; })) this->check_state();
    return clear_engine_now;
}

/************************************************************
 *              Peripheral Input and Job Control              *
 ************************************************************/

vp::IoReqStatus MXCore::req(vp::Block *__this, vp::IoReq *req) {
    MXCore          *_this = static_cast<MXCore *>(__this);
    const uint64_t  address = req->get_addr();
    const unsigned  size = req->get_size();
    const unsigned  lane = address & 3;
    const unsigned context_window = address >> 8;
    const uint64_t offset = (address & 0xff) & ~uint64_t(3);
    uint8_t         *data = req->get_data();

    if (!data || !size || size > 4 || lane + size > 4 || offset >= 0x20 + 4 * NB_IO_REGS || context_window > 2) {
        return vp::IO_REQ_INVALID;
    }

    req->inc_latency(1); // Registered peripheral response
    const auto now = _this->clock.get_cycles();
    const bool clocked = _this->job_registers_clocked_at == now;
    const bool regfile_clear = clear_at(_this->regfile_clear_windows, now);
    
    uint32_t value = 0;
    if (req->get_is_write()) {
        for (unsigned i = 0; i < size; ++i) {
            value |= uint32_t(data[i]) << (8 * (lane + i));
        }

        if (offset >= 0x20) {
            if (regfile_clear) return vp::IO_REQ_OK;
            uint32_t      &reg = _this->config_banks[_this->pointer_context][(offset - 0x20) / 4];
            const uint32_t mask = uint32_t((uint64_t(1) << (size * 8)) - 1) << (lane * 8);
            reg = (reg & ~mask) | value;
        } else {
            switch (offset) {
            case 0x00: // Any write commits to the top; zero arms slave completion events.
            {
                if (clear_at(_this->engine_clear_windows, now)) break;
                int core = req->get_initiator();
                if (core == -1 && _this->num_cores == 1) {
                    core = 0;
                }

                if (core < 0 || unsigned(core) >= _this->num_cores) {
                    return vp::IO_REQ_INVALID;
                }

                try {
                    _this->commit(value == 0, unsigned(core));
                } catch (const std::exception &error) {
                    _this->trace.force_warning_no_error("Unsupported MXCore configuration: %s\n",
                                                       error.what());
                    _this->time.get_engine()->quit(1);
                    return vp::IO_REQ_INVALID;
                }
                break;
            }
            case 0x08:
                _this->finished_count = 0;
                _this->finished_access_at = now;
                break;
            case 0x14:
                _this->soft_clear(value);
                break;
            case 0x1c: // SWEVT is internal to hwpe_ctrl_slave, unused by MXCore.
                _this->sw_evt = (value & 15) < 8 ? 1u << (value & 15) : 0;
                _this->check_state();
                break;
            default:
                break;
            }
        }
    } else {
        // The mandatory read register and configuration storage both give
        // clear priority over a request sampled on a clearing edge.
        if (regfile_clear) {
            std::memset(data, 0, size);
            return vp::IO_REQ_OK;
        }
        if (offset >= 0x20) {
            value = _this->config_banks[context_window ? context_window - 1 : _this->pointer_context][(offset - 0x20) / 4];
        } else {
            switch (offset) {
            case 0x00:
                value = 0xdeadbeef;
                break; // No readable TRIGGER storage.
            case 0x04:
                value = uint32_t(_this->acquire());
                break;
            case 0x08:
                value = clocked ? _this->job_registers_before_edge[0] : _this->finished_count;
                _this->finished_count = 0;
                _this->finished_access_at = now;
                break;
            case 0x0c:
                value = clocked ? _this->job_registers_before_edge[1] : _this->context_status;
                break;
            case 0x10:
                value = clocked ? _this->job_registers_before_edge[2] : _this->running_job_id;
                break;
            default:
                break;
            }
        }
        for (unsigned i = 0; i < size; ++i) {
            data[i] = value >> (8 * (lane + i));
        }
    }
    return vp::IO_REQ_OK;
}

int32_t MXCore::acquire() {
    if (this->job_state == -2) {
        return -2; 
    }
    if ((this->job_registers_clocked_at == this->clock.get_cycles() ?
         this->pending_contexts_before_edge : this->pending_contexts) == 2) {
        return -1;
    }
    this->job_state = -2;
    return this->job_id_counter++;
}

void MXCore::commit(bool start, unsigned core) {
    if (this->pending_contexts == 2) throw std::invalid_argument("both MXCore contexts are committed; acquire before submitting");
    this->job_state = 0;
    this->context_cores[this->pointer_context] = core;
    ++this->pending_contexts;
    if (start) this->context_status |= 1u << (8 * this->pointer_context);
    this->slave_triggered = this->slave_triggered || start;
    if (this->slave_triggered) this->slave_working = true;
    if (!this->reg_busy.get() && this->startup_phase == StartupPhase::NONE && !this->finish_pending)
        this->start_next_job();
    this->pointer_context ^= 1;
    this->check_state();
}

void MXCore::start_next_job(bool overlap) {
    // Only the input/compute context changes while an older sink drains.
    // The output FIFO, RAM row ownership and accepted bus transfers stay live.
    Bytes pending_standalone;
    if (overlap && this->standalone && this->repack_streams) {
        auto &bytes = this->repack_streams_inputs[STREAM_C].bytes;
        pending_standalone.assign(bytes.begin(), bytes.end());
    }
    this->offloading_core = this->context_cores[this->running_context];
    this->a_addr = this->reg_file()[0];
    this->b_addr = this->reg_file()[1];
    this->scale_a_addr = this->reg_file()[2];
    this->scale_b_addr = this->reg_file()[3];
    this->preload_addr = this->reg_file()[4];
    this->z_addr = this->reg_file()[5];
    this->scale_z_addr = this->reg_file()[6];
    this->m_size = this->reg_file()[7] & 0x3ff;
    this->k_size = (this->reg_file()[7] >> 10) & 0xfff;
    this->n_size = (this->reg_file()[7] >> 22) & 0x3ff;
    if (!this->m_size) this->m_size = 1024;
    if (!this->n_size) this->n_size = 1024;
    const uint32_t ctrl = this->reg_file()[8];
    this->standalone = (ctrl >> 27) & 1;
    this->standalone_input_bf16 = this->standalone && ((ctrl >> 28) & 1);
    this->src_fmt = InputFormat((ctrl >> 9) & 15);
    if (!this->standalone) {
        mxcore::get_input_encoding(this->src_fmt);
    }
    const bool fp4 = this->src_fmt == InputFormat::E2M1;
    this->elements_per_dotp = (fp4 ? 2u : 1u) * this->vs;
    const unsigned block_bytes = this->standalone ? mxcore::DefaultInputBlockBytes : this->input_block_bytes;
    this->input_block_elements = (fp4 ? 2u : 1u) * block_bytes;

    // Match gwaihir's highest-output-bit priority.
    if (ctrl & (1u << 24)) {
        this->output_format = OutputFormat::BF16;
    } else if (ctrl & (1u << 23)) {
        this->output_format = OutputFormat::E5M2;
    } else if (ctrl & (1u << 22)) {
        this->output_format = OutputFormat::E4M3;
    } else if (ctrl & (1u << 21)) {
        this->output_format = OutputFormat::E2M1;
    } else {
        this->output_format = OutputFormat::FP32;
    }

    this->result_bits = mxcore::output_bits(this->output_format);
    this->quantize_mx = mxcore::output_has_scale(this->output_format);
    this->block_poison = (ctrl >> 25) & 1;
    this->preload = ((ctrl >> 26) & 1) && !this->standalone;
    this->a_row_tiles = this->reg_file()[9] & 15; // M / Reuse
    this->b_col_tiles = (this->reg_file()[9] >> 4) & 31; // N / NPE
    this->inner_tiles = (this->reg_file()[9] >> 9) & 127; // K / VS
    this->inner_blocks = (this->reg_file()[9] >> 16) & 127; // ceil(K / input_block_elements)
    this->sa_vec_per_block = (this->reg_file()[9] >> 23) & 63;
    this->a_tile_size = this->reg_file()[10];
    this->b_tile_size = this->reg_file()[11];
    this->result_tile_size = this->reg_file()[13];
    this->iter_count = this->reg_file()[15] & 0xffff; // (K / elements_per_dotp) * Reuse

    this->repack_streams = mxcore::needs_repacking(this->vs, this->npe, this->reuse, this->bandwidth,
        this->m_size, this->k_size, this->n_size, fp4 ? 4 : 8, this->input_block_bytes, this->result_bits,
        this->preload, this->standalone, this->standalone_input_bf16 ? 16 : 32);
    this->repack_streams = this->repack_streams ||
        ((this->a_addr | this->b_addr | this->scale_a_addr | this->scale_b_addr |
          this->preload_addr | this->z_addr | this->scale_z_addr) & 3);

    if (!this->repack_streams && fp4 && !this->standalone && this->vs != 32) {
        throw std::invalid_argument("gwaihir FP4 input requires hardware VS=32");
    }

    const unsigned op = (ctrl >> 3) & 31;
    // Existing numerical contract: RNE, floating MXDOTP, FP32 accumulation.
    // SDOTP=19 is the workspace testbench encoding; MXDOTPF=22 is accepted too.
    if (!this->standalone &&
        ((ctrl & 7) || ((ctrl >> 13) & 15) || (op != 19 && op != 22) || (ctrl & (1u << 20)))) {
        throw std::invalid_argument("requires RNE, SDOTP/MXDOTPF, FP32 destination and flush=0");
    }

    if (!this->m_size || !this->n_size || this->m_size % this->reuse || this->n_size % this->npe) {
        throw std::invalid_argument("requires full Reuse/NPE tiles");
    }

    // A single short-K tile finishes before the fixed RTL scale reuse counters
    // need to advance to the next tile. Keep other partial-block jobs unsupported.
    const bool single_short_block = this->k_size < this->input_block_elements &&
                                    this->m_size == this->reuse && this->n_size == this->npe;
    if (!this->repack_streams && !this->standalone &&
        (!this->k_size || this->k_size % this->elements_per_dotp ||
         (this->k_size % this->input_block_elements && !single_short_block) ||
         this->k_size / this->elements_per_dotp * uint64_t(this->reuse) > 65535)) {
        throw std::invalid_argument(
            "requires complete input vectors, a 16-bit iteration count, and full scale blocks "
            "except for a single short-K output tile");
    }

    const unsigned input_bits = fp4 ? 4u : 8u;
    const unsigned compute_chunks = this->standalone ? 0 : this->k_size / this->elements_per_dotp;
    if (!this->repack_streams && (this->a_row_tiles != this->m_size / this->reuse || this->b_col_tiles != this->n_size / this->npe ||
        this->result_tile_size != this->reuse * this->npe * this->result_bits ||
        (this->quantize_mx && this->reg_file()[14] != this->reuse * (this->npe / 32) * 8))) {
        throw std::invalid_argument("inconsistent programmed output tile counts/sizes");
    }

    if (!this->repack_streams && !this->standalone &&
        (this->inner_tiles != this->k_size / this->vs ||
         this->inner_blocks != (this->k_size + this->input_block_elements - 1) / this->input_block_elements ||
         this->a_tile_size != this->reuse * this->vs * input_bits ||
         this->b_tile_size != this->npe * this->vs * input_bits ||
         this->iter_count != compute_chunks * this->reuse ||
         this->sa_vec_per_block != std::min(this->input_block_bytes / this->vs, compute_chunks))) {
        throw std::invalid_argument("inconsistent programmed GEMM tile sizes/iteration count");
    }

    const unsigned c_bits = this->standalone_input_bf16 ? 16 : 32;
    if ((this->preload || this->standalone) &&
        this->reg_file()[12] != this->reuse * this->npe * c_bits) {
        throw std::invalid_argument("inconsistent programmed C input tile size");
    }
    if (!this->repack_streams && this->preload && this->npe * 4 < this->bandwidth) {
        throw std::invalid_argument("Preload requires NPE*32 >= TCDM width");
    }

    if (!this->tcdm_itf.is_bound()) {
        throw std::logic_error("connect MXCore TCDM before triggering");
    }

    if (this->repack_streams) {
        if (!this->standalone && (!this->k_size || this->k_size % this->elements_per_dotp))
            throw std::invalid_argument("Flexible GEMM requires complete VS input vectors");
        this->a_row_tiles = this->m_size / this->reuse;
        this->b_col_tiles = this->n_size / this->npe;
        this->inner_tiles = this->k_size / this->vs;
        this->inner_blocks = (this->k_size + this->input_block_elements - 1) / this->input_block_elements;
        this->iter_count = compute_chunks * this->reuse;
    }
    this->init_mxcore_meta_data();
    if (!overlap) ++this->epoch;
    this->status = 0;
    this->in_count = this->out_count = this->partial_read_row = this->partial_write_row = 0;
    this->expected_rows = uint64_t(this->m_size) * this->n_size / this->npe;
    this->expected_bundles = this->expected_rows * compute_chunks;
    this->compute_count = this->retired_count = 0;
    this->compute_tile = 0;
    this->compute_done_seen = this->compute_acknowledged = false;
    this->deferred_ack_at = -1;
    if (overlap) this->discard_input_padding();
    this->init_input_buffers();
    if (!pending_standalone.empty())
        this->repack_streams_inputs[STREAM_C].bytes.insert(
            this->repack_streams_inputs[STREAM_C].bytes.end(), pending_standalone.begin(), pending_standalone.end());
    if (!overlap) {
        this->data_drained = this->scale_drained = false;
        this->result_read_row = 0;
        this->init_output_buffers();
        this->partial_sum_buffer.assign(this->standalone ? 0 : this->reuse, std::vector<uint32_t>(this->npe));
        this->partial_sum_valid.assign(this->standalone ? 0 : this->reuse, false);
        this->partial_sum_final.assign(this->standalone ? 0 : this->reuse, false);
        this->partial_sum_owner.assign(this->standalone ? 0 : this->reuse, 0);
        this->preload_row = this->preload_word = this->preload_count = this->preload_final_count = 0;
        this->standalone_buffer.clear();
        this->standalone_frames.clear();
        this->standalone_push_lane = this->standalone_slice = 0;
        const unsigned width = this->npe * c_bits / 8;
        if (this->standalone && !(this->standalone_input_bf16 && width == this->bandwidth))
            this->standalone_buffer.assign(std::max(1u, width / this->bandwidth), {});
        this->result_rr_counter = false;
        for (auto &fifo : this->hci_fifos) fifo.clear();
        this->sink_enqueue_at = 0;
    }
    this->preload_wait = overlap && this->preload;
    this->preload_push_ready = false;
    this->standalone_input_count = 0;
    this->standalone_input_done = false;
    for (auto &stage : this->dotp_result_buffer) stage.clear();
    this->dotp_result_valid.assign(this->pipe_regs, false);
    std::fill(this->dotp_result_status.begin(), this->dotp_result_status.end(), 0);
    OutputJob output{};
    output.id = this->next_output_id++;
    output.rows = this->expected_rows;
    output.core = this->offloading_core;
    output.format = this->output_format;
    output.quantized = this->quantize_mx;
    output.poison = this->block_poison;
    output.standalone = this->standalone;
    output.bf16 = this->standalone_input_bf16;
    output.repacked = this->repack_streams;
    output.z_addr = this->z_addr;
    output.sz_addr = this->scale_z_addr;
    output.total = {this->stream_total[STREAM_Z], this->stream_total[STREAM_SZ]};
    output.start_cycle = this->clock.get_cycles() + 1;
    this->compute_output_id = output.id;
    this->output_jobs.push_back(output);
    if (this->standalone) this->standalone_frames.push_back({output.id, output.rows, 0});
    this->trace_compute_state();
    this->startup_overlap = overlap;
    this->source_enqueue_at = overlap ? this->clock.get_cycles() + 3 : 0;
    // TRIGGER clocks counter_pending first. MXCoreIdle consumes that pending
    // context at the next edge; busy must not rise inside the MMIO callback.
    this->startup_phase = StartupPhase::COMMITTED;
    this->startup_edge = this->clock.get_cycles() + 1;
    this->streamers_cleared = false;
    this->check_state();
}

void MXCore::launch_job() {
    this->reg_fsm_state.set(PRELOAD);
    this->reg_busy.set(1);
    this->preload_wait = this->preload;
    this->trace_compute_state();
    this->trace.msg(vp::TraceLevel::DEBUG,
                    "MXCore start: M=%u K=%u N=%u VS=%u NPE=%u Reuse=%u BW=%uB/cycle "
                    "pipe=%u standalone=%u C=%u-bit\n", this->m_size,
                    this->k_size, this->n_size, this->vs, this->npe, this->reuse, this->bandwidth,
                    this->pipe_regs, unsigned(this->standalone), this->standalone_input_bf16 ? 16u : 32u);
}

bool MXCore::output_compatible() const {
    if (this->output_jobs.empty()) return true;
    const auto &regs = this->config_banks[this->running_context];
    const uint32_t ctrl = regs[8];
    const OutputFormat format = ctrl & (1u << 24) ? OutputFormat::BF16 :
        ctrl & (1u << 23) ? OutputFormat::E5M2 : ctrl & (1u << 22) ? OutputFormat::E4M3 :
        ctrl & (1u << 21) ? OutputFormat::E2M1 : OutputFormat::FP32;
    const auto &old = this->output_jobs.front();
    const bool standalone = (ctrl >> 27) & 1;
    if (format != old.format || bool((ctrl >> 25) & 1) != old.poison ||
        standalone != old.standalone || (standalone && bool((ctrl >> 28) & 1) != old.bf16)) return false;
    const unsigned m = (regs[7] & 1023) ? regs[7] & 1023 : 1024;
    const unsigned n = (regs[7] >> 22) ? regs[7] >> 22 : 1024;
    const unsigned k = (regs[7] >> 10) & 4095;
    const bool fp4 = ((ctrl >> 9) & 15) == unsigned(InputFormat::E2M1);
    bool repacked = mxcore::needs_repacking(this->vs, this->npe, this->reuse, this->bandwidth,
        m, k, n, fp4 ? 4 : 8, this->input_block_bytes, mxcore::output_bits(format), (ctrl >> 26) & 1, standalone,
        standalone && ((ctrl >> 28) & 1) ? 16 : 32);
    repacked = repacked || ((regs[0] | regs[1] | regs[2] | regs[3] | regs[4] | regs[5] | regs[6]) & 3);
    // The extended byte adapter and RTL lane arrays have different storage
    // geometry; finish the older context before switching that adapter.
    return repacked == old.repacked;
}

void MXCore::discard_input_padding() {
    for (unsigned channel : {0u, 1u, 2u, 3u, 5u}) {
        auto &fifo = this->hci_fifos[channel];
        for (unsigned id : fifo.responses) this->free_req_slot(id);
        fifo.responses.clear();
        if (fifo.held_response >= 0) this->free_req_slot(unsigned(fifo.held_response));
        fifo.held_response = -1;
    }
}

void MXCore::try_start_job() {
    if (!this->pending_contexts || this->startup_phase != StartupPhase::NONE ||
        this->running_context_update_at >= 0 || this->finish_pending) return;
    if (!this->reg_busy.get()) { this->start_next_job(); return; }
    if (this->streamers_cleared || !this->compute_done_seen ||
        (!this->compute_acknowledged && this->slave_working) ||
        this->clock.get_cycles() < this->next_dispatch_at || this->output_jobs.size() >= 2 ||
        !this->output_compatible()) return;
    for (unsigned channel : {0u, 1u, 2u, 3u, 5u})
        if (!this->hci_fifos[channel].requests.empty()) return;
    this->start_next_job(true);
}

void MXCore::clock_job_registers() {
    const auto now = this->clock.get_cycles();
    this->job_registers_before_edge = {this->finished_count, this->context_status, this->running_job_id};
    this->pending_contexts_before_edge = this->pending_contexts;
    this->job_registers_clocked_at = now;
    for (auto &job : this->output_jobs) {
        if (job.notify_at >= 0 && now >= job.notify_at) {
            job.notify = true;
            job.notify_at = -1;
        }
    }
    if (this->slave_triggered && this->pending_contexts && !this->compute_acknowledged)
        this->slave_working = true;
    if (this->running_context_update_at >= 0 && now >= this->running_context_update_at) {
        this->running_context ^= 1;
        this->running_context_update_at = -1;
    }
    if (this->running_job_update_at >= 0) {
        if (now >= this->running_job_update_at) {
            ++this->running_job_id;
            this->running_job_update_at = -1;
        } else {
            this->check_state();
        }
    }
}

void MXCore::complete_compute(bool notify) {
    const auto now = this->clock.get_cycles();
    auto &output = this->compute_output();
    this->compute_acknowledged = true;
    if (this->pending_contexts) --this->pending_contexts;
    this->next_dispatch_at = now + 1;
    this->slave_working = false;
    this->context_status &= ~(0xffu << (8 * this->running_context));
    this->running_context_update_at = now + 1;
    // hwpe_ctrl_regfile gives FINISHED accesses priority over true_done.
    if (this->finished_access_at != now && this->finished_count < 2) {
        ++this->finished_count;
    }
    // true_done -> running_job_id_incr -> running_job_id -> RUNNING word.
    // FINISHED/STATUS update at true_done; the readable RUNNING word is two
    // edges later. Keep that delay even if output completes in the meantime.
    this->running_job_update_at = now + 2;
    // The slave's event FF gives clear_o priority over true_done, whereas a
    // nonzero soft clear leaves the regfile's FINISHED/RUNNING path enabled.
    if (!notify) return;
    output.notify_at = now + 1;
    if (this->events[output.core][0].is_bound()) {
        this->events[output.core][0].sync(true);
    }
    this->wave_event_bits |= 1;
    this->wave_events.dump(reinterpret_cast<uint8_t *>(&this->wave_event_bits));
    this->event_pending = true;
}

void MXCore::note_compute_done(bool clearing) {
    if (this->compute_done_seen) return;
    this->compute_done_seen = true;
    auto &output = this->compute_output();
    output.done = true;
    this->next_dispatch_at = this->clock.get_cycles() + 1;
    if (!this->streamers_cleared && this->slave_working) {
        if (this->output_jobs.front().id == output.id) this->complete_compute(!clearing);
        // ComputeAndOutput retains compute_pending until the older sink has
        // latched its successor. The context is not free before that ack.
    }
}

void MXCore::finish_job() {
    const OutputJob output = this->output_jobs.front();
    this->output_jobs.pop_front();
    ++this->num_matmul;
    const auto cycles = this->clock.get_cycles() - output.start_cycle;
    this->trace.msg(vp::TraceLevel::INFO, "MXCore output %llu finished after %lld cycles\n",
                    (unsigned long long)output.id, (long long)cycles);
    if (output.notify) {
        if (this->events[output.core][1].is_bound()) this->events[output.core][1].sync(true);
        if (this->done.is_bound()) this->done.sync(true);
        this->wave_event_bits |= 2;
        this->wave_events.dump(reinterpret_cast<uint8_t *>(&this->wave_event_bits));
        this->event_pending = true;
    }
    if (!this->output_jobs.empty()) {
        this->data_drained = this->scale_drained = false;
        this->output_slice.fill(0);
        this->sink_enqueue_at = this->clock.get_cycles() + 3;
        if (this->compute_done_seen && !this->compute_acknowledged && this->slave_working)
            this->deferred_ack_at = this->clock.get_cycles() + 1;
    } else {
        // Only the last output causes stream_clear. Intermediate outputs must
        // retain the next job's requests, response ownership and RAM contents.
        ++this->epoch;
        this->finish_pending = true;
    }
    this->check_state();
}

void MXCore::check_completion() {
    if (this->reg_busy.get() && !this->finish_pending && this->finished()) this->finish_job();
}

void MXCore::init_flexible_meta_data() {
    const unsigned groups = this->scale_groups_per_vector();
    const unsigned c_bytes = this->npe * (this->standalone_input_bf16 ? 2 : 4);
    const unsigned widths[NB_STREAMS] = {this->vs, this->vs * this->npe,
        groups * this->reuse, groups * this->npe, 1, 1, c_bytes};
    for (unsigned i = 0; i < NB_STREAMS; ++i)
        this->repack_streams_inputs[i].configure(widths[i], this->bandwidth);
    const unsigned input_bits = this->src_fmt == InputFormat::E2M1 ? 4 : 8;
    const unsigned a_row_bytes = this->reuse * this->k_size * input_bits / 8;
    const unsigned b_bytes = this->n_size * this->k_size * input_bits / 8;
    const unsigned sa_row_bytes = this->reuse * this->inner_blocks;
    const unsigned sb_bytes = this->n_size * this->inner_blocks;
    if (!this->standalone) {
        for (unsigned row = 0; row < this->a_row_tiles; ++row) {
            for (unsigned col = 0; col < this->b_col_tiles; ++col) {
                this->repack_streams_inputs[STREAM_A].add(this->a_addr + row * a_row_bytes, a_row_bytes);
                this->repack_streams_inputs[STREAM_SA].add(this->scale_a_addr + row * sa_row_bytes, sa_row_bytes);
            }
            this->repack_streams_inputs[STREAM_B].add(this->b_addr, b_bytes);
            this->repack_streams_inputs[STREAM_SB].add(this->scale_b_addr, sb_bytes);
        }
    }
    if (this->preload || this->standalone) {
        this->repack_streams_inputs[STREAM_C].add(this->preload_addr,
            this->m_size * this->n_size * (this->standalone_input_bf16 ? 2 : 4));
    }
    this->stream_total.fill(0);
    this->stream_issued.fill(0);
    for (unsigned i : {STREAM_A, STREAM_B, STREAM_SA, STREAM_SB, STREAM_C})
        this->stream_total[i] = this->repack_streams_inputs[i].beats(this->bandwidth);
    const uint64_t result_bytes = uint64_t(this->m_size) * this->n_size * this->result_bits / 8;
    const uint64_t scale_bytes = uint64_t(this->m_size) * this->b_col_tiles * ((this->npe + 31) / 32);
    this->stream_total[STREAM_Z] = (result_bytes + this->bandwidth - 1) / this->bandwidth;
    this->stream_total[STREAM_SZ] = this->quantize_mx ?
        (scale_bytes + this->bandwidth - 1) / this->bandwidth : 0;
    this->iter_z_addr = this->z_addr;
    this->iter_scale_z_addr = this->scale_z_addr;
    this->fsm_counter = 0;
    this->tcdm_block_total = 0;
    for (unsigned count : this->stream_total) this->tcdm_block_total += count;
}

// i_streamer
void MXCore::init_mxcore_meta_data() {
    if (this->repack_streams) { this->init_flexible_meta_data(); return; }
    const uint64_t ar = this->a_row_tiles, bc = this->b_col_tiles, kt = this->inner_tiles,
                   kb = this->inner_blocks;
    const uint64_t bw = this->bandwidth * 8, a_tile = this->a_tile_size, b_tile = this->b_tile_size,
                   z_tile = this->result_tile_size;
    // INNER_TILES retains K/VS; FP4 tile sizes contain four bits per element.
    const uint64_t arow = a_tile * kt, bmat = b_tile * kt * bc;
    // E8M0 scales: ceil(K/32) blocks for FP8, ceil(K/64) for FP4.
    const uint64_t satile = this->reuse * 8, sarow = satile * kb, samat = sarow * ar,
                   sbmat = this->npe * 8 * kb * bc;

    if (z_tile * ar * bc % bw ||
        ((this->preload || this->standalone) && uint64_t(this->reg_file()[12]) * ar * bc % bw) ||
        (!this->standalone && (arow % bw || bmat % bw || (sbmat >= bw && sbmat % bw)))) {
        throw std::invalid_argument("Job requires integral RTL stream beats");
    }

    if (!this->standalone && satile > bw && ar != 1) {
        throw std::invalid_argument("RTL large ScaleA branch supports one row tile");
    }

    if (!this->standalone && satile <= bw && sarow % bw && (bc > 1 || samat > bw)) {
        throw std::invalid_argument("RTL ScaleA row-tile replay requires integral beats");
    }

    if (!this->standalone && sbmat < bw && kb * bc * ar != 1) {
        throw std::invalid_argument("RTL short ScaleB buffer cannot replay additional groups");
    }

    const uint64_t scale_bytes = uint64_t(this->m_size) * this->n_size / 32;
    if (this->quantize_mx && (this->bandwidth < this->npe / 32 ||
                                  (scale_bytes >= this->bandwidth && scale_bytes % this->bandwidth))) {
        throw std::invalid_argument("RTL scale output needs supported integral/tail packing");
    }

    this->a_row_tile_bytes = arow / 8;
    this->b_matrix_bytes = bmat / 8;
    this->scale_a_row_tile_bytes = sarow / 8;
    this->scale_b_matrix_bytes = sbmat / 8;

    this->iter_a_addr = this->a_addr;
    this->iter_b_addr = this->b_addr;
    this->iter_scale_a_addr = this->scale_a_addr;
    this->iter_scale_b_addr = this->scale_b_addr;
    this->iter_z_addr = this->z_addr;
    this->iter_scale_z_addr = this->scale_z_addr;
    this->iter_preload_addr = this->preload_addr;
    this->stream_total.fill(0);
    this->stream_issued.fill(0);
    this->fsm_counter = 0;
    this->tcdm_block_total =
        this->get_routine_access_block_number() + this->get_storing_access_block_number();

    const uint32_t bases[NB_STREAMS] = {this->a_addr,       this->b_addr, this->scale_a_addr,
                                        this->scale_b_addr, this->z_addr, this->scale_z_addr,
                                        this->preload_addr};

    for (unsigned stream = 0; stream < NB_STREAMS; ++stream) {
        if (uint64_t(bases[stream]) + uint64_t(this->stream_total[stream]) * this->bandwidth >
            uint64_t(UINT32_MAX) + 1) {
            throw std::invalid_argument("MXCore stream address/count overflow");
        }
    }
}

uint32_t MXCore::get_routine_access_block_number() {
    this->stream_total[STREAM_C] =
        (this->preload || this->standalone)
            ? uint64_t(this->reg_file()[12]) * this->a_row_tiles * this->b_col_tiles /
                  (this->bandwidth * 8)
            : 0;
    if (this->standalone) {
        // The four GEMM sources never start in standalone mode.
        return this->stream_total[STREAM_C];
    }

    this->stream_total[STREAM_A] =
        uint64_t(this->a_row_tile_bytes) * this->a_row_tiles * this->b_col_tiles / this->bandwidth;
    this->stream_total[STREAM_B] = uint64_t(this->b_matrix_bytes) * this->a_row_tiles / this->bandwidth;

    if (this->reuse > this->bandwidth) {
        this->stream_total[STREAM_SA] = uint64_t(this->reuse) *
                                        this->sa_vec_per_block * this->inner_blocks *
                                        this->b_col_tiles / this->bandwidth;
    } else {
        this->stream_total[STREAM_SA] =
            (uint64_t(this->scale_a_row_tile_bytes) * this->a_row_tiles * this->b_col_tiles +
             this->bandwidth - 1) /
            this->bandwidth;
    }

    this->stream_total[STREAM_SB] =
        this->scale_b_matrix_bytes < this->bandwidth
            ? 1
            : uint64_t(this->scale_b_matrix_bytes) * this->a_row_tiles / this->bandwidth;

    return this->stream_total[STREAM_A] + this->stream_total[STREAM_B] + this->stream_total[STREAM_SA] +
           this->stream_total[STREAM_SB] + this->stream_total[STREAM_C];
}

uint32_t MXCore::get_storing_access_block_number() {
    this->stream_total[STREAM_Z] =
        uint64_t(this->result_tile_size) * this->a_row_tiles * this->b_col_tiles / (this->bandwidth * 8);
    const uint64_t scale_bytes = uint64_t(this->m_size) * this->n_size / 32;
    this->stream_total[STREAM_SZ] =
        this->quantize_mx ? std::max(uint64_t(1), scale_bytes / this->bandwidth) : 0;
    return this->stream_total[STREAM_Z] + this->stream_total[STREAM_SZ];
}

/************************************************************
 *                TCDM Requests and Responses                 *
 ************************************************************/

void MXCore::init_req_slot(unsigned slot_id) {
    ReqSlot &slot = this->req_slots[slot_id];
    slot.req = new mxcore::TcdmRequest();
    slot.buf = new uint8_t[this->bandwidth];
    slot.stream = STREAM_A;
    slot.state = REQ_FREE;
    slot.epoch = 0;
    slot.issued_at = 0;
    slot.granted_at = -1;
    slot.available_at = 0;
    slot.req->arg_alloc(1);
    std::memcpy(slot.req->arg_get(0), &slot_id, sizeof(slot_id));
}

bool MXCore::issue_slot_gate_ok(unsigned stream) {
    return this->hci_fifos[hci_channel(stream)].request_push_ready(this->clock.get_cycles());
}

unsigned MXCore::hci_channel(unsigned stream) {
    // Z and SZ enter the same outgoing FIFO after i_result_fifo_mux.
    return stream == STREAM_C ? 5 : stream == STREAM_SZ ? STREAM_Z : stream;
}

int MXCore::response_arrival(unsigned channel) {
    const auto now = this->clock.get_cycles();
    int arrival = -1;
    for (unsigned i = 0; i < this->req_slots.size(); ++i) {
        const ReqSlot &slot = this->req_slots[i];
        if (slot.epoch != this->epoch || slot.state != REQ_RETURNED ||
            hci_channel(slot.stream) != channel || slot.available_at > now || slot.issued_at >= now) {
            continue;
        }
        if (arrival >= 0) {
            throw std::logic_error("multiple MXCore HCI responses on one channel in one cycle");
        }
        arrival = int(i);
    }
    return arrival;
}

bool MXCore::response_consumer_ready(unsigned channel) const {
    const auto &responses = this->hci_fifos[channel].responses;
    if ((channel < NB_INPUT_STREAMS || channel == hci_channel(STREAM_C)) && !responses.empty() &&
        this->req_slots[responses.front()].owner != this->compute_output_id) return true;
    return channel < NB_INPUT_STREAMS ? this->input_push_ready[channel]
           : channel == hci_channel(STREAM_C) ? this->preload_push_ready : true;
}

unsigned MXCore::alloc_req_slot(unsigned stream) {
    unsigned i = 0;
    while (i < this->req_slots.size() && this->req_slots[i].state != REQ_FREE) {
        ++i;
    }
    if (i == this->req_slots.size()) {
        this->req_slots.emplace_back();
        this->init_req_slot(i);
    }
    ReqSlot &slot = this->req_slots[i];
    slot.state = REQ_QUEUED;
    slot.granted_at = -1;
    slot.stream = stream;
    slot.epoch = this->epoch;
    const bool output = stream == STREAM_Z || stream == STREAM_SZ;
    slot.owner = output ? this->output_jobs.front().id : this->compute_output_id;
    slot.available_at = this->clock.get_cycles() + 1;
    slot.response_traced = false;
    slot.req->prepare(output ? this->output_jobs.front().repacked : this->repack_streams);
    slot.req->set_data(slot.buf);
    slot.req->status = vp::IO_REQ_OK;
    this->hci_fifos[hci_channel(stream)].push_request(i, this->clock.get_cycles());
    return i;
}

void MXCore::free_req_slot(unsigned slot_id) {
    this->req_slots[slot_id].state = REQ_FREE;
    this->req_slots[slot_id].available_at = 0;
}

void MXCore::check_response_deadlines() {
    const auto now = this->clock.get_cycles();
    for (const ReqSlot &slot : this->req_slots) {
        if (slot.state == REQ_PENDING && slot.granted_at >= 0) {
            if (now > slot.granted_at + 1) {
                this->trace.fatal("MXCore HCI requires a 1-cycle response after grant "
                                  "(grant=%lld, missing at cycle=%lld, addr=0x%llx)\n",
                                  (long long)slot.granted_at, (long long)now,
                                  (unsigned long long)slot.req->get_addr());
            }
            // Check missing callbacks only after their edge has elapsed, so
            // callback order within the required response edge is irrelevant.
            this->check_state();
        } else if (slot.state == REQ_RETURNED && slot.available_at > now) {
            this->check_state();
        }
    }
}

void MXCore::enqueue_read_requests() {
    if (this->clock.get_cycles() < this->source_enqueue_at) return;
    for (unsigned i = 0; i < NB_INPUT_STREAMS; ++i) {
        if (!this->stream_done(i) && this->issue_slot_gate_ok(i)) {
            ReqSlot &slot = this->req_slots[this->alloc_req_slot(i)];
            slot.req->set_addr(this->next_addr(i));
            slot.req->set_size(this->repack_streams ? this->repack_streams_inputs[i].last_bytes : this->bandwidth);
            slot.req->set_is_write(false);
        }
    }
}

void MXCore::enqueue_preload_request() {
    if (this->clock.get_cycles() < this->source_enqueue_at) return;
    if (!(this->preload || this->standalone) || this->stream_done(STREAM_C) ||
        !this->issue_slot_gate_ok(STREAM_C)) {
        return;
    }
    ReqSlot &slot = this->req_slots[this->alloc_req_slot(STREAM_C)];
    slot.req->set_addr(this->next_addr(STREAM_C));
    slot.req->set_size(this->repack_streams ? this->repack_streams_inputs[STREAM_C].last_bytes : this->bandwidth);
    slot.req->set_is_write(false);
}

void MXCore::enqueue_write_request(bool z, bool sz) {
    if (this->clock.get_cycles() < this->sink_enqueue_at) return;
    if ((!z && !sz) || !this->issue_slot_gate_ok(STREAM_Z)) {
        return;
    }
    // hci_core_mux_dynamic's winner loop keeps the last requesting entry.
    // With rr_counter=0, simultaneous Z/SZ requests select SZ first.
    const unsigned i = z && (!sz || this->result_rr_counter) ? STREAM_Z : STREAM_SZ;
    const unsigned slot_id = this->alloc_req_slot(i);
    ReqSlot       &slot = this->req_slots[slot_id];
    const unsigned size = this->process_iter_instruction(slot.buf, i);
    slot.req->set_addr(this->next_addr(i));
    slot.req->set_size(size);
    slot.req->set_is_write(true);
    // The sink's registered done pulse and the controller's drained latch
    // form one continuous condition once the last beat enters the HCI FIFO.
    if (this->stream_done(i)) {
        (i == STREAM_Z ? this->data_drained : this->scale_drained) = true;
    }
    // Rotate only when a competing request loses an accepted FIFO push.
    if (z && sz) {
        this->result_rr_counter = !this->result_rr_counter;
    }
}

void MXCore::handle_response(unsigned slot_id, int64_t response_cycle) {
    ReqSlot &slot = this->req_slots[slot_id];
    if (slot.state != REQ_PENDING || slot.granted_at < 0 || response_cycle != slot.granted_at + 1) {
        this->trace.fatal("MXCore HCI requires a 1-cycle response after grant "
                          "(grant=%lld, response=%lld, addr=0x%llx)\n",
                          (long long)slot.granted_at, (long long)response_cycle,
                          (unsigned long long)slot.req->get_addr());
    }
    if (slot.req->status == vp::IO_REQ_INVALID) {
        this->trace.fatal("MXCore TCDM request failed\n");
    }
    slot.state = REQ_RETURNED;
    // Physical r_valid time. process_responses() clocks the independent HCI
    // response FIFO before the data can reach the downstream input FIFO.
    slot.available_at = response_cycle;
    this->trace_responses();
    this->check_state();
    if (this->response_edge_waiting_at == response_cycle && !this->fsm_update_event->is_enqueued()) {
        this->event_enqueue(this->fsm_update_event, 0);
    }
}

void MXCore::tcdm_response(vp::Block *__this, vp::IoReq *req) {
    MXCore  *_this = static_cast<MXCore *>(__this);
    unsigned slot_id;
    std::memcpy(&slot_id, req->arg_get(0), sizeof(slot_id));
    // An asynchronous callback is the physical r_valid edge. Waiting for
    // grant is unrestricted; response timing is measured from that grant.
    const ReqSlot &slot = _this->req_slots[slot_id];
    const int64_t  response_cycle =
        _this->clock.get_cycles();
    if (slot.issued_at + int64_t(req->get_full_latency()) > response_cycle) {
        _this->trace.fatal("MXCore HCI callback carries latency beyond its 1-cycle response edge\n");
    }
    _this->handle_response(slot_id, response_cycle);
}

void MXCore::tcdm_grant(vp::Block *__this, vp::IoReq *req) {
    MXCore *_this = static_cast<MXCore *>(__this);
    if (_this->denied_req_slot >= 0 && _this->req_slots[_this->denied_req_slot].req == req) {
        _this->accept_request(unsigned(_this->denied_req_slot));
        // A grant on the clearing edge is still a physical bus transfer,
        // even when clear has already invalidated its downstream context.
        const auto &slot = _this->req_slots[_this->denied_req_slot];
        _this->wave_addr.set(uint32_t(req->get_addr()));
        _this->wave_stream.set(slot.stream);
        trace_pulse(_this->wave_gnt);
        uint32_t zero = 0;
        _this->wave_req.dump_next(reinterpret_cast<uint8_t *>(&zero), 1);
        _this->denied_req_slot = -1;
        // A delayed grant occupies this cycle's wide port, even if the FSM
        // executes later in the same cycle.
        _this->next_bus_cycle = std::max(_this->next_bus_cycle, _this->clock.get_cycles() + 1);
        // Memory can grant after fsm_update() at this same edge. Once the
        // outgoing FIFO pops, job_done may assert without another clock edge.
        // If the FSM has not run yet, let it clock incoming responses first.
        if (_this->fsm_updated_at == _this->clock.get_cycles()) {
            _this->check_completion();
        }
    }
    _this->check_state(); // Ownership stays with memory; a grant never resubmits the request.
}

int MXCore::arbitrate_request() {
    const auto now = this->clock.get_cycles();
    if (this->denied_req_slot >= 0 || now < this->next_bus_cycle) {
        return -1;
    }

    for (unsigned stream : {STREAM_C, STREAM_A, STREAM_B, STREAM_SA, STREAM_SB, STREAM_Z}) {
        const unsigned channel = hci_channel(stream);
        const auto &fifo = this->hci_fifos[channel];
        if (fifo.requests.empty()) {
            continue;
        }
        const unsigned index = fifo.requests.front();
        const ReqSlot &slot = this->req_slots[index];
        if (slot.state == REQ_QUEUED && slot.available_at <= now &&
            fifo.can_issue(this->response_arrival(channel) >= 0,
                           this->response_consumer_ready(channel))) {
            return index;
        }
    }
    return -1;
}

void MXCore::issue_request(unsigned slot_id) {
    const auto now = this->clock.get_cycles();
    ReqSlot   &slot = this->req_slots[slot_id];
    const auto &requests = this->hci_fifos[hci_channel(slot.stream)].requests;
    if (requests.empty() || requests.front() != slot_id) {
        throw std::logic_error("MXCore HCI issue order mismatch");
    }
    slot.state = REQ_PENDING;
    slot.issued_at = now;
    ++this->fsm_counter;
    slot.available_at = INT64_MAX;
    uint32_t one = 1;
    this->wave_addr.set(uint32_t(slot.req->get_addr()));
    this->wave_stream.set(slot.stream);
    this->wave_req.dump(reinterpret_cast<uint8_t *>(&one));
    const auto response = this->tcdm_itf.req(slot.req);
    this->next_bus_cycle = now + std::max(uint64_t(1), slot.req->get_duration());
    if (response == vp::IO_REQ_OK || response == vp::IO_REQ_PENDING) {
        // Both statuses accept the request immediately; DENIED waits for grant().
        this->accept_request(slot_id);
        trace_pulse(this->wave_gnt);
        uint32_t zero = 0;
        this->wave_req.dump_next(reinterpret_cast<uint8_t *>(&zero), 1);
    }
    if (response == vp::IO_REQ_OK) {
        if (slot.req->get_full_latency() > 1) {
            this->trace.fatal("MXCore HCI requires a 1-cycle response after grant; "
                              "synchronous target latency=%llu\n",
                              (unsigned long long)slot.req->get_full_latency());
        }
        // A combinational IO target supplies data immediately. The HCI
        // boundary still presents it on the next edge, as in the RTL.
        this->handle_response(slot_id, now + 1);
    } else if (response == vp::IO_REQ_DENIED) {
        this->denied_req_slot = slot_id;
    } else if (response != vp::IO_REQ_PENDING) {
        this->trace.fatal("MXCore invalid TCDM response\n");
    }
}

void MXCore::accept_request(unsigned slot_id) {
    ReqSlot &slot = this->req_slots[slot_id];
    const auto now = this->clock.get_cycles();
    if (slot.granted_at >= 0 || this->last_granted_at == now) {
        this->trace.fatal("MXCore HCI wide port accepts at most one request per cycle\n");
    }
    slot.granted_at = now;
    this->last_granted_at = now;
    if (slot.epoch == this->epoch) {
        this->hci_fifos[hci_channel(slot.stream)].pop_request(slot_id, this->clock.get_cycles());
    }
}

void MXCore::process_responses() {
    const auto now = this->clock.get_cycles();
    for (unsigned i = 0; i < this->req_slots.size(); ++i) {
        const ReqSlot &slot = this->req_slots[i];
        if (slot.state == REQ_RETURNED && slot.epoch != this->epoch && slot.available_at <= now) {
            this->free_req_slot(i);
        }
    }

    for (unsigned channel = 0; channel < NB_TCDM_CHANNELS; ++channel) {
        if (!this->repack_streams && (channel == STREAM_B || channel == STREAM_SB)) {
            const auto &responses = this->hci_fifos[channel].responses;
            const uint8_t *beat = responses.empty() || this->req_slots[responses.front()].owner != this->compute_output_id ?
                nullptr : this->req_slots[responses.front()].buf;
            auto &buffer = channel == STREAM_B ? this->b_buffer : this->scale_b_buffer;
            // A slice can be stored even while upstream ready is low. Keep the
            // HCI head until the last slice; newly arriving data cannot bypass.
            const bool consumed = buffer.clock(beat, this->input_pop_pending[channel]);
            if (consumed != (beat && this->response_consumer_ready(channel))) {
                throw std::logic_error("MXCore B buffer/HCI handshake mismatch");
            }
            this->input_pop_pending[channel] = false;
        }
        const int arrival = this->response_arrival(channel);
        const int popped = this->hci_fifos[channel].clock_response(
            arrival, this->response_consumer_ready(channel));
        if (arrival >= 0) {
            this->req_slots[arrival].state = REQ_BUFFERED;
        }
        if (popped < 0) {
            continue;
        }
        ReqSlot &slot = this->req_slots[popped];
        const unsigned stream = slot.stream;
        if ((stream < NB_INPUT_STREAMS || stream == STREAM_C) && slot.owner != this->compute_output_id) {
            // Discard padding from a completed input context, not a later job.
        } else if (this->repack_streams && (stream < NB_INPUT_STREAMS || stream == STREAM_C)) {
            this->repack_streams_inputs[stream].push(slot.buf, unsigned(slot.req->get_size()));
        } else if (stream == STREAM_A || stream == STREAM_SA) {
            this->process_iter_instruction(slot.buf, stream);
        }
        // Both C consumers already used this old HCI head at the same edge.
        // Result-write responses also pass through their HCI FIFO before release.

        this->free_req_slot(unsigned(popped));
    }
}

/************************************************************
 *                   Compute Engine and FSM                   *
 ************************************************************/

void MXCore::trace_pulse(vp::Event &event, uint32_t value) {
    if (!value) return;
    event.dump(reinterpret_cast<uint8_t *>(&value));
    uint32_t zero = 0;
    // The trace engine clears the pulse even after the last FSM callback.
    event.dump_next(reinterpret_cast<uint8_t *>(&zero), 1);
}

void MXCore::trace_compute_state() {
    uint32_t valid = 0;
    for (unsigned stage = 0; stage < this->dotp_result_valid.size(); ++stage) {
        valid |= uint32_t(this->dotp_result_valid[stage]) << stage;
    }
    // Post-edge state: bit 0 is the first pipeline stage, bit 3 the last.
    this->wave_pipe_valid.set(valid);
    this->wave_preload_wait.set(this->preload_wait);
    this->wave_preload_count.set(this->preload_count);
}

void MXCore::trace_responses() {
    const auto now = this->clock.get_cycles();
    for (auto &slot : this->req_slots) {
        if (slot.state == REQ_RETURNED && !slot.response_traced && slot.available_at <= now) {
            if (this->last_response_at == now) {
                this->trace.fatal("MXCore HCI wide port returns at most one response per cycle\n");
            }
            this->last_response_at = now;
            // Physical r_valid includes writes and late responses after stream_clear.
            trace_pulse(this->wave_rsp);
            slot.response_traced = true;
        }
    }
}

void MXCore::push_result_row(const std::vector<uint32_t> &last, uint64_t owner) {
    if (!owner) owner = this->compute_output_id;
    auto found = std::find_if(this->output_jobs.begin(), this->output_jobs.end(),
        [owner](const OutputJob &job) { return job.id == owner; });
    if (found == this->output_jobs.end()) throw std::logic_error("result row lost its output context");
    ++found->generated;
    Bytes values, scales;

    if (this->quantize_mx) {
        for (unsigned group = 0; group < this->npe; group += 32) {
            std::array<uint32_t, 32> block{};
            const unsigned count = std::min(32u, this->npe - group);
            std::copy_n(last.begin() + group, count, block.begin());
            auto q = mxcore::quantize_block(block, this->output_format, this->block_poison);
            values.insert(values.end(), q.data.begin(), q.data.begin() + count * this->result_bits / 8);
            scales.push_back(q.scale);
        }
        // RTL quantizer input ready is Z-only. SZ has its own lane ready,
        // gated by that data handshake; it cannot backpressure the source.
        if (this->output_can_push(1)) this->output_push(1, std::move(scales));
    } else if (this->output_format == OutputFormat::BF16) {
        for (uint32_t bits : last) {
            const uint16_t value = mxcore::quantize_bf16(bits);
            values.push_back(uint8_t(value));
            values.push_back(uint8_t(value >> 8));
        }
    } else {
        for (auto bits : last) {
            append32(values, bits);
        }
    }

    this->output_push(0, std::move(values));
    trace_pulse(this->wave_result_fire);
}

unsigned MXCore::process_iter_instruction(uint8_t *buf, unsigned instr) {
    switch (instr) {
    case STREAM_A:
    case STREAM_SA: {
        auto     &fifo = this->get_input_buffer(instr);
        unsigned &lane = this->input_push_lane[instr];
        if (!this->input_can_push(instr)) {
            throw std::logic_error("input FIFO overflow");
        }
        fifo[lane].emplace_back(buf, buf + this->bandwidth);
        lane = (lane + 1) % fifo.size();
        return this->bandwidth;
    }
    case STREAM_Z:
    case STREAM_SZ: {
        const unsigned output = instr == STREAM_Z ? 0 : 1;
        const unsigned size = this->output_peek(output, buf);
        if (!size) {
            throw std::logic_error("empty MXCore store instruction");
        }
        this->output_pop(output);
        return size;
    }
    default:
        throw std::logic_error("invalid MXCore stream instruction");
    }
}

void MXCore::retire_result(std::vector<uint32_t> result, uint8_t flags) {
    const unsigned row = this->partial_write_row;
    this->partial_sum_buffer[row] = std::move(result);
    this->partial_sum_valid[row] = true;
    this->partial_sum_owner[row] = this->compute_output_id;
    this->partial_sum_final[row] = this->out_count + this->reuse >= this->iter_count;
    this->status |= flags;
    this->partial_write_row = (row + 1) % this->reuse;
}

bool MXCore::preload_can_push() const {
    // mxcore_output_buffer_ctrl: bias_allowed/bias_row_open and status_q.
    // Starting a row needs quota; an already open row may always finish.
    return this->preload &&
           (this->preload_count < this->reuse + this->preload_final_count || this->preload_word) &&
           !this->partial_sum_valid[this->preload_row];
}

void MXCore::process_preload(const uint8_t *beat) {
    if (this->repack_streams) {
        auto &row = this->partial_sum_buffer[this->preload_row];
        for (unsigned i = 0; i < this->npe; ++i) {
            row[i] = 0;
            for (unsigned b = 0; b < 4; ++b) row[i] |= uint32_t(beat[4*i+b]) << (8*b);
        }
        this->repack_streams_inputs[STREAM_C].pop(this->npe * 4);
        this->partial_sum_valid[this->preload_row] = true;
        this->partial_sum_final[this->preload_row] = false;
        this->preload_row = (this->preload_row + 1) % this->reuse;
        ++this->preload_count;
        return;
    }
    auto &row = this->partial_sum_buffer[this->preload_row];
    const unsigned words = this->bandwidth / 4;
    for (unsigned i = 0; i < words; ++i) {
        uint32_t value = 0;
        for (unsigned byte = 0; byte < 4; ++byte) {
            value |= uint32_t(beat[i * 4 + byte]) << (8 * byte);
        }
        row[this->preload_word * words + i] = value;
    }
    if (++this->preload_word == this->npe / words) {
        this->preload_word = 0;
        this->partial_sum_valid[this->preload_row] = true;
        this->partial_sum_final[this->preload_row] = false;
        this->preload_row = (this->preload_row + 1) % this->reuse;
        ++this->preload_count;
    }
}

bool MXCore::standalone_can_push() const {
    const unsigned row_bytes = this->npe * (this->standalone_input_bf16 ? 2u : 4u);
    if (this->standalone_input_bf16 && row_bytes == this->bandwidth) {
        // gen_bf16_direct connects HCI ready to the quantizer without a FIFO.
        return !this->standalone_frames.empty() && this->result_ready();
    }
    return this->standalone_buffer[this->standalone_push_lane].size() < STREAM_FIFO_DEPTH;
}

void MXCore::process_standalone(bool clearing) {
    if (this->repack_streams) {
        const unsigned width = this->npe * (this->standalone_input_bf16 ? 2 : 4);
        auto &input = this->repack_streams_inputs[STREAM_C];
        if (!this->standalone_frames.empty() && input.valid(width) && this->result_ready()) {
            auto bytes = input.peek(width);
            std::vector<uint32_t> row(this->npe, 0);
            const unsigned element_bytes = this->standalone_input_bf16 ? 2 : 4;
            for (unsigned i = 0; i < this->npe; ++i) {
                for (unsigned b = 0; b < element_bytes; ++b) row[i] |= uint32_t(bytes[i*element_bytes+b]) << (8*b);
                if (this->standalone_input_bf16) row[i] <<= 16;
            }
            input.pop(width);
            auto &frame = this->standalone_frames.front();
            const auto owner = frame.id;
            const bool last = ++frame.converted == frame.rows;
            this->push_result_row(row, owner);
            if (last) {
                this->standalone_frames.pop_front();
                if (owner == this->compute_output_id) this->note_compute_done(clearing);
            }
        }
        return;
    }
    if (!this->standalone_input_done &&
        this->standalone_input_count == this->stream_total[STREAM_C]) {
        this->standalone_input_done = true;
        this->reg_fsm_state.set(STORING);
        this->note_compute_done(clearing);
    }

    const unsigned input_bytes = this->standalone_input_bf16 ? 2 : 4;
    const unsigned row_bytes = this->npe * input_bytes;
    const auto &responses = this->hci_fifos[hci_channel(STREAM_C)].responses;
    const uint8_t *input_data = responses.empty() ? nullptr : this->req_slots[responses.front()].buf;
    // The RTL directly connects a BF16 beat when widening it produces one row.
    const bool direct = this->standalone_input_bf16 && row_bytes == this->bandwidth;
    const bool push = !direct && input_data && this->preload_push_ready;
    const bool valid =
        direct ? input_data != nullptr
               : std::all_of(this->standalone_buffer.begin(), this->standalone_buffer.end(),
                             [](const std::deque<Bytes> &lane) { return !lane.empty(); });
    const bool row_fire = valid && !this->standalone_frames.empty() && this->result_ready();

    if (row_fire) {
        std::vector<uint32_t> row(this->npe);
        for (unsigned i = 0; i < this->npe; ++i) {
            const unsigned offset = this->standalone_slice * row_bytes + i * input_bytes;
            const unsigned lane = offset / this->bandwidth;
            const uint8_t *beat = direct ? input_data : this->standalone_buffer[lane].front().data();
            uint32_t value = 0;
            for (unsigned byte = 0; byte < input_bytes; ++byte) {
                value |= uint32_t(beat[offset % this->bandwidth + byte]) << (8 * byte);
            }
            // BF16 widening is a bit concatenation, including NaN payloads.
            row[i] = this->standalone_input_bf16 ? value << 16 : value;
        }
        auto &frame = this->standalone_frames.front();
        const auto owner = frame.id;
        const bool last = ++frame.converted == frame.rows;
        this->push_result_row(row, owner);
        if (last) this->standalone_frames.pop_front();

        if (direct) {
            ++this->standalone_input_count;
        } else if (row_bytes >= this->bandwidth) {
            for (auto &lane : this->standalone_buffer) {
                lane.pop_front();
            }
        } else if (++this->standalone_slice == this->bandwidth / row_bytes) {
            this->standalone_slice = 0;
            this->standalone_buffer.front().pop_front();
        }
    }

    // Readiness was sampled before popping, as for the RTL FIFO lane array.
    if (push) {
        this->standalone_buffer[this->standalone_push_lane].push_back(
            Bytes(input_data, input_data + this->bandwidth));
        this->standalone_push_lane =
            (this->standalone_push_lane + 1) % this->standalone_buffer.size();
        ++this->standalone_input_count;
    }
    if ((push || row_fire) && !this->standalone_input_done) {
        this->reg_fsm_state.set(ROUTINE);
    }
}

void MXCore::process_compute(bool clearing) {
    if (this->streamers_cleared) {
        // These controls are wired from the live regfile in RTL. In
        // particular a zero soft clear makes ITER_COUNT zero after its edge.
        this->iter_count = this->compute_config_before_edge[2] & 0xffff;
        this->preload = ((this->compute_config_before_edge[0] >> 26) & 1) && !this->standalone;
    }
    const unsigned result_row = this->result_read_row;
    const bool     drain = this->partial_sum_final[result_row] &&
                       this->result_ready();
    const bool write_ready = !this->partial_sum_valid[this->partial_write_row] &&
                             !(this->preload && this->preload_word &&
                               this->partial_write_row == this->preload_row);
    const bool preload_ready = this->preload_count >= this->preload_threshold;
    const auto &c_responses = this->hci_fifos[hci_channel(STREAM_C)].responses;
    const bool preload_fire = !this->streamers_cleared && this->preload &&
        (this->repack_streams ? this->preload_can_push() && this->repack_streams_inputs[STREAM_C].valid(this->npe * 4)
                        : this->preload_push_ready && !c_responses.empty());
    Bytes flexible_preload;
    if (preload_fire && this->repack_streams) flexible_preload = this->repack_streams_inputs[STREAM_C].peek(this->npe * 4);
    const uint8_t *preload_data = !preload_fire ? nullptr : this->repack_streams ? flexible_preload.data() :
        this->req_slots[c_responses.front()].buf;
    
    std::vector<bool> ready(this->pipe_regs);
    for (int i = int(this->pipe_regs) - 1; i >= 0; --i) {
        ready[i] =
            !this->dotp_result_valid[i] || (i + 1 == int(this->pipe_regs) ? write_ready : ready[i + 1]);
    }

    const bool     first = this->in_count < this->reuse;
    const unsigned feedback_row = this->partial_read_row;
    auto          &partial = this->partial_sum_buffer[feedback_row];
    const bool     feedback_ready =
        (first && !this->preload) ||
        (this->partial_sum_valid[feedback_row] && !this->partial_sum_final[feedback_row]);
    const bool engine_ready = this->compute_count < this->expected_bundles && feedback_ready &&
                              (!this->preload || !this->preload_wait) &&
                              (this->pipe_regs ? ready[0] : write_ready);
    
    bool all_valid = !this->streamers_cleared;
    for (unsigned i = 0; i < NB_INPUT_STREAMS; ++i) {
        all_valid &= this->input_valid(i);
    }
    
    bool                  retire_valid = false;
    std::vector<uint32_t> retired_bits;
    uint8_t               retired_status = 0;
    
    if (this->pipe_regs && this->dotp_result_valid.back() && write_ready) {
        retire_valid = true;
        retired_bits = std::move(this->dotp_result_buffer.back());
        retired_status = this->dotp_result_status.back();
    }
    
    if (drain) {
        // Read old RAM contents before either write port updates this edge.
        this->push_result_row(this->partial_sum_buffer[result_row], this->partial_sum_owner[result_row]);
    }

    bool                  compute_valid = false;
    std::vector<uint32_t> computed_bits;
    uint8_t               computed_status = 0;
    
    if (engine_ready && all_valid) {
        // RTL vector_a/scale_a/vector_b/scale_b advance together on in_fire.
        std::array<Bytes, NB_INPUT_STREAMS> operands;
        for (unsigned i = 0; i < NB_INPUT_STREAMS; ++i) {
            operands[i] = this->input_peek(i);
            this->input_pop(i);
        }
        compute_valid = true;
        computed_bits.resize(this->npe);
        const uint32_t *d = first && !this->preload ? nullptr : partial.data();

        if (this->repack_streams) {
            for (unsigned col = 0; col < this->npe; ++col) {
                const auto result = mxcore::flexible_dotp(operands[0].data(), operands[1].data() + col * this->vs,
                    this->vs, this->input_block_bytes, operands[2].data(), operands[3].data() + col,
                    this->npe, this->src_fmt, d ? d[col] : 0);
                computed_bits[col] = result.bits;
                computed_status |= result.status;
            }
        } else if (this->src_fmt == InputFormat::E2M1) {
            computed_status = matmul_fp4(computed_bits.data(), d, operands[0].data(),
                                         operands[1].data(), operands[2].data(), operands[3].data(),
                                         this->vs, this->npe, this->dotp);
        } else if (this->src_fmt == InputFormat::E4M3) {
            computed_status = matmul_fp8e4m3(computed_bits.data(), d, operands[0].data(),
                                             operands[1].data(), operands[2].data(), operands[3].data(),
                                             1, this->vs, this->vs, this->npe, this->reuse, this->dotp);
        } else {
            computed_status = matmul_fp8e5m2(computed_bits.data(), d, operands[0].data(),
                                             operands[1].data(), operands[2].data(), operands[3].data(),
                                             1, this->vs, this->vs, this->npe, this->reuse, this->dotp);
        }
    }
    
    if (this->pipe_regs) {
        for (int i = int(this->pipe_regs) - 1; i >= 0; --i) {
            if (ready[i]) {
                if (i) {
                    this->dotp_result_buffer[i] = std::move(this->dotp_result_buffer[i - 1]);
                    this->dotp_result_status[i] = this->dotp_result_status[i - 1];
                    this->dotp_result_valid[i] = this->dotp_result_valid[i - 1];
                } else {
                    this->dotp_result_buffer[0] = std::move(computed_bits);
                    this->dotp_result_status[0] = computed_status;
                    this->dotp_result_valid[0] = compute_valid;
                }
            }
        }
    } else if (compute_valid) {
        retire_valid = true;
        retired_bits = std::move(computed_bits);
        retired_status = computed_status;
    }
    
    const bool tile_end = retire_valid && this->out_count + 1 == this->iter_count;
    const auto tile_counts = this->compute_config_before_edge[1];
    const uint32_t total_tiles = this->repack_streams ? this->a_row_tiles * this->b_col_tiles :
        (tile_counts & 15) * ((tile_counts >> 4) & 31);
    const bool last_tile = this->compute_tile == total_tiles - 1;
    if (retire_valid) {
        this->retire_result(std::move(retired_bits), retired_status);
        ++this->retired_count;
        if (tile_end && last_tile) {
            this->note_compute_done(clearing);
        }
    }

    if (preload_fire) {
        this->process_preload(preload_data);
    }

    // Match status_d assignment priority in mxcore_output_buffer_ctrl:
    // MXDOTP write, bias write, feedback release, then final-row release.
    // All handshakes above were decided from the old status_q.
    if (compute_valid && (!first || this->preload)) {
        this->partial_sum_valid[feedback_row] = false;
        this->partial_read_row = (feedback_row + 1) % this->reuse;
    }
    if (drain) {
        this->partial_sum_valid[result_row] = false;
        this->partial_sum_final[result_row] = false;
        this->result_read_row = (result_row + 1) % this->reuse;
    }

    if (this->preload && preload_ready) {
        this->preload_wait = false;
    }

    if (this->preload && retire_valid) {
        if (this->out_count + this->reuse >= this->iter_count) {
            ++this->preload_final_count;
        }
        if (tile_end) {
            this->preload_count -= this->reuse;
            this->preload_final_count = 0;
        }
    }
    if (tile_end) {
        this->compute_tile = last_tile ? 0 : this->compute_tile + 1;
        this->preload_wait = this->preload && !last_tile;
    }

    const bool last_iteration = this->next_iteration(compute_valid, retire_valid);
    if (compute_valid) {
        this->reg_fsm_state.set(last_iteration ? STORING : ROUTINE);
    }
    // bit 0: MXDOTP input accepted; bit 1: result retired into partial sums.
    trace_pulse(this->wave_dotp_fire, uint32_t(compute_valid) | (uint32_t(retire_valid) << 1));
    this->trace_compute_state();
}

bool MXCore::next_iteration(bool count_in, bool count_out) {
    if (count_in) {
        this->in_count = this->in_count + 1 == this->iter_count ? 0 :
            this->repack_streams ? this->in_count + 1 : uint16_t(this->in_count + 1);
        ++this->compute_count;
    }
    
    if (count_out) {
        this->out_count = this->out_count + 1 == this->iter_count ? 0 :
            this->repack_streams ? this->out_count + 1 : uint16_t(this->out_count + 1);
    }
    
    return this->compute_count == this->expected_bundles;
}

bool MXCore::finished() {
    return !this->output_jobs.empty() && this->output_jobs.front().done &&
           this->data_drained && (!this->output_jobs.front().quantized || this->scale_drained) &&
           // flags_fifo_o is wired only to i_tcdm_result_fifo (Z/SZ mux).
           // A following compute context may still have input responses queued.
           this->hci_fifos[hci_channel(STREAM_Z)].empty();
}

void MXCore::check_state() {
    if (!this->fsm_event->is_enqueued()) {
        this->event_enqueue(this->fsm_event, 1);
    }
}

void MXCore::fsm_handler(vp::Block *__this, vp::ClockEvent *) {
    MXCore *_this = static_cast<MXCore *>(__this);
    // Let response callbacks already scheduled at this edge settle before
    // sampling HCI r_valid/ready. Zero delay preserves this edge's cycle number.
    _this->event_enqueue(_this->fsm_update_event, 0);
}

void MXCore::fsm_update(vp::Block *__this, vp::ClockEvent *) {
    MXCore *_this = static_cast<MXCore *>(__this);
    const auto now = _this->clock.get_cycles();
    _this->check_response_deadlines();
    // A response may pass through arbitrarily many zero-delay callbacks.
    // Clock this edge only after all grant+1 callbacks have arrived. A missing
    // callback advances to the next edge's deadline check, never a delta loop.
    if (std::any_of(_this->req_slots.begin(), _this->req_slots.end(), [now](const ReqSlot &slot) {
            return slot.state == REQ_PENDING && slot.granted_at >= 0 && slot.granted_at + 1 == now;
        })) {
        _this->response_edge_waiting_at = now;
        _this->check_state();
        return;
    }
    _this->response_edge_waiting_at = -1;
    // Combinational engine controls still have their pre-edge values when
    // a synchronous regfile clear is sampled at this same edge.
    _this->compute_config_before_edge = {_this->reg_file()[8], _this->reg_file()[9], _this->reg_file()[15]};
    _this->clock_job_registers();
    // Synchronous targets can report a future response via request latency.
    // Observe that physical response before clear discards its FIFO state.
    _this->trace_responses();
    const bool clearing = _this->clock_soft_clear();
    
    if (_this->event_pending || _this->sw_evt) {
        _this->clear_events();
    }
    // Clear the preceding pulse before raising a deferred true_done. Raising
    // it in clock_job_registers would clear the new event on this same edge.
    if (_this->deferred_ack_at >= 0 && now >= _this->deferred_ack_at) {
        _this->deferred_ack_at = -1;
        if (_this->slave_working && !_this->streamers_cleared) _this->complete_compute();
    }

    if (_this->finish_pending) {
        _this->finish_pending = false;
        _this->reg_fsm_state.set(IDLE);
        _this->reg_busy.set(0);
        _this->try_start_job();
        return;
    }

    if (clearing) {
        _this->fsm_updated_at = _this->clock.get_cycles();
        _this->check_completion();
        return;
    }

    _this->try_start_job();
    if (_this->startup_phase != StartupPhase::NONE) {
        const auto now = _this->clock.get_cycles();
        if (now >= _this->startup_edge) {
            if (_this->startup_phase == StartupPhase::COMMITTED) {
                _this->launch_job();
                _this->startup_phase = StartupPhase::ADDRESS_FIFO;
                _this->startup_edge = now + 1;
            } else {
                // addr_valid_q was generated at launch; the address FIFO
                // captures it at this edge. Its old head is usable next edge.
                _this->startup_phase = StartupPhase::NONE;
                // preload_ready is combinational even while the address FIFO
                // starts; in particular a zero threshold clears wait here.
                if (_this->preload && _this->preload_count >= _this->preload_threshold) {
                    _this->preload_wait = false;
                    _this->trace_compute_state();
                }
            }
        }
        _this->check_state();
        if (!_this->startup_overlap) return;
    }
    
    if (_this->reg_fsm_state.get() == IDLE || _this->streamers_cleared) {
        // A clear leaves sources and sinks idle; keeping busy asserted must
        // neither restart their old transfers nor manufacture a done pulse.
        _this->process_responses();
        if (_this->streamers_cleared && !_this->standalone && !_this->partial_sum_buffer.empty()) {
            _this->process_compute();
            if (std::any_of(_this->dotp_result_valid.begin(), _this->dotp_result_valid.end(),
                            [](bool valid) { return valid; }) ||
                (std::any_of(_this->partial_sum_final.begin(), _this->partial_sum_final.end(),
                             [](bool valid) { return valid; }) &&
                 _this->result_ready())) {
                _this->check_state();
            }
        }
        _this->fsm_updated_at = _this->clock.get_cycles();
        _this->check_completion();
        return;
    }
    
    for (unsigned i = 0; i < NB_INPUT_STREAMS; ++i) {
        _this->input_push_ready[i] = _this->input_can_push(i);
    }
    _this->preload_push_ready = _this->repack_streams ? _this->repack_streams_inputs[STREAM_C].ready(_this->bandwidth) : _this->standalone
                                   ? _this->standalone_can_push()
                                   : _this->preload_can_push();
    
    const bool final = !_this->output_jobs.empty() && _this->output_jobs.front().generated >= _this->output_jobs.front().rows;
    const bool z = !_this->stream_done(STREAM_Z) && _this->output_valid(0, final);
    const bool sz = !_this->stream_done(STREAM_SZ) && _this->output_valid(1, final);
    
    // Standalone selects the quantizer input without running i_engine.
    if (_this->standalone) {
        _this->process_standalone();
    } else {
        _this->process_compute();
    }
    
    _this->enqueue_read_requests();
    _this->enqueue_preload_request();
    _this->enqueue_write_request(z, sz);
    const int slot_id = _this->arbitrate_request();
    
    if (slot_id >= 0) {
        _this->issue_request(slot_id);
    }
    
    _this->process_responses();
    _this->fsm_updated_at = _this->clock.get_cycles();
    _this->check_completion();
    
    if (_this->reg_fsm_state.get() != IDLE) {
        _this->check_state();
    }
}

/************************************************************
 *                     Address Generation                     *
 ************************************************************/

uint32_t MXCore::calculate_tile_base_address(uint32_t base, uint32_t tile_bytes, unsigned tiles_per_row,
                                             unsigned i, unsigned j) const {
    return base + (uint64_t(i) * tiles_per_row + j) * tile_bytes;
}

uint32_t MXCore::inc_addr(uint32_t addr, uint32_t stride) const {
    return addr + stride;
}

uint32_t MXCore::next_addr(unsigned stream) {
    if (this->repack_streams && (stream < NB_INPUT_STREAMS || stream == STREAM_C)) {
        ++this->stream_issued[stream];
        return this->repack_streams_inputs[stream].next(this->bandwidth);
    }
    if (stream == STREAM_Z || stream == STREAM_SZ) {
        auto &job = this->output_jobs.front();
        const unsigned output = stream == STREAM_SZ;
        const uint32_t base = output ? job.sz_addr : job.z_addr;
        return base + job.issued[output]++ * this->bandwidth;
    }
    const uint32_t count = this->stream_issued[stream] + 1;
    const bool     more = count < this->stream_total[stream];
    uint32_t       addr = 0;
    
    switch (stream) {
    case STREAM_A: {
        addr = this->iter_a_addr;
        if (more) {
            this->iter_a_addr = this->inc_addr(addr, this->bandwidth);
            const unsigned row_beats = this->a_row_tile_bytes / this->bandwidth;
            if (count % row_beats == 0) {
                // A_D1_STRIDE=0: replay a row tile for each B column tile.
                const unsigned row_tile = count / row_beats / this->b_col_tiles;
                this->iter_a_addr = this->calculate_tile_base_address(this->a_addr, this->a_tile_size / 8,
                                                                      this->inner_tiles, row_tile, 0);
            }
        }
        break;
    }
    
    case STREAM_B:
        addr = this->iter_b_addr;
        
        if (more) {
            this->iter_b_addr = count % (this->b_matrix_bytes / this->bandwidth) == 0
                                    ? this->b_addr
                                    : this->inc_addr(addr, this->bandwidth);
        }
        break;

    case STREAM_SA: {
        addr = this->iter_scale_a_addr;
        if (more) {
            this->iter_scale_a_addr = this->inc_addr(addr, this->bandwidth);
            if (this->reuse > this->bandwidth) {
                const unsigned tile_beats = this->reuse / this->bandwidth;
                if (count % tile_beats == 0) {
                    // Large Scale A: the programmed replay count is clamped for short K.
                    const unsigned block = count / tile_beats /
                                             this->sa_vec_per_block % this->inner_blocks;
                    this->iter_scale_a_addr = this->calculate_tile_base_address(
                        this->scale_a_addr, this->reuse, this->inner_blocks, 0, block);
                }
            } else {
                const unsigned row_beats =
                    (this->scale_a_row_tile_bytes + this->bandwidth - 1) / this->bandwidth;
                if (count % row_beats == 0) {
                    const unsigned row_tile = count / row_beats / this->b_col_tiles;
                    this->iter_scale_a_addr = this->calculate_tile_base_address(
                        this->scale_a_addr, this->reuse, this->inner_blocks, row_tile, 0);
                }
            }
        }
        break;
    }

    case STREAM_SB:
        addr = this->iter_scale_b_addr;
        if (more) {
            this->iter_scale_b_addr = count % (this->scale_b_matrix_bytes / this->bandwidth) == 0
                                          ? this->scale_b_addr
                                          : this->inc_addr(addr, this->bandwidth);
        }
        break;

    case STREAM_Z:
        addr = this->iter_z_addr;
        if (more)
            this->iter_z_addr = this->inc_addr(addr, this->bandwidth);
        break;
    case STREAM_SZ:
        addr = this->iter_scale_z_addr;
        if (more)
            this->iter_scale_z_addr = this->inc_addr(addr, this->bandwidth);
        break;
    case STREAM_C:
        addr = this->iter_preload_addr;
        if (more)
            this->iter_preload_addr = this->inc_addr(addr, this->bandwidth);
        break;
    default:
        throw std::logic_error("invalid MXCore stream instruction");
    }

    ++this->stream_issued[stream];
    return addr;
}

bool MXCore::stream_done(unsigned stream) const {
    if (stream == STREAM_Z || stream == STREAM_SZ)
        return this->output_jobs.empty() || this->output_jobs.front().issued[stream == STREAM_SZ] ==
               this->output_jobs.front().total[stream == STREAM_SZ];
    return this->stream_issued[stream] == this->stream_total[stream];
}

/************************************************************
 *                       Input Buffers                        *
 ************************************************************/

void MXCore::init_input_buffers() {
    if (this->repack_streams) {
        this->input_push_ready.fill(false);
        this->input_pop_pending.fill(false);
        return;
    }
    this->input_width = {this->vs, this->npe * this->vs, 1, this->npe};
    this->input_push_lane.fill(0);
    this->input_slice.fill(0);
    this->input_row.fill(0);
    this->input_scale_repeat.fill(0);
    this->input_block.fill(0);
    this->input_pop_pending.fill(false);
    
    for (unsigned stream : {STREAM_A, STREAM_SA}) {
        const unsigned lanes = std::max(1u, this->input_width[stream] / this->bandwidth);
        this->get_input_buffer(stream).assign(lanes, {});
    }
    
    this->scale_b_short =
        uint64_t(this->npe) * this->inner_blocks * this->b_col_tiles < this->bandwidth;
    this->b_buffer.configure(this->bandwidth, this->input_width[STREAM_B], this->reuse, 1);
    this->scale_b_buffer.configure(this->bandwidth, this->input_width[STREAM_SB], this->reuse,
                                   this->input_block_elements / this->elements_per_dotp, this->scale_b_short);
}

FifoLanes &MXCore::get_input_buffer(unsigned stream) {
    switch (stream) {
        case STREAM_A:
            return this->a_buffer;
        case STREAM_SA:
            return this->scale_a_buffer;
        default:
            throw std::logic_error("invalid MXCore input stream");
    }
}

const FifoLanes &MXCore::get_input_buffer(unsigned stream) const {
    switch (stream) {
        case STREAM_A:
            return this->a_buffer;
        case STREAM_SA:
            return this->scale_a_buffer;
        default:
            throw std::logic_error("invalid MXCore input stream");
    }
}

bool MXCore::input_can_push(unsigned stream) const {
    if (this->repack_streams) return this->repack_streams_inputs[stream].ready(this->bandwidth);
    if (stream == STREAM_B || stream == STREAM_SB) {
        const auto &buffer = stream == STREAM_B ? this->b_buffer : this->scale_b_buffer;
        return buffer.input_ready(!this->hci_fifos[stream].responses.empty());
    }
    const auto     &fifo = this->get_input_buffer(stream);
    const unsigned &push_lane = this->input_push_lane[stream];

    return fifo[push_lane].size() < STREAM_FIFO_DEPTH;
}

bool MXCore::input_valid(unsigned stream) const {
    if (this->repack_streams) {
        const unsigned groups = this->scale_groups_per_vector();
        const unsigned length = stream == STREAM_A ? this->vs : stream == STREAM_B ? this->vs * this->npe :
                                groups * (stream == STREAM_SA ? this->reuse : this->npe);
        return this->repack_streams_inputs[stream].valid(length);
    }
    if (stream == STREAM_B || stream == STREAM_SB) {
        return (stream == STREAM_B ? this->b_buffer : this->scale_b_buffer).valid();
    }
    const auto &fifo = this->get_input_buffer(stream);

    return std::all_of(fifo.begin(), fifo.end(), [](const auto &q) { return !q.empty(); });
}

Bytes MXCore::input_peek(unsigned stream) const {
    if (this->repack_streams) {
        const unsigned groups = this->scale_groups_per_vector();
        if (stream == STREAM_SA) {
            Bytes result;
            for (unsigned group = 0; group < groups; ++group)
                result.push_back(this->repack_streams_inputs[stream].bytes[group * this->reuse + this->compute_count % this->reuse]);
            return result;
        }
        return this->repack_streams_inputs[stream].peek(stream == STREAM_A ? this->vs :
            stream == STREAM_B ? this->vs * this->npe : groups * this->npe);
    }
    if (stream == STREAM_B || stream == STREAM_SB) {
        return (stream == STREAM_B ? this->b_buffer : this->scale_b_buffer).peek();
    }
    const unsigned  beat = this->bandwidth;
    const unsigned  output = this->input_width[stream];
    const unsigned  reuse = this->reuse;
    const auto     &fifo = this->get_input_buffer(stream);
    const unsigned &slice = this->input_slice[stream];
    const unsigned &row = this->input_row[stream];
    const unsigned &block = this->input_block[stream];

    Bytes result;
    if (stream == STREAM_SA) {
        // i_scale_a_buffer
        const unsigned index = reuse > beat ? row % beat : block * reuse + row;
        return Bytes{fifo[0].front().at(index)};
    }
    
    if (output < beat) {
        const auto &front = fifo[0].front();
        result.assign(front.begin() + slice * output, front.begin() + (slice + 1) * output);
    } else {
        for (const auto &q : fifo) {
            result.insert(result.end(), q.front().begin(), q.front().end());
        }
    }
    
    return result;
}

void MXCore::input_pop(unsigned stream) {
    if (this->repack_streams) {
        auto &input = this->repack_streams_inputs[stream];
        if (stream == STREAM_A) { input.pop(this->vs); return; }
        if ((this->compute_count + 1) % this->reuse) return;
        if (stream == STREAM_B) { input.pop(this->vs * this->npe); return; }
        const unsigned chunk = unsigned(this->compute_count / this->reuse) % (this->k_size / this->elements_per_dotp);
        const unsigned factor = std::max(1u, this->input_block_bytes / this->vs);
        if ((chunk + 1) % factor && (chunk + 1) % (this->k_size / this->elements_per_dotp)) return;
        input.pop(this->scale_groups_per_vector() * (stream == STREAM_SA ? this->reuse : this->npe));
        return;
    }
    if (stream == STREAM_B || stream == STREAM_SB) {
        // Defer the release so response loading cannot reuse this row at the
        // same edge. Compute and HCI see the same pre-edge row_full state.
        this->input_pop_pending[stream] = true;
        return;
    }
    const unsigned beat = this->bandwidth;
    const unsigned output = this->input_width[stream];
    const unsigned reuse = this->reuse;
    const unsigned factor = this->input_block_elements / this->elements_per_dotp;
    auto          &fifo = this->get_input_buffer(stream);
    unsigned      &slice = this->input_slice[stream];
    unsigned      &row = this->input_row[stream];
    unsigned      &scale_repeat = this->input_scale_repeat[stream];
    unsigned      &block = this->input_block[stream];

    if (stream == STREAM_SA) {
        const unsigned scale_count = reuse > beat ? 1 : factor;
        if (++row == reuse) {
            row = 0;
            if (++scale_repeat == scale_count) {
                scale_repeat = 0;
                if (beat > reuse) {
                    if (++block == beat / reuse) {
                        block = 0;
                        fifo[0].pop_front();
                    }
                } else {
                    fifo[0].pop_front();
                }
            }
        } else if (reuse > beat && row % beat == 0) {
            fifo[0].pop_front();
        }
        return;
    }
    
    if (output < beat) {
        if (++slice != beat / output) {
            return;
        }
        slice = 0;
    }
    
    for (auto &q : fifo) {
        q.pop_front();
    }
}

/************************************************************
 *                       Output Buffers                       *
 ************************************************************/

void MXCore::init_output_buffers() {
    this->result_buffer.clear();
    this->result_scale_buffer.clear();
    this->output_row_bytes = {this->npe * this->result_bits / 8, (this->npe + 31) / 32};
    
    for (unsigned output = 0; output < NB_OUTPUT_STREAMS; ++output) {
        this->output_lanes[output] = std::max(1u, this->bandwidth / this->output_row_bytes[output]);
    }
    this->output_slice.fill(0);
}

std::deque<Bytes> &MXCore::get_output_buffer(unsigned output) {
    return output == 0 ? this->result_buffer : this->result_scale_buffer;
}

const std::deque<Bytes> &MXCore::get_output_buffer(unsigned output) const {
    return output == 0 ? this->result_buffer : this->result_scale_buffer;
}

bool MXCore::result_ready() const {
    // A sub-32-PE FP4 row may carry as many scale bytes as data bytes.
    // Repacked queues therefore fork each complete row atomically; the RTL
    // lane path retains its original Z-only upstream ready expression.
    return this->output_can_push(0) &&
           (!this->repack_streams || !this->quantize_mx || this->output_can_push(1));
}

bool MXCore::output_can_push(unsigned output) const {
    const unsigned lanes = this->output_lanes[output];
    const auto    &rows = this->get_output_buffer(output);

    return rows.size() < STREAM_FIFO_DEPTH * lanes;
}

void MXCore::output_push(unsigned output, Bytes row) {
    const unsigned row_bytes = this->output_row_bytes[output];
    auto          &rows = this->get_output_buffer(output);

    if (!this->output_can_push(output) || row.size() != row_bytes) {
        throw std::logic_error("result FIFO overflow/row size");
    }
    rows.push_back(std::move(row));
}

bool MXCore::output_valid(unsigned output, bool final) const {
    const unsigned beat = this->bandwidth;
    const unsigned row_bytes = this->output_row_bytes[output];
    const unsigned lanes = this->output_lanes[output];
    const auto    &rows = this->get_output_buffer(output);
    const bool     scales = output == 1;

    return row_bytes >= beat ? !rows.empty() : rows.size() >= lanes || ((scales || this->repack_streams) && final && !rows.empty());
}

unsigned MXCore::output_peek(unsigned output, uint8_t *data) const {
    const unsigned  beat = this->bandwidth;
    const unsigned  row_bytes = this->output_row_bytes[output];
    const unsigned  lanes = this->output_lanes[output];
    const unsigned &slice = this->output_slice[output];
    const auto     &rows = this->get_output_buffer(output);

    if (row_bytes >= beat) {
        std::memcpy(data, rows.front().data() + slice * beat, beat);
        return beat;
    }
    
    const uint64_t remaining = this->output_jobs.front().rows * row_bytes -
                               uint64_t(this->output_jobs.front().issued[output]) * beat;
    const unsigned count = row_bytes >= beat ? 1 :
        std::min<uint64_t>(std::min<std::size_t>(lanes, rows.size()), remaining / row_bytes);
    for (unsigned i = 0; i < count; ++i) {
        std::memcpy(data + i * row_bytes, rows[i].data(), row_bytes);
    }
    return count * row_bytes;
}

void MXCore::output_pop(unsigned output) {
    const unsigned beat = this->bandwidth;
    const unsigned row_bytes = this->output_row_bytes[output];
    const unsigned lanes = this->output_lanes[output];
    unsigned      &slice = this->output_slice[output];
    auto          &rows = this->get_output_buffer(output);

    if (row_bytes > beat) {
        if (++slice != row_bytes / beat) {
            return;
        }
        slice = 0;
    }
    
    const uint64_t remaining = this->output_jobs.front().rows * row_bytes -
                               uint64_t(this->output_jobs.front().issued[output]) * beat;
    const unsigned count = row_bytes >= beat ? 1 :
        std::min<uint64_t>(std::min<std::size_t>(lanes, rows.size()), remaining / row_bytes);
    for (unsigned i = 0; i < count; ++i) {
        rows.pop_front();
    }
}

void MXCore::append32(Bytes &bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        bytes.push_back(uint8_t(value >> (8 * i)));
    }
}

/************************************************************
 *               MXFP8 / MXFP4 Matrix Multiplication           *
 ************************************************************/

struct MxcoreFp32Result {
    uint32_t bits;
    uint8_t  status;
};

static MxcoreFp32Result round_fp32(const MXDotp::Result &r, const MXDotp::Parameters &p) {
    // i_special_assemble
    if (r.special_raw & 8) {
        return {(r.special_raw & 2) ? 0x7f800000u | ((r.special_raw & 1u) << 31) : 0x7fc00000u,
                uint8_t((r.special_raw & 4) ? FpStatus::NV : 0)};
    }
    
    if (r.result_is_accumulator) {
        return {r.d_bits, uint8_t(r.sum_product_is_zero ? 0 : FpStatus::NX)};
    }
    
    using U = unsigned __int128;
    constexpr unsigned precision = MXDotp::DotpFp32PrecisionBits;
    const unsigned     width = p.extended_sum_width;
    const U            mask = (U(1) << width) - 1;
    
    // i_twos_compl
    const bool sign = r.sum_product_accumulator_extended < 0;
    U          magnitude = U(r.sum_product_accumulator_extended) & mask;
    if (sign) {
        magnitude = ((~magnitude) + !r.accumulator_sticky) & mask;
    }
    
    // i_norm_lzc
    unsigned leading = 0;
    if (magnitude) {
        for (U bit = U(1) << (width - 1); !(magnitude & bit); bit >>= 1) {
            ++leading;
        }
    }
    
    // i_norm_finalize
    const int      tentative = r.exponent_major - int(leading);
    const bool     normal = tentative > 0 && magnitude;
    const unsigned shift = normal ? leading + 1 : unsigned(r.exponent_major) & 511u;
    const U        window = shift >= width ? 0 : (magnitude << shift) & mask;
    const unsigned tail = width - precision;
    const uint32_t mantissa = uint32_t(window >> tail);
    
    // i_rounder
    const bool overflow = normal && tentative >= 255;
    uint32_t   absolute = overflow ? 0x7f7fffffu : (normal ? unsigned(tentative) << 23 : 0) | (mantissa >> 1);
    const bool guard = (mantissa & 1) || overflow;
    const bool sticky = (window & ((U(1) << tail) - 1)) || r.accumulator_sticky || overflow;
    const bool inexact = guard || sticky;
    absolute += guard && (sticky || (absolute & 1));
    const bool overflow_after = (absolute >> 23) == 255;
    
    return {(uint32_t(sign) << 31) | absolute,
            uint8_t((inexact || overflow_after ? FpStatus::NX : 0) |
                    (overflow || overflow_after ? FpStatus::OF : 0) |
                    ((absolute >> 23) == 0 && inexact ? FpStatus::UF : 0))};
}

uint8_t matmul_fp4(uint32_t *z, const uint32_t *d, const uint8_t *a, const uint8_t *b,
                   const uint8_t *scale_a, const uint8_t *scale_b,
                   unsigned vs, unsigned npe, const MXDotp &dotp) {
    uint8_t status = 0;
    for (unsigned col = 0; col < npe; ++col) {
        auto input = dotp.make_inputs();
        std::copy_n(a, vs, input.a.begin());
        std::copy_n(b + col * vs, vs, input.b.begin());
        input.scale_a = scale_a[0];
        input.scale_b = scale_b[col];
        input.d_bits = d ? d[col] : 0;
        const auto result = round_fp32(dotp.compute(input, InputFormat::E2M1), dotp.parameters());
        z[col] = result.bits;
        status |= result.status;
    }
    return status;
}

uint8_t matmul_fp8e4m3(uint32_t *z, const uint32_t *d, const fp8e4m3 *a, const fp8e4m3 *b,
                       const uint8_t *scale_a, const uint8_t *scale_b, unsigned m_size, unsigned k_size,
                       unsigned vs, unsigned npe, unsigned reuse, const MXDotp &dotp) {
    if (!reuse || m_size > reuse || !vs || vs != dotp.parameters().vector_size || k_size % vs) {
        throw std::invalid_argument(
            "FP8 matmul requires rows <= Reuse, matching VS and K divisible by VS");
    }
    
    uint8_t status = 0;
    for (unsigned row = 0; row < m_size; ++row) {
        for (unsigned col = 0; col < npe; ++col) {
            uint32_t accumulator = d ? d[row * npe + col] : 0;
            for (unsigned inner = 0; inner < k_size; inner += vs) {
                auto input = dotp.make_inputs();
                // Match the RTL operand/scale swap: B per PE, broadcast A.
                std::copy_n(b + ((inner / vs) * npe + col) * vs, vs, input.a.begin());
                std::copy_n(a + ((inner / vs) * m_size + row) * vs, vs, input.b.begin());
                input.scale_a = scale_b[(inner / 32) * npe + col];
                input.scale_b = scale_a[(inner / 32) * m_size + row];
                input.d_bits = accumulator;
                // i_fpnew_mxdotp_multi
                const auto result =
                    round_fp32(dotp.compute(input, InputFormat::E4M3), dotp.parameters());
                accumulator = result.bits;
                status |= result.status;
            }
            z[row * npe + col] = accumulator;
        }
    }
    return status;
}

uint8_t matmul_fp8e5m2(uint32_t *z, const uint32_t *d, const fp8e5m2 *a, const fp8e5m2 *b,
                       const uint8_t *scale_a, const uint8_t *scale_b, unsigned m_size, unsigned k_size,
                       unsigned vs, unsigned npe, unsigned reuse, const MXDotp &dotp) {
    if (!reuse || m_size > reuse || !vs || vs != dotp.parameters().vector_size || k_size % vs) {
        throw std::invalid_argument(
            "FP8 matmul requires rows <= Reuse, matching VS and K divisible by VS");
    }
    
    uint8_t status = 0;
    for (unsigned row = 0; row < m_size; ++row) {
        for (unsigned col = 0; col < npe; ++col) {
            uint32_t accumulator = d ? d[row * npe + col] : 0;
            for (unsigned inner = 0; inner < k_size; inner += vs) {
                auto input = dotp.make_inputs();
                // Match the RTL operand/scale swap: B per PE, broadcast A.
                std::copy_n(b + ((inner / vs) * npe + col) * vs, vs, input.a.begin());
                std::copy_n(a + ((inner / vs) * m_size + row) * vs, vs, input.b.begin());
                input.scale_a = scale_b[(inner / 32) * npe + col];
                input.scale_b = scale_a[(inner / 32) * m_size + row];
                input.d_bits = accumulator;
                // i_fpnew_mxdotp_multi
                const auto result =
                    round_fp32(dotp.compute(input, InputFormat::E5M2), dotp.parameters());
                accumulator = result.bits;
                status |= result.status;
            }
            z[row * npe + col] = accumulator;
        }
    }
    return status;
}

/************************************************************
 *                    Configuration Check                     *
 ************************************************************/

bool MXCore::power_of_two(unsigned x) {
    return x && !(x & (x - 1));
}
