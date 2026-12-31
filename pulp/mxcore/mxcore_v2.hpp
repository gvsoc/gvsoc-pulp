// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "input_fmt.hpp"
#include "mxcore_regs.hpp"
#include "mxdotp.hpp"
#include "quantizer.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/register.hpp>

/************************************************************
 *             TCDM Requests and Stream Buffers             *
 ************************************************************/

namespace mxcore {

// GVSoC memory request extended for MXCore TCDM accesses.
class TcdmRequest : public vp::IoReq {
  public:
    using Withdraw = bool (*)(void *, vp::IoReq *, bool after_clock_edge);

    TcdmRequest();

    void prepare(bool byte_addressed);
    // Support byte addressing for unaligned accesses, e.g. small scale blocks.
    bool is_byte_addressed() const { return byte_addressed; }

    // Attempt to cancel a pending TCDM request before grant.
    // For a synchronous soft clear, preserve any grant occurring on the same clock edge.
    bool try_withdraw(bool after_clock_edge);
    void set_withdraw_callback(Withdraw callback, void *context) {
        this->withdraw_callback = callback;
        this->withdraw_context = context;
    }

  private:
    bool byte_addressed = false;
    Withdraw withdraw_callback = nullptr;
    void *withdraw_context = nullptr;
};

// Double-buffer for B column vectors or their scales.
class BBuffer {
  public:
    using Row = std::vector<uint8_t>;

    // Configure the TCDM beat width, buffer row width and reuse factors.
    // Each row is consumed reuse * scale_factor times before being released.
    // A short scale matrix uses only the first slice of a beat.
    void configure(unsigned beat_bytes, unsigned row_bytes, unsigned reuse,
                   unsigned scale_factor, bool short_matrix = false);

    void clear();

    // Check whether the buffer is ready to consume the current input beat.
    // In slice mode, the beat is held until its last required slice is loaded.
    bool input_ready(bool input_valid) const;

    bool valid() const {
        return this->full[this->read_row];
    }

    const Row &peek() const;

    bool empty() const {
        return !this->full[0] && !this->full[1] && !this->write_word && !this->write_slice;
    }

    // Update the buffer and return true when the HCI FIFO can remove the current beat.
    // beat: Current TCDM response data, or nullptr if no input is available.
    // consume_row: The compute engine uses the current buffer row on this cycle.
    bool clock(const uint8_t *beat, bool consume_row);

  private:
    unsigned beat_bytes = 0;
    unsigned row_bytes = 0;
    unsigned reuse = 1;
    unsigned scale_factor = 1;
    bool short_matrix = false;

    // Double buffer for B vectors or B scales.
    // Reuse the current data across multiple rows of A while
    // loading the next data from TCDM.
    // FP8 example
    //               ┌──────────────────────┐
    //               │ Row 0                │
    //               │ B[0:vs, 0:npe]       │ ───► Compute Engine
    //               │ currently (re)used   │
    //               ├──────────────────────┤
    // TCDM ───────► │ Row 1                │
    //               │ B[vs:2*vs, 0:npe]    │
    //               │ loaded next          │
    //               └──────────────────────┘
    std::array<Row, 2> rows;
    std::array<bool, 2> full{};
    unsigned write_row = 0; // Row to load from TCDM
    unsigned read_row = 0;  // Row to supply to the compute engine

    unsigned write_word = 0;  // Merge mode: number of beats already loaded into the current row
    unsigned write_slice = 0; // Slice mode: index of the next row to extract from the current beat

    unsigned reuse_count = 0; // Number of A rows processed
    unsigned scale_count = 0; // Number of K chunks processed with the same scale
};

// Manage outgoing requests and incoming responses for one TCDM channel.
// Both FIFOs store indices into MXCore's req_slots.
//
// Example of the B stream:
//
//                      HciFifo
//              ┌──────────────────┐
// MXCore ────► │   Request FIFO   │ ────► ┌──────────────┐
//              │    Depth = 2     │       │              │
//              └──────────────────┘       │              │
//                                         │     TCDM     │
//              ┌──────────────────┐       │              │
// BBuffer ◄─── │  Response FIFO   │ ◄──── │              │
//              │    Depth = 2     │       └──────────────┘
//    │         └──────────────────┘
//    ▼
// Compute Engine
struct HciFifo {
    static constexpr unsigned Depth = 2;

    std::deque<unsigned> requests;
    std::deque<unsigned> responses;
    int held_response = -1; // Response slot held when the response FIFO is full
    int64_t request_popped_at = -1; // Cycle of the last request pop

    void clear();

    bool empty() const {
        return requests.empty() && responses.empty() && held_response < 0;
    }

    // Check whether the request FIFO can accept a new request.
    bool request_push_ready(int64_t cycle) const;
    void push_request(unsigned slot, int64_t cycle);
    // Remove the granted request and record the grant cycle.
    void pop_request(unsigned slot, int64_t cycle);

    // Check whether a new request can be issued without overflowing the response FIFO.
    //
    // Example with one free entry and an incoming response (slot 5).
    //
    //                                 Response FIFO
    // Consumer ready         Before edge       After edge       Issue
    //
    //      Yes               [ 3 | - ]   ───►  [ 5 | - ]        Yes
    //                          Pop 3, push 5
    //
    //      No                [ 3 | - ]   ───►  [ 3 | 5 ]        No
    //                          Push 5 only
    //
    // The last free entry must be reserved for the incoming response
    // if the consumer cannot pop the current head.
    bool can_issue(bool response_valid, bool consumer_ready) const;

    // Update the response FIFO using its state before the clock edge.
    //
    // FIFO state    Push allowed    Pop allowed
    // EMPTY             Yes             No
    // MIDDLE            Yes             Yes
    // FULL              No              Yes
    //
    // If the FIFO is full, the response is held until a later cycle,
    // even if a pop occurs on the current edge.
    //
    // Return the slot ID popped from the response FIFO, or -1 if no pop occurs.
    int clock_response(int arrival, bool consumer_ready);
};

// Support input configurations that the RTL FIFO layout cannot handle.
// Generate TCDM read addresses and buffer the returned data as bytes.
struct FlexibleStream {
    // Memory regions to read, each specified by a start address and byte count.
    std::vector<std::pair<uint32_t, uint32_t>> segments;
    std::deque<uint8_t> bytes;

    unsigned segment = 0;    // Current segment index
    unsigned offset = 0;     // Byte offset within the current segment
    unsigned last_bytes = 0; // Size of the latest read request
    unsigned capacity = 0;   // Buffer capacity in bytes

    // TCDM read request generation
    void configure(unsigned window, unsigned bandwidth);

    void add(uint32_t address, uint32_t length) {
        if (length) {
            segments.emplace_back(address, length);
        }
    }

    uint32_t beats(unsigned bandwidth) const;
    uint32_t next(unsigned bandwidth);

    // Byte buffer access
    bool ready(unsigned bandwidth) const {
        return bytes.size() + bandwidth <= capacity;
    }

    bool valid(unsigned length) const {
        return bytes.size() >= length;
    }

    std::vector<uint8_t> peek(unsigned length) const;
    void push(const uint8_t *data, unsigned length);
    void pop(unsigned length);
};

} // namespace mxcore

/************************************************************
 *                MXCore Types and Constants                *
 ************************************************************/

using Bytes = std::vector<uint8_t>;
using FifoLanes = std::vector<std::deque<Bytes>>;
using mxcore::NB_IO_REGS;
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
static constexpr unsigned MAX_CORES = 16;
static constexpr unsigned NB_EVENTS = 2;

/************************************************************
 *                     MXCore Component                     *
 ************************************************************/

// GVSoC model of MXCore for matrix multiplication and standalone quantization.
class MXCore : public vp::Component {
  public:
    MXCore(vp::ComponentConf &config);
    ~MXCore() override;
    void reset(bool active) override;

  private:
    // Earliest startup from idle without stalls or clears.
    //
    // Edge   Phase after edge   Event
    // T      COMMITTED          TRIGGER commits the context.
    // T + 1  ADDRESS_FIFO       launch_job() asserts busy and enters PRELOAD.
    // T + 2  NONE               The address FIFO startup delay ends.
    // T + 3  NONE               The first read enters the HCI request FIFO.
    // T + 4  NONE               The read becomes eligible for arbitration.
    enum class StartupPhase {
        NONE,         // No startup delay pending, even if the engine is busy.
        COMMITTED,    // Waiting for the engine to launch the job.
        ADDRESS_FIFO  // Waiting for the address FIFO to capture the first address.
    };

    // Keep each job's output configuration and writeback progress so that
    // the next job can compute while the previous job writes back its results.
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

    // Track the number of rows converted by standalone quantization.
    struct StandaloneFrame {
        uint64_t id, rows, converted = 0;
    };

    // Store the request, data and timing information for one TCDM transaction.
    struct ReqSlot {
        mxcore::TcdmRequest *req;
        uint8_t             *buf;
        unsigned             stream;
        mxcore_req_state     state;
        uint64_t             epoch;     // Identify stale responses after a clear
        uint64_t             owner = 0; // Job ID associated with this transfer
        int64_t              issued_at;
        int64_t              granted_at;
        int64_t              available_at;
        bool                 response_traced = false;
    };

    /************************************************************
     *             Peripheral Input and Job Control             *
     ************************************************************/

    // Handle CPU accesses to the MXCore control and configuration registers.
    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req, int core);

    // Retry denied TCDM requests and receive memory responses.
    static void            tcdm_retry(vp::Block *__this, vp::IoRetryChannel channel);
    static vp::IoRespAck   tcdm_response(vp::Block *__this, vp::IoReq *req);

    // Schedule the next FSM cycle.
    void        check_state();
    // Defer the FSM update so TCDM responses can be processed
    // in the cycle they arrive, without adding an extra cycle.
    static void fsm_handler(vp::Block *__this, vp::ClockEvent *event);
    // Update job control, computation, buffers and memory transfers each cycle.
    static void fsm_update(vp::Block *__this, vp::ClockEvent *event);


    // Software acquires and commits a configuration bank for the engine to run.
    int32_t acquire();
    void    commit(bool start, unsigned core);
    // Update job status registers and switch the running context.
    void    clock_job_registers();
    // Return the configuration registers of the running job.
    const mxcore::ConfigBank &reg_file() const {
        return this->config_banks[this->running_context];
    }

    // Allow computation to overlap with the previous job's writeback
    // when both jobs have compatible output configurations.
    void try_start_job();
    bool output_compatible() const;

    // Check the same job registers at startup and during overlapping writeback.
    bool needs_repacking(const mxcore::ConfigBank &regs, mxcore::GemmSize size,
                         const mxcore::CtrlEngine &ctrl, unsigned out_bits) const;

    // Configure A, B and their scales and return the number of K chunks per row.
    unsigned configure_gemm_inputs(const mxcore::CtrlEngine &ctrl, const mxcore::TileCounts &tiles);
    // Load the job configuration and initialize the datapath.
    void start_next_job(bool overlap = false);
    // Discard leftover input responses from the previous job
    void discard_input_padding();
    // Assert busy and enter the PRELOAD state.
    void launch_job();

    // Find the OutputJob associated with the current computation.
    OutputJob &compute_output();
    // Record that the current job has finished computation.
    void       note_compute_done(bool clearing = false);
    // Release the configuration bank and notify the submitting core.
    void       complete_compute(bool notify = true);
    // Check whether computation is complete and the Z/SZ HCI FIFO has drained.
    bool       finished();
    void       check_completion();
    void       finish_job();

    // Handle soft clear of the engine and completion events.
    // Writing zero to SOFT_CLEAR also clears the configuration and status registers.
    void        soft_clear(uint32_t value);
    bool        clock_soft_clear();
    static bool clear_at(const std::deque<int64_t> &windows, int64_t cycle);
    void        clear_register_file();
    void        clear_engine(bool reset_controller = true);
    void        clear_events();

    /************************************************************
     *          Address Generation and TCDM Transfers           *
     ************************************************************/

    // Calculate the number of TCDM transfers and generate memory addresses for each stream.
    void     init_mxcore_meta_data();
    void     init_gemm_streams();
    void     init_flexible_meta_data();
    uint32_t get_routine_access_block_number();
    uint32_t get_storing_access_block_number();
    uint32_t next_addr(unsigned stream);

    static constexpr uint32_t calculate_tile_base_address(uint32_t base, uint32_t tile_bytes,
                                                          unsigned tiles_per_row, unsigned i, unsigned j) {
        return base + (uint64_t(i) * tiles_per_row + j) * tile_bytes;
    }

    static constexpr uint32_t inc_addr(uint32_t addr, uint32_t stride) {
        return addr + stride;
    }

    // Transfer data between TCDM request buffers and input/output FIFOs.
    unsigned process_iter_instruction(uint8_t *buf, unsigned instr);
    bool     stream_done(unsigned stream) const;

    // Map seven streams to six HCI channels. Z and SZ share one channel.
    static constexpr unsigned hci_channel(unsigned stream) {
        return stream == STREAM_C  ? 5
             : stream == STREAM_SZ ? STREAM_Z
                                   : stream;
    }

    // Manage TCDM request slots.
    void            init_req_slot(unsigned slot_id);
    unsigned        alloc_req_slot(unsigned stream);
    void            free_req_slot(unsigned slot_id);

    // Check whether the corresponding request FIFO can accept a new request.
    bool            issue_slot_gate_ok(unsigned stream);

    void            enqueue_read_requests();
    void            enqueue_preload_request();
    void            enqueue_write_request(bool result_valid, bool scale_valid);

    // Select one request from the six channels for the shared TCDM port.
    int             arbitrate_request();

    // issue_request()
    //     ├── Record issued_at
    //     ├── Increment fsm_counter
    //     └── send_request()
    //             ├── DONE ─────► accept_request()
    //             │                  └── handle_response(slot_id, now + 1)
    //             ├── GRANTED ──► accept_request()
    //             │                  └── Wait for tcdm_response()
    //             └── DENIED ───► Wait for tcdm_retry()
    //                                  └── send_request()
    // Retry
    //     tcdm_retry()
    //         └── send_request()
    void            issue_request(unsigned slot_id);
    void            send_request(unsigned slot_id);
    void            accept_request(unsigned slot_id);

    // Record incoming TCDM responses and check their availability.
    void handle_response(unsigned slot_id, int64_t response_cycle);
    int  response_arrival(unsigned channel);
    bool response_consumer_ready(unsigned channel) const;

    // TCDM must return a response one cycle after grant.
    void check_response_deadlines();

    // Update the HCI response FIFOs and release consumed request slots.
    void process_responses();

    /************************************************************
     *         Input Buffers, Computation and Writeback         *
     ************************************************************/

    // Buffer A, B, ScaleA and ScaleB for the dot-product engine.
    void             init_input_buffers();
    FifoLanes       &get_input_buffer(unsigned stream);
    const FifoLanes &get_input_buffer(unsigned stream) const;
    bool             input_can_push(unsigned stream) const;
    bool             input_valid(unsigned stream) const;

    // Read the operands required for the next dot product.
    Bytes            input_peek(unsigned stream) const;

    // Release input data after its last use.
    // A advances on every accepted input.
    // B is reused across REUSE rows of A.
    // SA and SB are retained across all vectors in the same scale block.
    void             input_pop(unsigned stream);

    // Number of scale blocks covered by one input vector.
    unsigned scale_groups_per_vector() const {
        return std::max(1u, vs / input_block_bytes);
    }

    // Preload C as the initial FP32 partial sums for GEMM.
    bool preload_can_push() const;
    void process_preload(const uint8_t *beat);

    // Execute dot products and update the computation pipeline each cycle.
    void process_compute(bool clearing = false);

    // Track inputs accepted and results produced by the pipeline.
    bool next_iteration(bool count_in, bool count_out);

    // Store the pipeline result in the partial sum buffer.
    void retire_result(std::vector<uint32_t> result, uint8_t flags);

    // Standalone quantization converts C directly, bypassing the dot-product pipeline.
    bool standalone_can_push() const;
    void process_standalone(bool clearing = false);

    // Queue a result row and any MX scales for the owning output job.
    void        push_result_row(const std::vector<uint32_t> &row, uint64_t owner = 0);
    static void append32(Bytes &bytes, uint32_t value);

    // Buffer Z and ScaleZ and pack them into TCDM beats for writeback.
    void init_output_buffers();

    std::deque<Bytes> &get_output_buffer(unsigned output) {
        return output == 0 ? this->result_buffer : this->result_scale_buffer;
    }

    const std::deque<Bytes> &get_output_buffer(unsigned output) const {
        return output == 0 ? this->result_buffer : this->result_scale_buffer;
    }

    bool     result_ready() const;
    bool     output_can_push(unsigned output) const;
    void     output_push(unsigned output, Bytes row);
    bool     output_valid(unsigned output, bool final) const;
    unsigned output_peek(unsigned output, uint8_t *data) const;
    void     output_pop(unsigned output);

    /************************************************************
     *                Matrix Computation Helpers                *
     ************************************************************/

    // Broadcast A and its scale to all PEs. Each PE uses its own B column and scale.
    static uint8_t matmul(uint32_t *z, const uint32_t *d, const uint8_t *a, const uint8_t *b,
                          const uint8_t *scale_a, const uint8_t *scale_b, unsigned vs, unsigned npe,
                          unsigned reuse, InputFormat format, const MXDotp &dotp);

    /************************************************************
     *          Interfaces, Tracing and Control State           *
     ************************************************************/

    // Trace pipeline activity, TCDM responses and handshake signals in the waveform.
    void        trace_compute_state();
    void        trace_responses();
    static void trace_pulse(vp::Event &event, uint32_t value = 1);

    vp::Trace            trace;
    vp::IoSlave          input_itf{0, &MXCore::req};
    vp::IoMaster         tcdm_itf{&MXCore::tcdm_retry, &MXCore::tcdm_response};
    std::vector<std::unique_ptr<vp::IoSlave>> core_input_itfs;

    vp::WireMaster<bool> done;
    // The submitting core receives separate compute (0) and output (1) completion events.
    vp::WireMaster<bool> events[MAX_CORES][NB_EVENTS];

    // FSM scheduling and operating state
    vp::ClockEvent        *fsm_event;
    vp::ClockEvent        *fsm_update_event;
    vp::Register<uint32_t> reg_fsm_state;
    vp::Register<uint32_t> reg_busy;

    // Waveform signals for TCDM transfers, pipeline activity and completion events.
    vp::Event wave_req, wave_gnt, wave_rsp;
    vp::Register<uint32_t> wave_addr, wave_stream;
    vp::Event wave_dotp_fire;
    vp::Register<uint32_t> wave_pipe_valid;
    vp::Event wave_result_fire;
    vp::Register<uint32_t> wave_preload_wait, wave_preload_count;
    vp::Event wave_events;
    uint32_t wave_event_bits = 0;

    uint32_t tcdm_block_total = 0; // Total planned TCDM transfers
    uint32_t fsm_counter = 0;      // Number of issued TCDM requests
    int64_t  next_bus_cycle = 0;   // Earliest cycle for the next TCDM request
    int64_t  fsm_updated_at = -1;  // Last cycle in which the FSM was updated
    uint64_t num_matmul = 0;       // Number of completed jobs

    // Job startup and scheduling
    StartupPhase startup_phase = StartupPhase::NONE;
    int64_t startup_edge = 0;
    bool startup_overlap = false;
    unsigned pending_contexts = 0, pending_contexts_before_edge = 0;
    std::array<unsigned, 2> context_cores{}; // CPU core associated with each configuration bank
    bool compute_acknowledged = false;

    // If computation finishes while an older job is still writing back,
    // defer the acknowledgement until the cycle after its writeback completes.
    int64_t deferred_ack_at = -1;

    // Earliest cycle at which the next job can start.
    int64_t next_dispatch_at = 0;
    uint64_t next_output_id = 1, compute_output_id = 0;

    // Track computation and writeback of overlapping jobs
    std::deque<OutputJob> output_jobs;
    std::deque<StandaloneFrame> standalone_frames;
    bool finish_pending = false; // Return to IDLE on the next cycle
    bool compute_done_seen = false;
    bool data_drained = false, scale_drained = false;

    // Soft clear stops new memory transfers while preserving the HWPE FSM state.
    bool streamers_cleared = true;
    uint32_t compute_tile = 0;
    struct {
        uint32_t ctrl_engine;
        uint32_t tile_counts;
        uint32_t iter_count;
    } compute_config_before_edge{};

    // Job control registers and update timing
    uint8_t  job_id_counter = 0;
    int      job_state = 0; //  -2 when acquired but not yet committed, 0 otherwise.
    uint8_t  running_job_id = 0;
    uint8_t  finished_count = 0;
    uint32_t context_status = 0;
    int64_t  running_job_update_at = -1;
    int64_t  finished_access_at = -1;
    int64_t  job_registers_clocked_at = -1;
    // FINISHED, STATUS and RUNNING values before the clock edge.
    std::array<uint32_t, 3> job_registers_before_edge{};

    // A soft clear requested at cycle T is active from T+2 to T+4.
    std::deque<int64_t> engine_clear_windows, regfile_clear_windows;
    int64_t engine_clear_requested_at = -1, regfile_clear_requested_at = -1;

    // CPU core and event status
    unsigned offloading_core = 0;
    bool     event_pending = false;
    uint8_t  sw_evt = 0;

    /************************************************************
     *              Hardware and Job Configuration              *
     ************************************************************/

    // Hardware parameters
    unsigned tcdm_bank_width;
    unsigned tcdm_bank_number;
    unsigned vs;              // Input vector size in bytes per PE
    unsigned npe;             // Number of parallel processing elements
    unsigned reuse;           // Number of A rows sharing the same B vectors
    unsigned input_block_bytes = mxcore::DefaultInputBlockBytes;
    unsigned pipe_regs;       // Number of dot-product pipeline registers
    unsigned preload_threshold; // Minimum preloaded rows required to start computation
    unsigned num_cores;       // Number of CPU cores
    unsigned bandwidth;       // Bytes per TCDM beat

    // Use byte-stream repacking when the RTL FIFO layout cannot support the job.
    bool repack_streams = false;
    std::array<mxcore::FlexibleStream, NB_STREAMS> repack_streams_inputs;
    MXDotp   dotp;

    // Double-buffered job configuration registers
    std::array<mxcore::ConfigBank, 2> config_banks{};
    unsigned pointer_context = 0, running_context = 0;
    bool slave_triggered = false, slave_working = false;
    int64_t source_enqueue_at = 0, sink_enqueue_at = 0;
    int64_t running_context_update_at = -1;

    // Dimensions, byte addresses and formats decoded from the active job.
    // Matrix dimensions and base addresses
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
    // Input and output data formats
    InputFormat                      src_fmt = InputFormat::E5M2;
    unsigned                         elements_per_dotp = 0;
    unsigned                         input_block_elements = mxcore::DefaultInputBlockBytes;
    OutputFormat                     output_format = OutputFormat::FP32;
    unsigned                         result_bits = 32;
    // Quantization, preload and standalone mode settings
    bool                             quantize_mx = false;
    bool                             block_poison = false;
    bool                             preload = false;
    bool                             standalone = false;
    bool                             standalone_input_bf16 = false;

    // Matrix tiling and iteration counts
    unsigned a_row_tiles = 0;      // M / REUSE
    unsigned b_col_tiles = 0;      // N / NPE
    unsigned inner_tiles = 0;      // K / VS
    unsigned inner_blocks = 0;     // Number of scale blocks along K
    unsigned sa_vec_per_block = 0; // Number of A vectors sharing one scale

    // Tile sizes in bits
    uint32_t a_tile_size = 0;
    uint32_t b_tile_size = 0;
    uint32_t result_tile_size = 0;

    unsigned iter_count = 0; // Compute iterations per output tile
    unsigned in_count = 0;   // Inputs accepted by the dot-product pipeline
    unsigned out_count = 0;  // Results written to the partial sum buffer

    /************************************************************
     *                Stream and Pipeline State                 *
     ************************************************************/

    // Input byte addresses for TCDM reads. Each OutputJob tracks its own write addresses.
    uint32_t                         iter_a_addr = 0;
    uint32_t                         iter_b_addr = 0;
    uint32_t                         iter_scale_a_addr = 0;
    uint32_t                         iter_scale_b_addr = 0;
    uint32_t                         iter_preload_addr = 0;

    // Planned number of TCDM beats for each stream.
    std::array<uint32_t, NB_STREAMS> stream_total{};

    // Input beats enqueued in the HCI request FIFOs.
    // Z and SZ write requests are counted separately in OutputJob::issued.
    std::array<uint32_t, NB_STREAMS> stream_issued{};

    // Input data sizes in bytes
    uint32_t                         a_row_tile_bytes = 0;
    uint32_t                         b_matrix_bytes = 0;
    uint32_t                         scale_a_row_tile_bytes = 0;
    uint32_t                         scale_b_matrix_bytes = 0;

    // Track dot-product pipeline progress across the entire job.
    uint64_t expected_bundles = 0; // Total expected compute iterations
    uint64_t compute_count = 0;    // Iterations accepted by the pipeline
    uint64_t retired_count = 0;    // Iterations completed by the pipeline
    uint64_t expected_rows = 0;    // M * N / NPE
    uint8_t status = 0;            // Accumulated floating-point exception flags

    // Partial sum buffer row indices
    unsigned partial_read_row = 0;  // Read for accumulation
    unsigned partial_write_row = 0; // Write pipeline results
    unsigned result_read_row = 0;   // Read final results for output

    // Input stream metadata; array order is A, B, Scale A, Scale B.
    std::array<unsigned, NB_INPUT_STREAMS> input_width{};
    std::array<unsigned, NB_INPUT_STREAMS> input_push_lane{};
    std::array<unsigned, NB_INPUT_STREAMS> input_slice{};
    std::array<unsigned, NB_INPUT_STREAMS> input_row{};
    std::array<unsigned, NB_INPUT_STREAMS> input_scale_repeat{};
    std::array<unsigned, NB_INPUT_STREAMS> input_block{};
    std::array<bool, NB_INPUT_STREAMS>     input_push_ready{};
    std::array<bool, NB_INPUT_STREAMS>     input_pop_pending{};
    bool                                   scale_b_short = false;

    // Output buffer control. Index 0 for Z and index 1 for ScaleZ.
    std::array<unsigned, NB_OUTPUT_STREAMS> output_row_bytes{};
    std::array<unsigned, NB_OUTPUT_STREAMS> output_lanes{};
    std::array<unsigned, NB_OUTPUT_STREAMS> output_slice{};
    bool                                    result_rr_counter = false;

    // Input buffers for operand vectors and scales.
    FifoLanes                           a_buffer;
    mxcore::BBuffer                     b_buffer;
    FifoLanes                           scale_a_buffer;
    mxcore::BBuffer                     scale_b_buffer;

    // Dot-product pipeline registers
    std::vector<std::vector<uint32_t>> dotp_result_buffer;
    std::vector<uint8_t>               dotp_result_status;
    std::vector<bool>                  dotp_result_valid;

    // Store REUSE rows of NPE FP32 partial sums for accumulation.
    // Each K chunk updates all REUSE rows of the output tile.
    // Intermediate results feed the next K chunk, while results from
    // the last K chunk are marked as final and wait for writeback.
    std::vector<std::vector<uint32_t>> partial_sum_buffer;
    std::vector<bool>                  partial_sum_valid;
    std::vector<bool>                  partial_sum_final;
    std::vector<uint64_t>              partial_sum_owner;

    // Output FIFOs for results and their scales.
    std::deque<Bytes>                  result_buffer;
    std::deque<Bytes>                  result_scale_buffer;

    // Track the loading of C into the partial sum buffer.
    unsigned                           preload_row = 0;
    unsigned                           preload_word = 0;
    unsigned                           preload_count = 0;
    unsigned                           preload_final_count = 0;
    bool                               preload_wait = false;
    bool                               preload_push_ready = false;

    // Assemble FP32 or BF16 input rows for standalone quantization.
    FifoLanes                          standalone_buffer;
    unsigned                           standalone_push_lane = 0;
    unsigned                           standalone_slice = 0;
    uint32_t                           standalone_input_count = 0;
    bool                               standalone_input_done = false;

    // TCDM request slots and per-channel HCI FIFOs.
    std::vector<ReqSlot> req_slots;
    std::array<mxcore::HciFifo, NB_TCDM_CHANNELS> hci_fifos;

    int denied_req_slot = -1; // Request awaiting retry
    uint64_t epoch = 0;       // Identify requests invalidated by a clear

    // TCDM grant and response timing
    int64_t last_granted_at = -1, last_response_at = -1;
    int64_t response_edge_waiting_at = -1;
};
