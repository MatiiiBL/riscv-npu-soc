// Verilator harness for soc_top (docs/spec.md 7).
//
//   soc_sim [--max-cycles N] [--commit-log FILE] [--vcd FILE] [--stats] [--quiet]
//           [+verilator+...] program.elf
//
// Verilator runtime options (+verilator+rand+reset+2, +verilator+seed+N) go
// to the model. A build with SOC_SIM_RANDOM_INIT (make -C sim RANDRESET=1)
// starts every unreset flop and memory from random values, seed 1 unless
// +verilator+seed+N picks another, instead of zero.
//
// Normal builds use soc_top's SIM = 1 taps: UART_STATUS always reads ready
// and stdout comes from the UART_TX write strobe. A build with
// SOC_SIM_SERIAL_UART (make -C sim SERIAL_UART=1) uses the real UART
// instead (SIM = 0, a small UART_DIV): firmware waits on UART_STATUS, and
// stdout is decoded from the uart_txd line.
//
// Each loop iteration observes one clock cycle of the settled model and then
// clocks it. Within a cycle the retirement port (WB) is handled before the
// MMIO write strobes (MEM), because the WB instruction is the older of the
// two. A UART byte is held from its store's strobe in MEM until that store
// retires, and only then counts as written, so stdout always agrees with the
// commit log: a run that ends while the store is still in MEM (on the cycle
// budget, or right after the SIM_EXIT store retires) does not print it.
#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "Vsoc_top.h"
#include "elf_loader.h"
#include "verilated.h"
#include "verilated_syms.h"
#include "verilated_vcd_c.h"

namespace {

constexpr uint32_t IMEM_BASE = 0x00000000;
constexpr uint32_t IMEM_SIZE = 64 * 1024;
constexpr uint32_t DMEM_BASE = 0x10000000;
constexpr uint32_t DMEM_SIZE = 256 * 1024;

constexpr uint32_t INSN_ECALL = 0x00000073;
constexpr uint32_t INSN_EBREAK = 0x00100073;

constexpr uint32_t UART_TX = 0x20000000;

constexpr int EXIT_FAIL = 1;
constexpr int EXIT_HALT = 2;
constexpr int EXIT_ILLEGAL = 3;
constexpr int EXIT_TIMEOUT = 124;
constexpr int EXIT_USAGE = 125;

constexpr int RESET_CYCLES = 4;

struct Options {
    uint64_t max_cycles = 100000000;
    const char *commit_log = nullptr;
    const char *vcd = nullptr;
    bool stats = false;
    bool quiet = false;
    const char *elf = nullptr;
};

void print_usage(std::FILE *out) {
    std::fputs(
        "usage: soc_sim [options] program.elf\n"
        "\n"
        "Verilator model of the Pulse SoC.\n"
        "\n"
        "  --max-cycles N     stop with exit code 124 after N clock cycles (default 100000000)\n"
        "  --commit-log FILE  write one line per retired instruction to FILE\n"
        "  --vcd FILE         write a waveform of the whole run to FILE\n"
        "  --stats            print the performance counters on stderr\n"
        "  --quiet            do not print the summary line on stderr\n"
        "  +verilator+...     Verilator runtime option, e.g. +verilator+seed+N\n"
        "  -h, --help         show this help\n"
        "\n"
        "Exit code: 0 on SIM_EXIT = 0, else (value & 0xff) or 1 if that is 0;\n"
        "2 on ECALL/EBREAK, 3 on an illegal instruction, 124 on --max-cycles,\n"
        "125 on a usage, ELF or I/O error.\n",
        out);
}

// Decimal only, like the ISS: no sign, no 0x prefix, no trailing characters.
bool parse_uint(const char *text, uint64_t &value) {
    if (*text < '0' || *text > '9') {
        return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0') {
        return false;
    }
    value = v;
    return true;
}

// The same command line as the ISS (tools/iss/main.cpp, spec 7.1), plus
// --vcd. Returns 0 on success, otherwise the process exit code to use.
int parse_args(int argc, char **argv, Options &opt) {
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(stdout);
            std::exit(0);
        }
        if (arg == "--quiet") {
            opt.quiet = true;
            continue;
        }
        if (arg.rfind("+verilator+", 0) == 0) {
            continue;  // handled by VerilatedContext::commandArgs
        }
        if (arg == "--stats") {
            opt.stats = true;
            continue;
        }
        if (arg == "--max-cycles" || arg == "--commit-log" || arg == "--vcd") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "soc_sim: %s needs a value\n", arg.c_str());
                return EXIT_USAGE;
            }
            const char *value = argv[++i];
            if (arg == "--commit-log") {
                opt.commit_log = value;
            } else if (arg == "--vcd") {
                opt.vcd = value;
            } else if (!parse_uint(value, opt.max_cycles)) {
                std::fprintf(stderr, "soc_sim: bad value for %s: '%s'\n", arg.c_str(), value);
                return EXIT_USAGE;
            }
            continue;
        }
        if (arg.size() > 1 && arg[0] == '-') {
            std::fprintf(stderr, "soc_sim: unknown option '%s'\n", arg.c_str());
            print_usage(stderr);
            return EXIT_USAGE;
        }
        if (opt.elf != nullptr) {
            std::fprintf(stderr, "soc_sim: more than one program given\n");
            return EXIT_USAGE;
        }
        opt.elf = argv[i];
    }
    if (opt.elf == nullptr) {
        print_usage(stderr);
        return EXIT_USAGE;
    }
    return 0;
}

// Returns the 32-bit word array `var` of the instance `scope`, made visible by
// sim/sim.vlt; a model without it is a build error. Looking arrays up by
// name keeps the harness independent of how many DMEM banks the model was
// built with and of Verilator's internal member names.
uint32_t *find_words(const VerilatedContext &ctx, const std::string &scope, const char *var,
                     size_t words) {
    const VerilatedScope *s = ctx.scopeFind(scope.c_str());
    VerilatedVar *v = s != nullptr ? s->varFind(var) : nullptr;
    if (v == nullptr || v->totalSize() != words * sizeof(uint32_t)) {
        std::fprintf(stderr, "soc_sim: the model has no %zu-word array %s.%s\n", words,
                     scope.c_str(), var);
        std::exit(EXIT_USAGE);
    }
    return static_cast<uint32_t *>(v->datap());
}

// Copies the ELF image into the IMEM and DMEM arrays of the model; every
// word not covered by a segment is zero. DMEM word w lives in bank
// w mod banks at row w / banks (rtl/soc/soc_dmem.sv).
bool load_program(const VerilatedContext &ctx, const char *path) {
    std::vector<uint8_t> imem(IMEM_SIZE, 0);
    std::vector<uint8_t> dmem(DMEM_SIZE, 0);
    std::string error;
    if (!load_elf32(path, {{IMEM_BASE, &imem}, {DMEM_BASE, &dmem}}, error)) {
        std::fprintf(stderr, "soc_sim: %s\n", error.c_str());
        return false;
    }

    auto word = [](const std::vector<uint8_t> &m, size_t i) {
        return static_cast<uint32_t>(m[4 * i]) | (static_cast<uint32_t>(m[4 * i + 1]) << 8) |
               (static_cast<uint32_t>(m[4 * i + 2]) << 16) |
               (static_cast<uint32_t>(m[4 * i + 3]) << 24);
    };
    auto bank_scope = [](size_t b) {
        return "TOP.soc_top.u_dmem.g_bank[" + std::to_string(b) + "].u_ram";
    };
    size_t banks = 0;
    while (ctx.scopeFind(bank_scope(banks).c_str()) != nullptr) {
        banks++;
    }
    if (banks == 0 || (DMEM_SIZE / 4) % banks != 0) {
        std::fprintf(stderr, "soc_sim: cannot find the DMEM banks in the model\n");
        return false;
    }
    const size_t rows = DMEM_SIZE / 4 / banks;
    for (size_t b = 0; b < banks; b++) {
        uint32_t *bank = find_words(ctx, bank_scope(b), "mem", rows);
        for (size_t r = 0; r < rows; r++) {
            bank[r] = word(dmem, r * banks + b);
        }
    }

    uint32_t *imem_words = find_words(ctx, "TOP.soc_top.u_imem", "mem", IMEM_SIZE / 4);
    for (size_t i = 0; i < IMEM_SIZE / 4; i++) {
        imem_words[i] = word(imem, i);
    }

    // The ISS starts with every register at zero; do not leave that to the
    // simulator's choice of initial values for the (unreset) register file.
    uint32_t *regs = find_words(ctx, "TOP.soc_top.u_core.u_regfile", "regs", 32);
    std::fill(regs, regs + 32, 0);
    return true;
}

// Maps a SIM_EXIT value to the process exit code (spec 7.1).
int exit_code_for(uint32_t value) {
    if (value == 0) {
        return 0;
    }
    return (value & 0xff) != 0 ? static_cast<int>(value & 0xff) : EXIT_FAIL;
}

// True for a legal load: the LOAD opcode with funct3 LB, LH, LW, LBU or
// LHU. The retirement port's rvfi_mem_addr is the load's word address, but
// it is also 0 for an instruction without a memory access, so the opcode
// tells the two apart; the reserved funct3 values are illegal instructions,
// which have no memory access.
bool is_load(uint32_t insn) {
    const uint32_t funct3 = (insn >> 12) & 7;
    return (insn & 0x7f) == 0x03 && funct3 != 3 && funct3 != 6 && funct3 != 7;
}

struct PerfCounters {
    uint64_t cycles, instret;
    uint32_t load_use, ctrl, mispredict, div_stall;
};

#ifdef SOC_SIM_SERIAL_UART
constexpr uint32_t UART_STATUS = 0x20000004;

// Receives the 8N1 frames on uart_txd, sampling each bit in its middle, so
// that a serial build's stdout is what actually went over the line.
class UartRx {
public:
    explicit UartRx(unsigned clks_per_bit) : div_(clks_per_bit) {}

    // Called once per cycle with the line level. Returns true when a frame
    // ends, with its data bits in `byte`; a frame whose start bit does not
    // hold or whose stop bit is low counts as a framing error.
    bool sample(bool line, uint8_t &byte) {
        if (!busy_) {
            if (line) {
                return false;
            }
            busy_ = true;  // a start bit begins in this cycle
            t_ = 0;
        }
        const unsigned t = t_++;
        if (t % div_ != div_ / 2) {
            return false;
        }
        const unsigned bit = t / div_;
        if (bit == 0) {
            if (line) {
                busy_ = false;
                errors_++;
            }
        } else if (bit <= 8) {
            data_ = static_cast<uint8_t>((data_ >> 1) | (line ? 0x80 : 0));
        } else {
            busy_ = false;
            errors_ += line ? 0 : 1;
            byte = data_;
            return true;
        }
        return false;
    }

    unsigned errors() const { return errors_; }

private:
    unsigned div_;
    bool busy_ = false;
    unsigned t_ = 0;
    uint8_t data_ = 0;
    unsigned errors_ = 0;
};
#endif

}  // namespace

int main(int argc, char **argv) {
    Options opt;
    if (const int rc = parse_args(argc, argv, opt)) {
        return rc;
    }

    // Reset randomization must be set up before the model is constructed,
    // which is when Verilator gives every variable its initial value.
    auto ctx = std::make_unique<VerilatedContext>();
#ifdef SOC_SIM_RANDOM_INIT
    ctx->randReset(2);
    ctx->randSeed(1);
#endif
    ctx->commandArgs(argc, argv);
    auto top = std::make_unique<Vsoc_top>(ctx.get());
    if (!load_program(*ctx, opt.elf)) {
        return EXIT_USAGE;
    }

    FILE *log = nullptr;
    if (opt.commit_log != nullptr) {
        log = std::fopen(opt.commit_log, "w");
        if (log == nullptr) {
            std::fprintf(stderr, "soc_sim: cannot write %s: %s\n", opt.commit_log,
                         std::strerror(errno));
            return EXIT_USAGE;
        }
        std::setvbuf(log, nullptr, _IOFBF, 1 << 20);
    }
    std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16);

    std::unique_ptr<VerilatedVcdC> vcd;
    if (opt.vcd != nullptr) {
        ctx->traceEverOn(true);
        vcd = std::make_unique<VerilatedVcdC>();
        top->trace(vcd.get(), 99);
        vcd->open(opt.vcd);
        if (!vcd->isOpen()) {
            std::fprintf(stderr, "soc_sim: cannot write %s: %s\n", opt.vcd, std::strerror(errno));
            return EXIT_USAGE;
        }
    }
    // Waveform time in ps (the VCD timescale): a nominal 10 ns clock, so
    // cycle n of the run starts at n * 10 ns.
    constexpr uint64_t HALF_PERIOD_PS = 5000;
    uint64_t sim_time = 0;
    auto tick = [&]() {
        top->clk = 0;
        top->eval();
        if (vcd) vcd->dump(sim_time);
        sim_time += HALF_PERIOD_PS;
        top->clk = 1;
        top->eval();
        if (vcd) vcd->dump(sim_time);
        sim_time += HALF_PERIOD_PS;
    };

    top->clk = 1;
    top->rst_n = 0;
    top->eval();
    for (int i = 0; i < RESET_CYCLES; i++) {
        tick();
    }
    top->rst_n = 1;

    uint64_t cycle = 0;
    bool exit_pending = false;
    uint32_t exit_value = 0;
    uint32_t last_pc = 0;
    uint32_t last_insn = 0;
    int code = -1;
    uint32_t reported = 0;   // exit= field of the summary line

    // Bytes whose UART_TX strobe has fired in MEM but whose store has not
    // retired yet, oldest first. The strobe fires for a store to the UART_TX
    // word that writes byte lane 0 (spec 3: the MMIO window does not alias),
    // so the retiring store a byte belongs to is recognized by the same
    // condition, whatever the distance from MEM to WB.
    std::deque<uint8_t> uart_in_flight;

#ifdef SOC_SIM_SERIAL_UART
    // stdout carries the bytes decoded from the serial line. `written` holds
    // the bytes stored to UART_TX by retired stores, which is what the line
    // must carry; busy_polls counts UART_STATUS reads that saw the
    // transmitter busy, i.e. the firmware actually waited on backpressure.
    UartRx rx(SOC_SIM_UART_DIV);
    std::string written;
    size_t received = 0;
    uint64_t busy_polls = 0;
    auto receive = [&]() {
        uint8_t byte = 0;
        if (rx.sample(top->uart_txd != 0, byte)) {
            std::fputc(byte, stdout);
            received++;
        }
    };
#endif

    for (;;) {
        if (top->halted) {
            code = (last_insn == INSN_ECALL || last_insn == INSN_EBREAK) ? EXIT_HALT : EXIT_ILLEGAL;
            if (code == EXIT_HALT) {
                std::fprintf(stderr, "[rtl] halted by %s at pc 0x%08x\n",
                             last_insn == INSN_ECALL ? "ecall" : "ebreak", last_pc);
            } else {
                const char *why = last_pc - IMEM_BASE >= IMEM_SIZE ? " (fetch outside IMEM)"
                                  : (last_pc & 3) != 0             ? " (misaligned fetch)"
                                                                   : "";
                std::fprintf(stderr, "[rtl] illegal instruction 0x%08x at pc 0x%08x%s\n", last_insn,
                             last_pc, why);
            }
            reported = static_cast<uint32_t>(code);
            break;
        }
        if (cycle >= opt.max_cycles) {
            code = EXIT_TIMEOUT;
            reported = EXIT_TIMEOUT;
            std::fprintf(stderr, "[rtl] no exit after %" PRIu64 " cycles\n", cycle);
            break;
        }

        bool done = false;
        if (top->rvfi_valid) {
            last_pc = top->rvfi_pc;
            last_insn = top->rvfi_insn;
            if (log != nullptr) {
                std::fprintf(log, "%08x %08x %02u %08x", top->rvfi_pc, top->rvfi_insn,
                             static_cast<unsigned>(top->rvfi_rd), top->rvfi_rd_wdata);
                // Spec 7.2: loads and stores carry their word address; a
                // load has wmask 0 and wdata 0.
                if (top->rvfi_mem_wmask != 0) {
                    std::fprintf(log, " M %08x %x %08x", top->rvfi_mem_addr,
                                 static_cast<unsigned>(top->rvfi_mem_wmask), top->rvfi_mem_wdata);
                } else if (is_load(top->rvfi_insn)) {
                    std::fprintf(log, " M %08x 0 00000000", top->rvfi_mem_addr);
                }
                std::fputc('\n', log);
            }
            if (top->rvfi_mem_addr == UART_TX && (top->rvfi_mem_wmask & 1) != 0 &&
                !uart_in_flight.empty()) {
                const uint8_t byte = uart_in_flight.front();
                uart_in_flight.pop_front();
#ifdef SOC_SIM_SERIAL_UART
                written.push_back(static_cast<char>(byte));
#else
                std::fputc(byte, stdout);
#endif
            }
#ifdef SOC_SIM_SERIAL_UART
            if (top->rvfi_mem_addr == UART_STATUS && top->rvfi_mem_wmask == 0 &&
                top->rvfi_rd != 0 && (top->rvfi_rd_wdata & 1) == 0) {
                busy_polls++;
            }
#endif
            done = exit_pending;   // the SIM_EXIT store itself just retired
        }
        if (!done) {
            if (top->sim_uart_valid) {
                uart_in_flight.push_back(top->sim_uart_data);
            }
            if (top->sim_exit_valid) {
                exit_pending = true;
                exit_value = top->sim_exit_code;
            }
        }
#ifdef SOC_SIM_SERIAL_UART
        receive();
#endif

        tick();
        cycle++;
        if (done) {
            code = exit_code_for(exit_value);
            reported = exit_value;
            break;
        }
    }

    const PerfCounters perf{top->perf_cycles,     top->perf_instret,    top->perf_load_use,
                            top->perf_ctrl,       top->perf_mispredict, top->perf_div_stall};

#ifdef SOC_SIM_SERIAL_UART
    // The last frames are still on the line when the run ends. Keep clocking
    // until every byte written before the end has arrived; each frame takes
    // 10 bit times, and one extra bit time per byte is slack.
    if (received < written.size()) {
        uint64_t budget = (written.size() - received + 1) * 11ull * SOC_SIM_UART_DIV;
        while (received < written.size() && budget-- > 0) {
            tick();
            receive();
        }
    }
    // If the line did not carry exactly the written bytes, stdout is not what
    // the program wrote, so the run must not pass even if the program did.
    if (received != written.size() || rx.errors() != 0) {
        std::fprintf(stderr, "[rtl] UART: %zu bytes written to UART_TX, %zu received on the line, "
                     "%u framing errors\n", written.size(), received, rx.errors());
        if (code == 0) {
            code = EXIT_FAIL;
        }
    }
#endif

    // ferror() also reports a write that failed earlier in the run, when the
    // stream's buffer filled up.
    bool io_ok = std::fflush(stdout) == 0 && std::ferror(stdout) == 0;
    if (log != nullptr) {
        io_ok = std::ferror(log) == 0 && io_ok;
        io_ok = std::fclose(log) == 0 && io_ok;
    }
    if (vcd) {
        vcd->close();
    }
    top->final();
    if (!io_ok) {
        std::fprintf(stderr, "soc_sim: error writing stdout or the commit log\n");
        return EXIT_USAGE;
    }

    const uint64_t cycles = perf.cycles;
    const uint64_t instret = perf.instret;
    const double cpi = instret != 0 ? static_cast<double>(cycles) / static_cast<double>(instret) : 0.0;
    if (!opt.quiet) {
        std::fprintf(stderr, "[rtl] cycles=%" PRIu64 " instret=%" PRIu64 " cpi=%.3f exit=0x%08x\n",
                     cycles, instret, cpi, reported);
    }
    if (opt.stats) {
        std::fprintf(stderr, "[rtl] stats: cycles           %" PRIu64 "\n", cycles);
        std::fprintf(stderr, "[rtl] stats: instret          %" PRIu64 "  (cpi %.3f)\n", instret,
                     cpi);
        std::fprintf(stderr, "[rtl] stats: load-use stalls  %u\n", perf.load_use);
        std::fprintf(stderr, "[rtl] stats: branches+jumps   %u\n", perf.ctrl);
        std::fprintf(stderr, "[rtl] stats: mispredicts      %u  (%.1f%% of branches+jumps)\n",
                     perf.mispredict, perf.ctrl != 0 ? 100.0 * perf.mispredict / perf.ctrl : 0.0);
        std::fprintf(stderr, "[rtl] stats: divider stalls   %u cycles\n", perf.div_stall);
#ifdef SOC_SIM_SERIAL_UART
        std::fprintf(stderr, "[rtl] stats: UART busy polls  %" PRIu64 "\n", busy_polls);
#endif
    }
    return code;
}
