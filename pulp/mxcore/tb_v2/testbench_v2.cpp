#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/register.hpp>
#include <vp/time/time_event.hpp>
#include "tb_tcdm_memory_v2.hpp"
#include "pulp/mxcore/mxcore_regs.hpp"
#include "pulp/mxcore/mxcore_v2.hpp"
#include "pulp/mxcore/quantizer.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

class MXCoreTestbench : public vp::Component {
public:
    explicit MXCoreTestbench(vp::ComponentConf &conf)
        : vp::Component(conf), timer(this, step), watchdog(this, timed_out),
          memory_event(this, memory_step), monitor_event(this, monitor), tail_event(this, tail_done),
          wave_clock_event(this, clock_wave), wave_reset(*this, "timing/reset", 1, true, 1),
          wave_clk(*this, "timing/clk", 1, true, 1) {
        output_file = get_js_config()->get_child_str("output_file");
        VS = get_js_config()->get_child_int("vector_size");
        Reuse = get_js_config()->get_child_int("reuse");
        NPE = get_js_config()->get_child_int("npe");

        no_stalls = get_js_config()->get_child_int("no_stalls");
        const double stall_probability = get_js_config()->get("stall_probability")->get_double();
        const int seed = get_js_config()->get_child_int("stall_seed");

        if (!std::isfinite(stall_probability) || stall_probability < 0 || stall_probability > 1 || seed < 0) {
            throw std::invalid_argument("Invalid MXCore memory stall probability/seed");
        }

        if (auto *block = get_js_config()->get("input_block_bytes")) {
            input_block_bytes = block->get_int();
        }

        load_grants(get_js_config()->get_child_str("grant_file"));

        if (!no_stalls && !replay_grants) {
            bank_grant_sampler.emplace(uint32_t(seed), stall_probability);
        }

        auto *entries = get_js_config()->get("jobs");

        if (!entries || !entries->get_size()) {
            single_job = configure_job(get_js_config());
            memory.resize(single_job.memory_bytes);
        }

        completion.set_sync_meth(completed);
        compute_completion.set_sync_meth(compute_completed);
        new_master_port("mmio", &mmio);
        new_master_port("dut_reset", &dut_reset);
        new_slave_port("memory", &memory_port);
        new_slave_port("compute_completion", &compute_completion);
        new_slave_port("completion", &completion);
    }

    void reset(bool active) override {
        reset_active = active;

        if (active) {
            reset_wall = WallClock::now();
            cancel_control_events();
            wave_clk.set(1);
            phase = Phase::RESET;
            register_index = 0;
            completion_seen = false;
            compute_seen = false;
            compute_level = completion_level = false;
            trigger_issue_cycle = trigger_return_cycle = -1;
            compute_raised_cycle = completion_raised_cycle = -1;
            single_job.timing = {};

            // The synchronous MMIO port has no response retained across reset.
            mmio_state = MmioState::IDLE;

            // Release pre-reset transactions asynchronously without modifying reloaded data.
            for (auto &transfer : memory_requests) {
                transfer.cancelled = true;
            }

            std::fill(memory.begin(), memory.end(), 0xa5);

            if (dut_reset.is_bound()) dut_reset.sync(true);
            wave_reset.set(1);
        } else {
            // Display the fixed TB clock with rising edges on GVSOC cycle boundaries.
            // This observer never drives the DUT and runs only when its VCD is selected.
            if (wave_clk.reg_event.get_event_active()) {
                wave_clock_event.enqueue(clock.get_period() / 2);
            }

            // rst_gen counts ten edges, then its reset FF releases on the next edge.
            timer.enqueue(ResetCycles + 1);
            watchdog.enqueue(ResetCycles + 1 + TimeoutCycles);
        }
    }

private:
    enum class Phase {
        RESET, START, SOFT_CLEAR, ACQUIRE, PROGRAM, TRIGGER, TRIGGER_RETURN, VERIFY_FINISHED, VERIFY_STATUS, VERIFY_RUNNING,
        WAIT_COMPLETION, FINISH_CLEAR, FINISH_CLEAR_RETURN, TAIL, DONE
    };
    enum class MmioState { IDLE, PENDING, RETURNED };

    unsigned VS, NPE, Reuse;
    unsigned input_block_bytes = mxcore::DefaultInputBlockBytes;
    static constexpr unsigned Bandwidth = mxcore::tb::BeatBytes;
    static constexpr unsigned ABase = 0;
    static constexpr int64_t TimeoutCycles = 1000000;
    static constexpr int64_t ResetCycles = 10;
    static constexpr int64_t TailTimePs = 10000; // RTL #(10ns), independent of clock frequency.

    vp::IoMaster mmio{nullptr, nullptr};
    vp::WireMaster<bool> dut_reset;
    vp::IoSlave memory_port{&MXCoreTestbench::access};
    vp::WireSlave<bool> completion;
    vp::WireSlave<bool> compute_completion;
    vp::ClockEvent timer;
    vp::ClockEvent watchdog;
    vp::ClockEvent memory_event;
    vp::ClockEvent monitor_event;
    vp::TimeEvent tail_event;
    vp::TimeEvent wave_clock_event;
    vp::Register<uint32_t> wave_reset, wave_clk;
    Phase phase = Phase::RESET;
    MmioState mmio_state = MmioState::IDLE;
    std::array<uint8_t, 4> mmio_data{};
    vp::IoReq mmio_request{0, nullptr, 4, false};
    int64_t mmio_issued_at = 0;
    unsigned register_index = 0;
    bool reset_active = true;
    bool completion_seen = false;
    bool compute_seen = false;
    bool compute_level = false;
    bool completion_level = false;
    int64_t trigger_issue_cycle = -1;
    int64_t trigger_return_cycle = -1;
    int64_t compute_raised_cycle = -1;
    int64_t completion_raised_cycle = -1;
    bool no_stalls = true;
    bool replay_grants = false;
    std::map<int64_t, uint32_t> grant_schedule;
    std::optional<mxcore::tb::BankGrantSampler> bank_grant_sampler;
    int64_t last_memory_attempt = -1;
    vp::IoReq *memory_retry_request = nullptr;

    struct MemoryRequest {
        vp::IoReq *request;
        mxcore::tb::MemoryBeat beat;
        bool cancelled = false;
    };

    struct MemoryResponse {
        MemoryRequest transfer;
        int64_t ready_at;
    };

    std::deque<MemoryRequest> memory_requests;
    std::deque<MemoryResponse> memory_responses;
    using WallClock = std::chrono::steady_clock;
    WallClock::time_point reset_wall{};

    struct JobTiming {
        WallClock::time_point config_wall{}, trigger_wall{}, compute_wall{}, output_wall{};
    };

    // Software-side description: MMIO words, external memory layout and golden data.
    struct Job {
        unsigned m, k, n, standalone_input_bits;
        bool preload, standalone;
        std::string input_format, output_format, input_file, golden_file;
        mxcore::ConfigBank registers;
        unsigned result_base, scale_base, result_bytes, scale_bytes, result_bits;
        unsigned required_input_bytes, memory_bytes;
        std::vector<uint8_t> golden;
        uint32_t trigger = 0;
        JobTiming timing;
    };

    std::vector<uint8_t> memory;
    std::string output_file;
    Job single_job{};
    std::vector<Job> jobs;
    bool sequence_mode = false;
    size_t submit_index = 0, compute_completions = 0, output_completions = 0;
    uint64_t full_queue_polls = 0;

    Job &submitting_job() {
        return sequence_mode ? jobs.at(submit_index) : single_job;
    }

    Job configure_job(js::Config *config) const {
        Job job{};
        job.input_file = config->get_child_str("input_file");
        job.golden_file = config->get_child_str("golden_file");
        job.input_format = config->get_child_str("input_format");
        job.output_format = config->get_child_str("output_format");
        job.preload = config->get_child_int("preload");
        job.standalone = config->get_child_int("standalone");
        job.standalone_input_bits = config->get_child_int("standalone_input_bits");
        job.m = config->get_child_int("m");
        job.k = config->get_child_int("k");
        job.n = config->get_child_int("n");

        // A zero M or N field encodes 1024 on the DUT. Use actual dimensions
        // here so memory sizing and the programmed job agree.
        if (!job.m || job.m > 1024 || (!job.standalone && !job.k) || job.k > 4095 || !job.n || job.n > 1024) {
            throw std::invalid_argument("MXCore requires M/N in [1,1024] and GEMM K in [1,4095]");
        }

        const unsigned input_bits = config->get_child_int("input_bits");
        const unsigned block_bytes = job.standalone ? mxcore::DefaultInputBlockBytes : input_block_bytes;
        const unsigned input_block_elements = block_bytes * 8 / input_bits;
        const uint32_t input_control = config->get_child_int("input_control");
        const uint32_t output_control = config->get_child_int("output_control");

        const unsigned elements_per_dotp = VS * 8 / input_bits;
        const unsigned a_row_tiles = job.m / Reuse;
        const unsigned b_col_tiles = job.n / NPE;
        const unsigned inner_tiles = job.k / VS;
        const unsigned inner_blocks = (job.k + input_block_elements - 1) / input_block_elements;
        const unsigned compute_chunks = job.k / elements_per_dotp;
        const unsigned sa_vec_per_block = std::min(block_bytes / VS, compute_chunks);
        const unsigned output_groups_per_row = mxcore::output_block_count(NPE);

        const unsigned b_base = job.standalone ? ABase : ABase + job.m * job.k * input_bits / 8;
        const unsigned scale_a_base = job.standalone ? ABase : b_base + job.k * job.n * input_bits / 8;
        const unsigned scale_b_base = job.standalone ? ABase : scale_a_base + job.m * inner_blocks;
        job.result_base = job.standalone ? ABase : scale_b_base + job.n * inner_blocks;

        job.result_bits = config->get_child_int("result_bits");
        job.scale_bytes = job.result_bits <= 8 ? job.m * b_col_tiles * output_groups_per_row : 0;
        job.result_bytes = mxcore::packed_bytes(job.m * job.n * job.result_bits);

        const unsigned c_input_bytes = job.standalone ? job.m * job.n * job.standalone_input_bits / 8
                                     : job.preload ? job.m * job.n * 4 : 0;
        job.required_input_bytes = job.result_base + c_input_bytes;
        job.scale_base = job.result_base + (job.preload || job.standalone ? c_input_bytes : job.result_bytes);
        job.memory_bytes = std::max(job.scale_base + job.scale_bytes, job.result_base + job.result_bytes) +
                           Bandwidth;

        auto &regs = job.registers;
        regs[mxcore::VECTOR_A_PTR] = ABase;
        regs[mxcore::VECTORS_B_PTR] = b_base;
        regs[mxcore::SCALE_A_PTR] = scale_a_base;
        regs[mxcore::SCALE_B_PTR] = scale_b_base;
        regs[mxcore::PRELOAD_BIAS_PTR] = job.result_base;
        regs[mxcore::RESULT_PTR] = job.result_base;
        regs[mxcore::RESULT_SCALE_PTR] = job.scale_base;

        regs[mxcore::GEMM_SIZE] = ((job.n & 1023u) << 22) | (job.k << 10) | (job.m & 1023u);
        regs[mxcore::CTRL_ENGINE] =
            input_control | (uint32_t(mxcore::Operation::SDOTP) << 3) | output_control |
            (uint32_t(job.preload) << 26) | (uint32_t(job.standalone) << 27) |
            (uint32_t(job.standalone && job.standalone_input_bits == 16) << 28);
        regs[mxcore::TILE_COUNTS] =
            ((sa_vec_per_block & 63u) << 23) | ((inner_blocks & 127u) << 16) |
            ((inner_tiles & 127u) << 9) | ((b_col_tiles & 31u) << 4) | (a_row_tiles & 15u);

        regs[mxcore::A_TILE_SIZE] = Reuse * VS * input_bits;
        regs[mxcore::B_TILE_SIZE] = NPE * VS * input_bits;
        regs[mxcore::PRELOAD_TILE_SIZE] = Reuse * NPE * (job.standalone ? job.standalone_input_bits : 32);
        regs[mxcore::RESULT_TILE_SIZE] = Reuse * NPE * job.result_bits;
        regs[mxcore::RESULT_SCALE_TILE_SIZE] = Reuse * output_groups_per_row * mxcore::ScaleWidth;
        regs[mxcore::ITER_COUNT] = Reuse * compute_chunks;

        return job;
    }

    void load_jobs(js::Config *entries) {
        sequence_mode = true;
        jobs.clear();
        std::vector<uint8_t> all_memory;

        for (auto *entry : entries->get_elems()) {
            Job job = configure_job(entry);
            const size_t base = (all_memory.size() + 63) & ~size_t(63);

            if (base + job.memory_bytes > 512 * 1024 * 1024) {
                throw std::invalid_argument("Job list exceeds the TB's 512 MiB memory limit");
            }

            memory.assign(job.memory_bytes, 0);
            load_input(job);
            load_golden(job);
            job.trigger = entry->get_child_int("trigger_value");

            for (unsigned i = mxcore::VECTOR_A_PTR; i <= mxcore::RESULT_SCALE_PTR; ++i) {
                job.registers[i] += uint32_t(base);
            }

            job.result_base += base;
            job.scale_base += base;

            all_memory.resize(base + memory.size());
            std::copy(memory.begin(), memory.end(), all_memory.begin() + base);

            jobs.push_back(std::move(job));
        }

        memory = std::move(all_memory);
        submit_index = compute_completions = output_completions = 0;
        full_queue_polls = 0;
    }

    bool next_memory_token(std::istream &input, std::string &token,
                           unsigned &line, unsigned &token_line, const std::string &path) const {
        token.clear();

        for (;;) {
            const int ch = input.peek();
            if (ch == std::char_traits<char>::eof()) return !token.empty();

            if (std::isspace(static_cast<unsigned char>(ch))) {
                input.get();
                if (ch == '\n') ++line;
                if (!token.empty()) return true;
                continue;
            }

            if (ch == '/') {
                input.get();
                const int kind = input.get();

                if (kind == '/') {
                    int current;

                    while ((current = input.get()) != std::char_traits<char>::eof()) {
                        if (current == '\n') {
                            ++line;
                            break;
                        }
                    }
                } else if (kind == '*') {
                    bool closed = false;
                    int current;

                    while ((current = input.get()) != std::char_traits<char>::eof()) {
                        if (current == '\n') ++line;

                        if (current == '*' && input.peek() == '/') {
                            input.get();
                            closed = true;
                            break;
                        }
                    }

                    if (!closed) {
                        throw std::runtime_error("Unterminated comment in hex file " + path);
                    }
                } else {
                    throw std::runtime_error("Invalid hex file comment in " + path + " at line " +
                                             std::to_string(line));
                }

                if (!token.empty()) return true;
                continue;
            }

            if (token.empty()) token_line = line;
            token.push_back(char(input.get()));
        }
    }

    uint32_t memory_hex_word(const std::string &token, unsigned line, const std::string &path) const {
        uint32_t value = 0;
        bool has_digit = false;

        for (unsigned char ch : token) {
            if (ch == '_') continue;
            unsigned digit;

            if (ch >= '0' && ch <= '9') {
                digit = ch - '0';
            } else if (ch >= 'a' && ch <= 'f') {
                digit = ch - 'a' + 10;
            } else if (ch >= 'A' && ch <= 'F') {
                digit = ch - 'A' + 10;
            } else {
                throw std::runtime_error("Invalid hex token '" + token + "' in " + path + " at line " +
                                         std::to_string(line) + "; only known 32-bit words are supported");
            }

            if (value > 0x0fffffffu) {
                throw std::runtime_error("Hex word exceeds 32 bits in " + path + " at line " +
                                         std::to_string(line));
            }

            value = (value << 4) | digit;
            has_digit = true;
        }

        if (!has_digit) {
            throw std::runtime_error("Missing hex value in " + path + " at line " + std::to_string(line));
        }

        return value;
    }

    void load_input(const Job &job) {
        const auto &input_file = job.input_file;
        std::ifstream input(input_file);

        if (!input) {
            throw std::runtime_error("Cannot open hex memory file: " + input_file);
        }

        std::vector<bool> loaded((job.required_input_bytes + 3) / 4, false);
        uint64_t word_address = ABase / 4;
        unsigned line = 1, token_line = 1;
        std::string token;

        while (next_memory_token(input, token, line, token_line, input_file)) {
            if (token.front() == '@') {
                // $readmemh addresses index memory[] words, not individual bytes.
                word_address = memory_hex_word(token.substr(1), token_line, input_file);
                continue;
            }

            const uint32_t value = memory_hex_word(token, token_line, input_file);
            const uint64_t address = word_address * 4;

            if (address > memory.size() || 4 > memory.size() - address) {
                throw std::runtime_error("Hex memory address outside configured TB memory at line " +
                                         std::to_string(token_line));
            }

            for (unsigned byte = 0; byte < 4; ++byte) {
                memory[address + byte] = uint8_t(value >> (8 * byte));
            }

            if (word_address < loaded.size()) loaded[word_address] = true;
            ++word_address;
        }

        if (input.bad()) {
            throw std::runtime_error("Cannot read hex memory file: " + input_file);
        }

        const auto missing = std::find(loaded.begin(), loaded.end(), false);

        if (missing != loaded.end()) {
            std::ostringstream address;
            address << std::hex << std::distance(loaded.begin(), missing);
            throw std::runtime_error("Hex memory file is missing required input word @" + address.str());
        }
    }

    void load_golden(Job &job) {
        const auto &golden_file = job.golden_file;
        auto &golden_output = job.golden;
        std::ifstream input(golden_file);

        if (!input) {
            throw std::runtime_error("Cannot open golden result file: " + golden_file);
        }

        const size_t expected_bytes = size_t(job.result_bytes) + job.scale_bytes;
        const size_t expected_words = (expected_bytes + 3) / 4;
        golden_output.clear();
        golden_output.reserve(expected_bytes);
        size_t words = 0;
        unsigned line = 1, token_line = 1;
        std::string token;

        while (next_memory_token(input, token, line, token_line, golden_file)) {
            if (words == expected_words) {
                throw std::runtime_error("Golden result file has extra data: " + golden_file + "; expected " +
                                         std::to_string(expected_words) + " 32-bit words");
            }

            const uint32_t value = memory_hex_word(token, token_line, golden_file);

            // PyGolden packs little-endian 32-bit words as [Z][SZ]. Ignore final word padding.
            for (unsigned byte = 0; byte < 4 && golden_output.size() < expected_bytes; ++byte) {
                golden_output.push_back(uint8_t(value >> (8 * byte)));
            }

            ++words;
        }

        if (input.bad()) {
            throw std::runtime_error("Cannot read golden result file: " + golden_file);
        }

        if (words != expected_words) {
            throw std::runtime_error("Golden result file size mismatch: " + golden_file + "; expected " +
                                     std::to_string(expected_words) + " 32-bit words, got " +
                                     std::to_string(words));
        }
    }

    size_t compare_region(const std::vector<uint8_t> &golden_output, const char *name,
                          unsigned base, size_t golden_offset,
                          size_t count, unsigned bits, unsigned &reported,
                          std::string &first_mismatch) const {
        size_t matched = 0;

        for (size_t i = 0; i < count; ++i) {
            const size_t offset = i * bits / 8;
            uint32_t actual = 0, expected = 0;

            if (bits == 4) {
                const unsigned shift = unsigned(i % 2) * 4;
                actual = (memory[base + offset] >> shift) & 15u;
                expected = (golden_output[golden_offset + offset] >> shift) & 15u;
            } else {
                for (unsigned byte = 0; byte < bits / 8; ++byte) {
                    actual |= uint32_t(memory[base + offset + byte]) << (8 * byte);
                    expected |= uint32_t(golden_output[golden_offset + offset + byte]) << (8 * byte);
                }
            }

            if (actual == expected) {
                ++matched;
            } else if (reported < 8) {
                std::ostringstream detail;
                detail << name << '[' << i << "] @ 0x" << std::hex << base + offset << ": expected=0x"
                       << std::setfill('0') << std::setw(bits / 4) << expected << ", actual=0x"
                       << std::setw(bits / 4) << actual;
                if (first_mismatch.empty()) first_mismatch = detail.str();
                std::cout << "[TB] Mismatch " << detail.str() << '\n';
                ++reported;
            }
        }

        return matched;
    }

    void print_accuracy(const char *name, size_t matched, size_t total) const {
        std::ostringstream summary;
        summary << "[TB] " << name << ": ";

        if (total) {
            summary << std::fixed << std::setprecision(6) << 100.0 * double(matched) / double(total);
        } else {
            summary << "N/A";
        }
        summary << " (" << matched << '/' << total << ')';
        std::cout << summary.str() << '\n';
    }

    bool check_output(const Job &job) const {
        const size_t values = size_t(job.m) * job.n;
        unsigned reported = 0;
        std::string first_mismatch;
        const size_t z_matched = compare_region(job.golden, "Z", job.result_base, 0, values,
                                                job.result_bits, reported, first_mismatch);
        const size_t sz_matched = compare_region(job.golden, "SZ", job.scale_base, job.result_bytes,
                                                 job.scale_bytes, 8, reported, first_mismatch);
        print_accuracy("Golden accuracy — Z (%)", z_matched, values);
        print_accuracy("Golden accuracy — SZ (%)", sz_matched, job.scale_bytes);
        const bool passed = z_matched == values && sz_matched == job.scale_bytes;
        std::cout << "[TB] Golden check (PASS/FAIL): " << (passed ? "PASS" : "FAIL") << '\n'
                  << "[TB] Notes / first mismatch: " << (passed ? "none" : first_mismatch) << '\n';
        return passed;
    }

    void load_grants(const std::string &path) {
        replay_grants = !path.empty();
        if (!replay_grants) return;

        std::ifstream input(path);

        if (!input) {
            throw std::runtime_error("Cannot open MXCore grant file: " + path);
        }

        std::string line;
        unsigned line_number = 0;

        while (std::getline(input, line)) {
            ++line_number;
            const auto comment = line.find('#');
            if (comment != std::string::npos) line.resize(comment);
            std::istringstream fields(line);
            fields >> std::ws;
            if (fields.eof()) continue;
            int64_t cycle;
            std::string mask, extra;

            if (!(fields >> cycle >> mask) || cycle < 0 || (fields >> extra)) {
                throw std::runtime_error("Invalid MXCore grant file line " + std::to_string(line_number));
            }

            std::size_t end;
            const unsigned long grants = std::stoul(mask, &end, 16);

            if (end != mask.size() || grants > mxcore::tb::AllBankGrants ||
                !grant_schedule.emplace(cycle, uint32_t(grants)).second) {
                throw std::runtime_error("Invalid/duplicate MXCore grant mask on line " +
                                         std::to_string(line_number));
            }
        }

        if (!input.eof()) {
            throw std::runtime_error("Cannot read MXCore grant file: " + path);
        }
    }

    uint32_t bank_grants(int64_t cycle) {
        if (no_stalls) return mxcore::tb::AllBankGrants;

        if (replay_grants) {
            const auto entry = grant_schedule.find(cycle);
            return entry == grant_schedule.end() ? mxcore::tb::AllBankGrants : entry->second;
        }

        return bank_grant_sampler->sample(cycle);
    }

    void peripheral(unsigned address, bool write, uint32_t value = 0) {
        if (mmio_state != MmioState::IDLE) {
            throw std::logic_error("MXCore testbench already has an outstanding register access");
        }

        for (unsigned i = 0; i < mmio_data.size(); ++i) {
            mmio_data[i] = value >> (8 * i);
        }

        mmio_request.prepare();
        mmio_request.set_addr(address);
        mmio_request.set_data(mmio_data.data());
        mmio_request.set_size(mmio_data.size());
        mmio_request.set_is_write(write);
        mmio_request.initiator = this;
        mmio_issued_at = clock.get_cycles();
        mmio_state = MmioState::PENDING;

        if (phase == Phase::PROGRAM && register_index == 0) {
            submitting_job().timing.config_wall = WallClock::now();
        }

        const auto status = mmio.req(&mmio_request);

        if (status != vp::IO_REQ_DONE) {
            throw std::runtime_error("MXCore synchronous register port must return DONE");
        }

        if (phase == Phase::TRIGGER && mmio_request.get_resp_status() == vp::IO_RESP_OK) {
            submitting_job().timing.trigger_wall = WallClock::now();
        }

        handle_mmio_response(&mmio_request);
    }

    void handle_mmio_response(vp::IoReq *request) {
        if (request != &mmio_request || mmio_state != MmioState::PENDING) {
            throw std::logic_error("Unexpected MXCore testbench register response");
        }

        if (request->get_resp_status() != vp::IO_RESP_OK) {
            throw std::runtime_error("MXCore testbench register access failed");
        }

        mmio_state = MmioState::RETURNED;
        const int64_t now = clock.get_cycles();

        // DONE returns inline; the annotated latency still delays the TB.
        const int64_t ready_at = std::max(now, mmio_issued_at +
            std::max(int64_t(1), request->get_full_latency()));
        timer.enqueue(ready_at - now);
    }

    void finish_peripheral() {
        uint32_t readback = 0;

        for (unsigned i = 0; i < mmio_data.size(); ++i) {
            readback |= uint32_t(mmio_data[i]) << (8 * i);
        }

        const bool write = mmio_request.get_is_write();
        mmio_state = MmioState::IDLE;

        switch (phase) {
        case Phase::SOFT_CLEAR:
            phase = Phase::ACQUIRE;

            if (sequence_mode) {
                timer.enqueue(4);
                return;
            }
            break;

        case Phase::ACQUIRE:
            // The RTL polls while status[31] is set; the watchdog bounds retries.
            if (!(readback & (1u << 31))) {
                if (sequence_mode && readback != uint8_t(submit_index)) {
                    throw std::logic_error("ACQUIRE job ID " + std::to_string(readback) + " expected " +
                                           std::to_string(uint8_t(submit_index)));
                }

                phase = Phase::PROGRAM;
            } else if (sequence_mode && readback == uint32_t(-1)) {
                ++full_queue_polls;
            }
            break;

        case Phase::PROGRAM:
            if (++register_index == submitting_job().registers.size()) {
                phase = Phase::TRIGGER;
            }
            break;

        case Phase::TRIGGER:
            if (submitting_job().timing.trigger_wall == WallClock::time_point{}) {
                throw std::logic_error("MXCore trigger response arrived without acceptance");
            }

            phase = Phase::TRIGGER_RETURN;
            timer.enqueue(1); // PERIPH_WRITE's final termination edge.
            return;

        case Phase::VERIFY_FINISHED:
            if (readback != std::min<size_t>(2, jobs.size())) {
                throw std::logic_error("FINISHED count mismatch");
            }

            phase = Phase::VERIFY_STATUS;
            break;

        case Phase::VERIFY_STATUS:
            if (readback != 0) {
                throw std::logic_error("STATUS not free after all jobs");
            }

            phase = Phase::VERIFY_RUNNING;
            break;

        case Phase::VERIFY_RUNNING:
            if (readback != uint8_t(jobs.size())) {
                throw std::logic_error("RUNNING count/wrap mismatch");
            }

            std::cout << "[JOBS] CSR PASS FINISHED=" << std::min<size_t>(2,jobs.size())
                      << " STATUS=0 RUNNING=" << readback << " full_queue_polls=" << full_queue_polls << '\n';
            phase = Phase::FINISH_CLEAR;
            break;

        case Phase::FINISH_CLEAR:
            phase = Phase::FINISH_CLEAR_RETURN;
            timer.enqueue(1);
            return;

        default:
            throw std::logic_error("Unexpected completed MXCore register access");
        }

        // Wait 2 cycles after a write, or 1 after a read, before the next access.
        timer.enqueue(write ? 2 : 1);
    }

    static void clock_wave(vp::Block *block, vp::TimeEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        self.wave_clk.set(self.wave_clk.get() ^ 1u);
        self.wave_clock_event.enqueue(self.clock.get_period() / 2);
    }

    static void step(vp::Block *block, vp::ClockEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        try {
            if (self.reset_active) return;

            if (self.phase == Phase::RESET) {
                if (!self.dut_reset.is_bound()) {
                    throw std::logic_error("MXCore testbench DUT reset is not connected");
                }

                self.dut_reset.sync(false);
                self.wave_reset.set(0);
                auto *entries = self.get_js_config()->get("jobs");

                if (entries && entries->get_size()) {
                    self.load_jobs(entries);
                } else {
                    self.load_input(self.single_job);
                    self.load_golden(self.single_job);
                }
                self.phase = Phase::START;
                self.timer.enqueue(0);
                return;
            }

            if (self.mmio_state == MmioState::RETURNED) {
                self.finish_peripheral();
                return;
            }

            if (self.mmio_state == MmioState::PENDING) return;

            switch (self.phase) {
            case Phase::START: {
                const auto &job = self.submitting_job();
                std::cout << "[TB] CONFIG M=" << job.m << " K=" << job.k << " N=" << job.n
                          << " VS=" << self.VS << " NPE=" << self.NPE << " REUSE=" << self.Reuse
                          << " input=" << job.input_format << " output=" << job.output_format
                          << " preload=" << job.preload << " standalone=" << job.standalone;

                if (job.standalone) {
                    std::cout << " standalone_input=" << (job.standalone_input_bits == 16 ? "bf16" : "fp32");
                } else if (self.input_block_bytes != mxcore::DefaultInputBlockBytes) {
                    std::cout << " input_block_bytes=" << self.input_block_bytes;
                }
                std::cout << " no_stalls=" << self.no_stalls << '\n';
                self.phase = Phase::SOFT_CLEAR;

                // After wait(rst_n), PERIPH_WRITE waits for its setup edge,
                // then the slave samples req at the following rising edge.
                self.timer.enqueue(2);
                break;
            }

            case Phase::SOFT_CLEAR:
                self.peripheral(mxcore::SOFT_CLEAR, true, 0);
                break;

            case Phase::ACQUIRE:
                self.peripheral(mxcore::ACQUIRE, false);
                break;

            case Phase::PROGRAM:
                self.peripheral(mxcore::CONFIG_BASE + self.register_index * 4, true,
                                self.submitting_job().registers[self.register_index]);
                break;

            case Phase::TRIGGER:
                self.trigger_issue_cycle = self.clock.get_cycles();
                if (self.watchdog.is_enqueued()) self.watchdog.cancel();
                self.watchdog.enqueue(TimeoutCycles);
                if (!self.sequence_mode) self.monitor_event.enqueue(1);

                if (self.sequence_mode) {
                    std::cout << "[JOB " << self.submit_index << "] TRIGGER " << self.trigger_issue_cycle
                              << '\n';
                }

                self.peripheral(mxcore::TRIGGER, true, self.submitting_job().trigger);
                break;

            case Phase::TRIGGER_RETURN:
                self.trigger_return_cycle = self.clock.get_cycles();

                if (self.sequence_mode && ++self.submit_index < self.jobs.size()) {
                    self.register_index = 0;
                    self.phase = Phase::ACQUIRE;

                    // The RTL TB waits 10 ns (5 cycles) before the next ACQUIRE.
                    self.timer.enqueue(5);
                } else {
                    self.phase = Phase::WAIT_COMPLETION;

                    if (self.completion_seen && !self.sequence_mode) {
                        self.begin_finish();
                    }
                }
                break;

            case Phase::VERIFY_FINISHED:
                self.peripheral(mxcore::FINISHED, false);
                break;

            case Phase::VERIFY_STATUS:
                self.peripheral(mxcore::STATUS, false);
                break;

            case Phase::VERIFY_RUNNING:
                self.peripheral(mxcore::RUNNING, false);
                break;

            case Phase::FINISH_CLEAR:
                self.peripheral(mxcore::SOFT_CLEAR, true, 0);
                break;

            case Phase::FINISH_CLEAR_RETURN:
                self.phase = Phase::TAIL;
                self.tail_event.enqueue(TailTimePs);
                break;

            case Phase::RESET:
            case Phase::WAIT_COMPLETION:
            case Phase::TAIL:
            case Phase::DONE:
                break;
            }
        } catch (const std::exception &error) {
            self.fail(error.what());
        }
    }

    void cancel_control_events() {
        // The memory responder must still service transactions retained across reset.
        if (timer.is_enqueued()) timer.cancel();
        if (watchdog.is_enqueued()) watchdog.cancel();
        if (monitor_event.is_enqueued()) monitor_event.cancel();
        if (tail_event.is_enqueued()) tail_event.cancel();
        if (wave_clock_event.is_enqueued()) wave_clock_event.cancel();
    }

    void fail(const std::string &message) {
        std::cerr << "[TB] " << message << '\n';
        cancel_control_events();
        phase = Phase::DONE;
        time.get_engine()->quit(1);
    }

    static void timed_out(vp::Block *block, vp::ClockEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        self.fail("MXCore testbench register access or completion timeout");
    }

    static vp::IoReqStatus access(vp::Block *block, vp::IoReq *request) {
        auto &self = *static_cast<MXCoreTestbench *>(block);

        if (self.memory_retry_request) {
            if (request != self.memory_retry_request || self.memory_requests.empty() ||
                self.memory_requests.front().request != request) {
                throw std::logic_error("Unexpected MXCore TCDM request inside retry");
            }

            auto transfer = std::move(self.memory_requests.front());
            self.memory_requests.pop_front();
            self.memory_retry_request = nullptr;
            static_cast<mxcore::TcdmRequest *>(request)->set_withdraw_callback(nullptr, nullptr);
            self.memory_responses.push_back({std::move(transfer), self.clock.get_cycles() + 1});
            return vp::IO_REQ_GRANTED;
        }

        const auto reject = [request]() {
            request->set_resp_status(vp::IO_RESP_INVALID);
            return vp::IO_REQ_DONE;
        };

        mxcore::tb::MemoryBeat beat;
        beat.address = request->get_addr();
        auto *transfer = static_cast<mxcore::TcdmRequest *>(request);

        // The job-list memory image is byte-addressed. Single-job memory also
        // accepts the RTL word-address convention advertised by the request.
        beat.byte_addressed = self.sequence_mode || transfer->is_byte_addressed();
        const uint64_t size = request->get_size();

        if (!size || size > Bandwidth || !request->get_data() || !request->is_first || !request->is_last ||
            (request->get_opcode() != vp::READ && request->get_opcode() != vp::WRITE)) {
            return reject();
        }

        beat.size = unsigned(size);
        beat.write = request->get_is_write();
        if (!beat.valid(self.memory.size())) return reject();

        if (beat.write) {
            std::copy_n(request->get_data(), beat.size, beat.data.begin());

            if (const uint8_t *strb = request->get_strb()) {
                beat.write_strobes = 0;

                for (unsigned i = 0; i < beat.size; ++i) {
                    if (strb[i]) beat.write_strobes |= uint64_t(1) << i;
                }
            }
        }

        self.memory_requests.push_back({request, std::move(beat)});
        transfer->set_withdraw_callback(withdraw_memory_request, &self);
        if (!self.memory_event.is_enqueued()) self.memory_event.enqueue(0);

        // Record arbitration intent only. DENIED leaves ownership with MXCore;
        // memory_step opens a same-cycle acceptance window through retry().
        return vp::IO_REQ_DENIED;
    }

    static void grant_memory_request(MXCoreTestbench &self, int64_t now) {
        if (!self.memory_requests.empty() && self.last_memory_attempt != now) {
            self.last_memory_attempt = now;
            auto &transfer = self.memory_requests.front();
            const bool granted =
                transfer.cancelled || transfer.beat.accept(self.memory, self.bank_grants(now));

            if (granted) {
                // Bank effects are settled before retry. The re-send must be
                // accepted synchronously, without another bank access this cycle.
                self.memory_retry_request = transfer.request;
                self.memory_port.retry();

                if (self.memory_retry_request) {
                    self.memory_retry_request = nullptr;
                    throw std::logic_error("MXCore did not resend its TCDM request inside retry");
                }
            }
        }
    }

    static bool withdraw_memory_request(void *context, vp::IoReq *request, bool after_clock_edge) {
        auto &self = *static_cast<MXCoreTestbench *>(context);

        // req remains asserted before a synchronous clear edge. Preserve a
        // same-edge grant (and any partial bank writes) before withdrawing it.
        if (after_clock_edge) {
            grant_memory_request(self, self.clock.get_cycles());
        }

        const auto found = std::find_if(self.memory_requests.begin(), self.memory_requests.end(),
                                       [request](const MemoryRequest &transfer) {
                                           return transfer.request == request;
                                       });

        if (found == self.memory_requests.end()) {
            return false; // Already accepted.
        }

        self.memory_requests.erase(found);
        return true;
    }

    static void memory_step(vp::Block *block, vp::ClockEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        const int64_t now = self.clock.get_cycles();

        while (!self.memory_responses.empty() && self.memory_responses.front().ready_at <= now) {
            auto response = std::move(self.memory_responses.front());
            self.memory_responses.pop_front();
            auto &transfer = response.transfer;

            if (!transfer.beat.write) {
                std::copy_n(transfer.beat.data.begin(), transfer.beat.size, transfer.request->get_data());
            }

            transfer.request->set_resp_status(vp::IO_RESP_OK);

            if (self.memory_port.resp(transfer.request) != vp::IO_RESP_ACCEPTED) {
                throw std::logic_error("MXCore must accept its single-request TCDM response");
            }
        }

        grant_memory_request(self, now);

        if (!self.memory_requests.empty() || !self.memory_responses.empty()) {
            self.memory_event.enqueue(1);
        }
    }

    void save_output(const Job &job, const std::filesystem::path &path) const {
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path());
        }

        std::ofstream output(path);

        if (!output) {
            throw std::runtime_error("Cannot create testbench output file: " + path.string());
        }

        output << std::hex << std::setfill('0');

        // The golden format packs Z followed by SZ into little-endian words.
        const size_t total_bytes = size_t(job.result_bytes) + job.scale_bytes;

        for (size_t offset = 0; offset < total_bytes; offset += 4) {
            uint32_t word = 0;

            for (unsigned byte = 0; byte < 4 && offset + byte < total_bytes; ++byte) {
                const size_t index = offset + byte;
                const size_t address = index < job.result_bytes ? job.result_base + index
                                                                : job.scale_base + index - job.result_bytes;
                word |= uint32_t(memory[address]) << (8 * byte);
            }

            output << std::setw(8) << word << '\n';
        }

        output.close();

        if (!output) {
            throw std::runtime_error("Cannot write testbench output file: " + path.string());
        }

        std::cout << "[TB] OUTPUT file=" << path.string() << '\n';
    }

    static void compute_completed(vp::Block *block, bool value) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        self.compute_level = value;

        if (!value || self.reset_active || self.phase == Phase::RESET || self.phase == Phase::DONE) {
            return;
        }

        if (self.trigger_issue_cycle < 0) {
            self.fail("MXCore compute event arrived before the testbench trigger");
            return;
        }

        if (self.sequence_mode) {
            if (self.compute_completions >= self.jobs.size()) {
                self.fail("Duplicate compute event");
                return;
            }

            const size_t index = self.compute_completions++;
            self.jobs[index].timing.compute_wall = WallClock::now();
            std::cout << "[JOB " << index << "] COMPUTE " << self.clock.get_cycles() << '\n';
        } else if (self.compute_raised_cycle < 0) {
            self.compute_raised_cycle = self.clock.get_cycles();
            self.single_job.timing.compute_wall = WallClock::now();
        }
    }

    static void completed(vp::Block *block, bool value) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        self.completion_level = value;

        if (!value || self.reset_active || self.phase == Phase::RESET || self.phase == Phase::DONE) {
            return;
        }

        if (self.trigger_issue_cycle < 0) {
            self.fail("MXCore output event arrived before the testbench trigger");
            return;
        }

        if (self.sequence_mode) {
            try {
                if (self.output_completions >= self.jobs.size()) {
                    throw std::logic_error("Duplicate output event");
                }

                const size_t index = self.output_completions;
                auto &job = self.jobs[index];

                if (job.timing.compute_wall == WallClock::time_point{}) {
                    throw std::logic_error("Output before its compute event");
                }

                job.timing.output_wall = WallClock::now();
                std::cout << "[JOB " << index << "] OUTPUT " << self.clock.get_cycles() << '\n';
                std::filesystem::path path(self.output_file);
                path.replace_filename(path.stem().string() + "_job" + std::to_string(index) + ".txt");
                self.save_output(job, path);

                if (!self.check_output(job)) {
                    throw std::logic_error("Job output differs from golden");
                }

                if (++self.output_completions == self.jobs.size()) {
                    self.phase = Phase::VERIFY_FINISHED;
                    self.timer.enqueue(3);
                }
            } catch (const std::exception &error) {
                self.fail(error.what());
            }
        } else if (self.completion_raised_cycle < 0) {
            self.completion_raised_cycle = self.clock.get_cycles();
            self.single_job.timing.output_wall = WallClock::now();
        }
    }

    static void monitor(vp::Block *block, vp::ClockEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        if (self.reset_active || self.phase == Phase::DONE) return;
        try {
            const int64_t now = self.clock.get_cycles();

            // Sample each event on the next edge, before that edge's DUT updates.
            // Assertion timestamps keep callback ordering from losing a pulse.
            if (!self.compute_seen && self.compute_raised_cycle >= 0 && now > self.compute_raised_cycle) {
                self.compute_seen = true;
            }

            if (!self.completion_seen && self.completion_raised_cycle >= 0 &&
                now > self.completion_raised_cycle) {
                self.completion_seen = true;
                if (self.phase == Phase::WAIT_COMPLETION) self.begin_finish();
            }

            if (!self.completion_seen) self.monitor_event.enqueue(1);
        } catch (const std::exception &error) {
            self.fail(error.what());
        }
    }

    void begin_finish() {
        if (!compute_seen || trigger_return_cycle < 0) {
            throw std::logic_error("MXCore output completed without compute/trigger completion");
        }

        if (watchdog.is_enqueued()) watchdog.cancel();
        watchdog.enqueue(TimeoutCycles);
        phase = Phase::FINISH_CLEAR;
        timer.enqueue(1); // Setup edge for the RTL TB's final PERIPH_WRITE.
    }

    static void tail_done(vp::Block *block, vp::TimeEvent *) {
        auto &self = *static_cast<MXCoreTestbench *>(block);
        if (self.reset_active || self.phase != Phase::TAIL) return;
        try {
            if (self.compute_level || self.completion_level) {
                throw std::logic_error("MXCore completion events remain asserted after final soft clear");
            }

            self.finish_run();
        } catch (const std::exception &error) {
            self.fail(error.what());
        }
    }

    void print_job_timing(const std::string &label, const JobTiming &timing) const {
        std::ostringstream summary;
        summary << std::fixed << std::setprecision(3) << "[WALL]";
        if (sequence_mode) summary << ' ' << label;
        const auto ms = [](WallClock::time_point start, WallClock::time_point end) {
            return std::chrono::duration<double, std::milli>(end - start).count();
        };
        summary << " reset_to_config_ms=" << ms(reset_wall, timing.config_wall)
                << " config_to_trigger_ms=" << ms(timing.config_wall, timing.trigger_wall)
                << " reset_to_trigger_ms=" << ms(reset_wall, timing.trigger_wall)
                << " reset_to_output_ms=" << ms(reset_wall, timing.output_wall)
                << " trigger_to_compute_ms=" << ms(timing.trigger_wall, timing.compute_wall)
                << " compute_to_output_ms=" << ms(timing.compute_wall, timing.output_wall)
                << " trigger_to_output_ms=" << ms(timing.trigger_wall, timing.output_wall);
        std::cout << summary.str() << '\n';
    }

    void finish_run() {
        cancel_control_events();
        phase = Phase::DONE;
        bool passed = true;

        if (sequence_mode) {
            if (compute_completions != jobs.size() || output_completions != jobs.size()) {
                throw std::logic_error("Lost job completion event");
            }

            std::cout << "[JOBS] PASS " << jobs.size() << " jobs\n";
        } else {
            save_output(single_job, output_file);
            passed = check_output(single_job);
        }

        if (sequence_mode) {
            for (size_t i = 0; i < jobs.size(); ++i) {
                print_job_timing("[JOB " + std::to_string(i) + "]", jobs[i].timing);
            }
        } else {
            print_job_timing("[TB]", single_job.timing);
        }
        time.get_engine()->quit(passed ? 0 : 1);
    }
};

extern "C" vp::Component *gv_new(vp::ComponentConf &conf) { return new MXCoreTestbench(conf); }
