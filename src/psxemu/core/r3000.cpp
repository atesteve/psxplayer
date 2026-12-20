// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "r3000-impl.h"
#include "mmap-r3000bus.h"
#include "soft-r3000bus.h"
#include "psxemu/bios/bios.h"
#include "psxemu/dma/dma.h"
#include "psxemu/spu/spu.h"
#include "psxemu/timer/timer.h"
#include "psxemu/misc/misc_peripheral.h"
#include "util/util.h"
#include "events.h"

#include <fmt/format.h>
#include <boost/container/static_vector.hpp>

#include <cstdint>
#include <concepts>
#include <bit>
#include <utility>
#include <algorithm>
#include <stdckdint.h>
#include <bit>
#include <vector>
#include <meta>

using namespace std::literals;

static uint8_t const BIOS_IMG_ARR[] = {
#embed "openbios-nocache.bin"
};

std::span<uint8_t const> const BIOS_IMG = BIOS_IMG_ARR;

namespace {

// #define DEBUG_TRACE

#ifdef DEBUG_TRACE
constexpr bool TRACE_CPU = true;
#else
constexpr bool TRACE_CPU = false;
#endif

// clang-format off
struct reg_inst_t {
    uint32_t function : 6;
    uint32_t shift    : 5;
    uint32_t rd       : 5;
    uint32_t rt       : 5;
    uint32_t rs       : 5;
    uint32_t opcode   : 6;
};

struct imm_inst_t {
    uint32_t imm    : 16;
    uint32_t rt     : 5;
    uint32_t rs     : 5;
    uint32_t opcode : 6;
};

struct jump_inst_t {
    uint32_t target : 26;
    uint32_t opcode : 6;
};

// clang-format on

static_assert(sizeof(reg_inst_t) == sizeof(uint32_t));
static_assert(sizeof(imm_inst_t) == sizeof(uint32_t));
static_assert(sizeof(jump_inst_t) == sizeof(uint32_t));
static_assert(sizeof(sr_t) == sizeof(uint32_t));
static_assert(sizeof(cause_t) == sizeof(uint32_t));

uint32_t sign_extend_16(uint32_t x)
{
    return (int16_t)x;
}

consteval std::string_view inst_name(std::string_view fn_name)
{
    return fn_name.substr(fn_name.find_last_of('_') + 1);
}

template<typename Regs>
constexpr std::string_view get_reg_name(uint32_t n)
{
    static constexpr auto members = define_static_array(
        nonstatic_data_members_of(^^Regs, std::meta::access_context::current()));
    uint32_t i = 0;
    template for (constexpr auto member : members)
    {
        if (i == n) {
            return identifier_of(member);
        }
        i++;
    }
    return "unk";
}

void print_param(std::string_view name,
                 uint32_t value,
                 Core const& core,
                 auto const& cp0,
                 std::string_view i_name)
{
    if (name.starts_with('r')) {
        if ((i_name == "mfc0" || i_name == "mtc0") && name == "rd") {
            fmt::print("${}({:08x})", get_reg_name<CP0R>(value), cp0.reg.r[value]);
        } else {
            fmt::print("${}({:08x})", get_reg_name<GPR>(value), core.gpr.r[value]);
        }
    } else if (name == "shift") {
        fmt::print("{:#x}", value);
    } else if (name == "target") {
        fmt::print("{:#010x}", (core.pc & 0xfc000000u) | (value << 2));
    } else if (name == "imm") {
        if (i_name.starts_with('b')) {
            int32_t signed_offset = sign_extend_16(value);
            signed_offset <<= 2;
            auto const branch_target = core.pc + signed_offset;
            fmt::print("{:#010x}", branch_target);
        } else {
            fmt::print("{:#06x}", value);
        }
    }
}

#define print_trace()                                                                            \
    do {                                                                                         \
        if constexpr (!TRACE_CPU) {                                                              \
            break;                                                                               \
        }                                                                                        \
        static constexpr auto fn = std::meta::current_function();                                \
        static constexpr auto params = define_static_array(parameters_of(fn));                   \
        if (raw_inst == 0) {                                                                     \
            fmt::println("{:08x} {:08x}: nop", core.pc - 4, raw_inst);                           \
            break;                                                                               \
        }                                                                                        \
        static constexpr auto name = inst_name(identifier_of(fn));                               \
        if constexpr (identifier_of(fn).contains("bcond")) {                                     \
            fmt::print("{:08x} {:08x}: {}{:<2}", core.pc - 4, raw_inst, name, link ? "al" : ""); \
        } else {                                                                                 \
            fmt::print("{:08x} {:08x}: {:<6}", core.pc - 4, raw_inst, name);                     \
        }                                                                                        \
        bool print_comma = false;                                                                \
        template for (constexpr auto param : params)                                             \
        {                                                                                        \
            if constexpr (!has_identifier(param)) {                                              \
                continue;                                                                        \
            } else {                                                                             \
                if (print_comma) {                                                               \
                    fmt::print(", ");                                                            \
                }                                                                                \
                print_comma = true;                                                              \
                print_param(identifier_of(param), [:variable_of(param):], core, cp0, name);      \
            }                                                                                    \
        }                                                                                        \
        fmt::println("");                                                                        \
    } while (0)

} // namespace

template<R3000CoreConfig c>
struct R3000Core<c>::Private {
    explicit Private(R3000Core<c>* parent)
        : parent{parent}
    {
        if constexpr (c.load_delay) {
            load_slot.enabled = 0;
        }
    }

    struct HWAlignmentCheck {
        static void enable()
        {
            if constexpr (c.alignment_check == AlignmentCheck::HARDWARE) {
                asm volatile(
                    "subq $128, %%rsp\n"
                    "pushf\n"
                    "orl $0x40000, (%%rsp)\n"
                    "popf\n"
                    "addq $128, %%rsp\n"
                    :);
            }
        }

        static void disable()
        {
            if constexpr (c.alignment_check == AlignmentCheck::HARDWARE) {
                asm volatile(
                    "subq $128, %%rsp\n"
                    "pushf\n"
                    "andl $~0x40000, (%%rsp)\n"
                    "popf\n"
                    "addq $128, %%rsp\n"
                    :);
            }
        }
    };

    void run(bool letLongjmpThrough, bool run_until_idle = false);
    bool run_instruction(bool return_on_idle = false);
    void run_exception(ExceptionCode code);
    void handle_longjmp(auto&& fn, auto&& handle_longjmp_fn);

    void set_branch_target(r3000_ptr_t target, bool link, bool unconditional);

    uint64_t run_r_inst(uint32_t function, uint32_t rd, uint32_t rs, uint32_t rt, uint32_t shift);
    uint64_t run_bcond_inst(uint32_t function, uint32_t rs, uint32_t offset);
    uint64_t run_cop0_inst(uint32_t function, uint32_t rd, uint32_t rt);
    uint64_t run_ij_inst(uint32_t opcode, uint32_t rs, uint32_t rt, uint32_t imm, uint32_t target);
    void run_branch(uint32_t offset, bool unconditional);

    uint64_t run_r_sll(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift);
    uint64_t run_r_srl(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift);
    uint64_t run_r_sra(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift);
    uint64_t run_r_sllv(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_srlv(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_srav(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_jr(uint32_t, uint32_t rs, uint32_t, uint32_t);
    uint64_t run_r_jalr(uint32_t rd, uint32_t rs, uint32_t, uint32_t);
    uint64_t run_r_syscall(uint32_t, uint32_t, uint32_t, uint32_t);
    uint64_t run_r_break(uint32_t, uint32_t, uint32_t, uint32_t);
    uint64_t run_r_mfhi(uint32_t rd, uint32_t, uint32_t, uint32_t);
    uint64_t run_r_mthi(uint32_t, uint32_t rs, uint32_t, uint32_t);
    uint64_t run_r_mflo(uint32_t rd, uint32_t, uint32_t, uint32_t);
    uint64_t run_r_mtlo(uint32_t, uint32_t rs, uint32_t, uint32_t);
    uint64_t run_r_mult(uint32_t, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_multu(uint32_t, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_div(uint32_t, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_divu(uint32_t, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_add(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_addu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_sub(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_subu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_and(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_or(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_xor(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_nor(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_slt(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_sltu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t);
    uint64_t run_r_unk(uint32_t, uint32_t, uint32_t, uint32_t);

    uint64_t run_bcond_bltz(uint32_t rs, uint32_t offset, bool link);
    uint64_t run_bcond_bgez(uint32_t rs, uint32_t offset, bool link);

    uint64_t run_cop0_mfc0(uint32_t rd, uint32_t rt);
    uint64_t run_cop0_cfc0(uint32_t, uint32_t);
    uint64_t run_cop0_mtc0(uint32_t rd, uint32_t rt);
    uint64_t run_cop0_ctc0(uint32_t, uint32_t);
    uint64_t run_cop0_rfe();

    uint64_t run_ij_j(uint32_t, uint32_t, uint32_t, uint32_t target);
    uint64_t run_ij_jal(uint32_t, uint32_t, uint32_t, uint32_t target);
    uint64_t run_ij_beq(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_bne(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_blez(uint32_t rs, uint32_t, uint32_t imm, uint32_t);
    uint64_t run_ij_bgtz(uint32_t rs, uint32_t, uint32_t imm, uint32_t);
    uint64_t run_ij_addi(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_addiu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_slti(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_sltiu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_andi(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_ori(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_xori(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lui(uint32_t, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lb(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lh(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lw(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lbu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lhu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lwl(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_lwr(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_sb(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_sh(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_sw(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_swl(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_swr(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t);
    uint64_t run_ij_bios(uint32_t, uint32_t, uint32_t imm, uint32_t);
    uint64_t run_ij_unk(uint32_t, uint32_t, uint32_t, uint32_t);

    size_t render_audio(std::span<int16_t> output,
                        size_t n_samples,
                        std::chrono::milliseconds max_runtime);
    void fast_forward(std::chrono::microseconds pos, std::chrono::milliseconds max_runtime);

    template<std::integral Int>
    void check_alignment(r3000_ptr_t addr, AccessType rw) const
    {
        if constexpr (c.alignment_check == AlignmentCheck::SOFTWARE) {
            static constexpr r3000_ptr_t mask = (1 << sizeof(Int)) - 1;
            if (addr & mask) {
                throw AddressException{addr, rw, int_width<Int>};
            }
        }
        // Do nothing otherwise.
    }

    template<std::integral Int>
    Int read_mem(r3000_ptr_t addr)
    {
        check_alignment<Int>(addr, AccessType::READ);
        return bus.template read_mem<Int>(addr);
    }

    template<std::integral Int>
    void write_mem(r3000_ptr_t addr, Int value)
    {
        check_alignment<Int>(addr, AccessType::WRITE);
        bus.template write_mem<Int>(addr, value);
    }

    struct load_delay_slot {
        uint32_t rt;
        uint32_t value;
        int enabled = 2;
    };

    struct branch_delay_slot {
        int count = 0;
        r3000_ptr_t target{};
        bool link{};
        bool unconditional{};
    };

    void load_slot_tick()
    {
        if constexpr (c.load_delay) {
            if (!load_slot.enabled) {
                return;
            }
            load_slot.enabled--;
            if (!load_slot.enabled) {
                core.gpr.r[load_slot.rt] = load_slot.value;
            }
        }
    }

    void load_slot_flush()
    {
        if constexpr (c.load_delay) {
            if (!load_slot.enabled) {
                return;
            }
            load_slot.enabled = 0;
            core.gpr.r[load_slot.rt] = load_slot.value;
        }
    }

    bool branch_slot_tick()
    {
        if (branch_slot.count == 0) {
            return false;
        }
        branch_slot.count--;
        bool idle_jump = false;
        if (branch_slot.count == 0) {
            // An idle jump is an unconditional jump to itself.
            idle_jump = branch_slot.unconditional && branch_slot.target == core.pc - 8;
            core.pc = branch_slot.target;
            if (branch_slot.link && jal_hook) {
                jal_hook(parent);
            }
        }
        return idle_jump;
    }

    void load(uint32_t rt, uint32_t value)
    {
        if constexpr (c.load_delay) {
            if (load_slot.enabled) {
                core.gpr.r[load_slot.rt] = load_slot.value;
            }
            load_slot = {rt, value};
        } else {
            core.gpr.r[rt] = value;
        }
    }

    struct CP0 {
        union {
            std::array<uint32_t, 32> r{};
            CP0R n;
        } reg{};
        uint32_t istat{};
        uint32_t imask{};
    };

    using Bus =
        std::conditional_t<c.fault_check == FaultCheck::HARDWARE, MMAPR3000Bus, SoftR3000Bus>;
    using Bios = std::conditional_t<c.bios_mode == BiosMode::HLE, HLEBios, LLEBios>;
    using DelaySlot = std::conditional_t<c.load_delay, load_delay_slot, std::monostate>;

    Core core;
    CP0 cp0;
    [[no_unique_address]] DelaySlot load_slot;
    branch_delay_slot branch_slot;
    Bus bus;
    [[no_unique_address]] Bios bios;
    DMA dma;
    SPU spu;
    TimerHandler timers;
    Timing timing;
    Misc misc;
    R3000Core<c>* parent;
    bool return_from_callback_flag = false;
    Control control{};
    std::move_only_function<void(R3000*)> jal_hook;
    std::move_only_function<void(R3000*, uint32_t, uint32_t, uint32_t)> sw_hook;
    uint32_t raw_inst{};
};

template<R3000CoreConfig c>
void R3000Core<c>::Private::set_branch_target(r3000_ptr_t target, bool link, bool unconditional)
{
    if (branch_slot.count > 0) {
        return;
    }
    branch_slot.count = 2;
    branch_slot.target = target;
    branch_slot.link = link;
    branch_slot.unconditional = unconditional;
}

template<R3000CoreConfig c>
bool R3000Core<c>::Private::run_instruction(bool return_on_idle)
{
    // After execution of the instruction, set R0 back to 0 in case it was written.
    ScopeGuard reset_r0{[&] { core.gpr.n.r0 = 0; }};

    // Check load and branch delay slots.
    load_slot_tick();
    if (branch_slot_tick()) {
        // Idle jump. Fast forward.
        if (return_on_idle) {
            return true;
        }
        timing.fast_forward();
    }

    if (auto const sr = cp0.reg.n.Status.fields;
        (cp0.imask & cp0.istat) && sr.IEc && (sr.IntMask & 4)) {
        run_exception(ExceptionCode::Interrupt);
        return false;
    }

    raw_inst = read_mem<r3000_ptr_t>(core.pc);
    auto const opcode = raw_inst >> 26;

    // Advance PC.
    core.pc += sizeof(uint32_t);

    uint64_t const cycles = [&] {
        if (opcode == 0) {
            auto const [function, shift, rd, rt, rs, _] = std::bit_cast<reg_inst_t>(raw_inst);
            return run_r_inst(function, rd, rs, rt, shift);
        } else if (opcode == 1) {
            auto const [offset, function, rs, _] = std::bit_cast<imm_inst_t>(raw_inst);
            return run_bcond_inst(function, rs, offset);
        } else if (opcode == 16) {
            auto const [_, _, rd, rt, function, _] = std::bit_cast<reg_inst_t>(raw_inst);
            return run_cop0_inst(function, rd, rt);
        } else {
            auto const [imm, rt, rs, _] = std::bit_cast<imm_inst_t>(raw_inst);
            auto const [target, _] = std::bit_cast<jump_inst_t>(raw_inst);
            return run_ij_inst(opcode, rs, rt, imm, target);
        }
    }();

    timing.advance_clock(cycles);
    timing.run_events();

    return false;
}

template<R3000CoreConfig c>
void R3000Core<c>::Private::run_exception(ExceptionCode code)
{
    load_slot_flush();
    ScopeGuard enable_check{[] { HWAlignmentCheck::enable(); }};
    if constexpr (c.bios_mode == BiosMode::HLE) {
        HWAlignmentCheck::disable();
    } else {
        enable_check.dismiss();
    }

    auto& sr = cp0.reg.n.Status.fields;
    sr.IEo = sr.IEp;
    sr.KUo = sr.KUp;
    sr.IEp = sr.IEc;
    sr.KUp = sr.KUc;
    sr.IEc = 0;
    sr.KUc = 1;

    cause_t cause{
        .ExcCode = code,
        .IP = code == ExceptionCode::Interrupt ? 4u : 0u,
    };

    if (code == ExceptionCode::Syscall || code == ExceptionCode::Break) {
        cp0.reg.n.EPC = core.pc - 4;
    } else {
        cp0.reg.n.EPC = core.pc;
    }

    if (branch_slot.count > 0) {
        branch_slot.count = 0;
        cp0.reg.n.EPC -= sizeof(uint32_t);
        cause.BD = 1;
    }

    cp0.reg.n.Cause.fields = cause;

    if constexpr (c.bios_mode == BiosMode::HLE) {
        handle_longjmp([&] { bios.exception_handler(*parent); }, [](auto const&) {});
    } else {
        core.pc = 0x80000080;
    }
}

template<R3000CoreConfig c>
void R3000Core<c>::Private::handle_longjmp(auto&& fn, auto&& handle_longjmp_fn)
{
    try {
        fn();
    } catch (LongjmpException const& e) {
        handle_longjmp_fn(e);
    }
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_inst(uint32_t function,
                                           uint32_t rd,
                                           uint32_t rs,
                                           uint32_t rt,
                                           uint32_t shift)
{
    try {
        // clang-format off
        switch (function) {
            case 0x00: return run_r_sll    (rd, rs, rt, shift);
            case 0x01: return run_r_unk    (rd, rs, rt, shift);
            case 0x02: return run_r_srl    (rd, rs, rt, shift);
            case 0x03: return run_r_sra    (rd, rs, rt, shift);
            case 0x04: return run_r_sllv   (rd, rs, rt, shift);
            case 0x05: return run_r_unk    (rd, rs, rt, shift);
            case 0x06: return run_r_srlv   (rd, rs, rt, shift);
            case 0x07: return run_r_srav   (rd, rs, rt, shift);
            case 0x08: return run_r_jr     (rd, rs, rt, shift);
            case 0x09: return run_r_jalr   (rd, rs, rt, shift);
            case 0x0a: return run_r_unk    (rd, rs, rt, shift);
            case 0x0b: return run_r_unk    (rd, rs, rt, shift);
            case 0x0c: return run_r_syscall(rd, rs, rt, shift);
            case 0x0d: return run_r_break  (rd, rs, rt, shift);
            case 0x0e: return run_r_unk    (rd, rs, rt, shift);
            case 0x0f: return run_r_unk    (rd, rs, rt, shift);
            case 0x10: return run_r_mfhi   (rd, rs, rt, shift);
            case 0x11: return run_r_mthi   (rd, rs, rt, shift);
            case 0x12: return run_r_mflo   (rd, rs, rt, shift);
            case 0x13: return run_r_mtlo   (rd, rs, rt, shift);
            case 0x14: return run_r_unk    (rd, rs, rt, shift);
            case 0x15: return run_r_unk    (rd, rs, rt, shift);
            case 0x16: return run_r_unk    (rd, rs, rt, shift);
            case 0x17: return run_r_unk    (rd, rs, rt, shift);
            case 0x18: return run_r_mult   (rd, rs, rt, shift);
            case 0x19: return run_r_multu  (rd, rs, rt, shift);
            case 0x1a: return run_r_div    (rd, rs, rt, shift);
            case 0x1b: return run_r_divu   (rd, rs, rt, shift);
            case 0x1c: return run_r_unk    (rd, rs, rt, shift);
            case 0x1d: return run_r_unk    (rd, rs, rt, shift);
            case 0x1e: return run_r_unk    (rd, rs, rt, shift);
            case 0x1f: return run_r_unk    (rd, rs, rt, shift);
            case 0x20: return run_r_add    (rd, rs, rt, shift);
            case 0x21: return run_r_addu   (rd, rs, rt, shift);
            case 0x22: return run_r_sub    (rd, rs, rt, shift);
            case 0x23: return run_r_subu   (rd, rs, rt, shift);
            case 0x24: return run_r_and    (rd, rs, rt, shift);
            case 0x25: return run_r_or     (rd, rs, rt, shift);
            case 0x26: return run_r_xor    (rd, rs, rt, shift);
            case 0x27: return run_r_nor    (rd, rs, rt, shift);
            case 0x28: return run_r_unk    (rd, rs, rt, shift);
            case 0x29: return run_r_unk    (rd, rs, rt, shift);
            case 0x2a: return run_r_slt    (rd, rs, rt, shift);
            case 0x2b: return run_r_sltu   (rd, rs, rt, shift);
            case 0x2c: return run_r_unk    (rd, rs, rt, shift);
            case 0x2d: return run_r_unk    (rd, rs, rt, shift);
            case 0x2e: return run_r_unk    (rd, rs, rt, shift);
            case 0x2f: return run_r_unk    (rd, rs, rt, shift);
            case 0x30: return run_r_unk    (rd, rs, rt, shift);
            case 0x31: return run_r_unk    (rd, rs, rt, shift);
            case 0x32: return run_r_unk    (rd, rs, rt, shift);
            case 0x33: return run_r_unk    (rd, rs, rt, shift);
            case 0x34: return run_r_unk    (rd, rs, rt, shift);
            case 0x35: return run_r_unk    (rd, rs, rt, shift);
            case 0x36: return run_r_unk    (rd, rs, rt, shift);
            case 0x37: return run_r_unk    (rd, rs, rt, shift);
            case 0x38: return run_r_unk    (rd, rs, rt, shift);
            case 0x39: return run_r_unk    (rd, rs, rt, shift);
            case 0x3a: return run_r_unk    (rd, rs, rt, shift);
            case 0x3b: return run_r_unk    (rd, rs, rt, shift);
            case 0x3c: return run_r_unk    (rd, rs, rt, shift);
            case 0x3d: return run_r_unk    (rd, rs, rt, shift);
            case 0x3e: return run_r_unk    (rd, rs, rt, shift);
            case 0x3f: return run_r_unk    (rd, rs, rt, shift);
            // `function` is 6 bit wide, so it's impossible to receive anything higher than 0x3f (63).
            default: std::unreachable();
        }
        // clang-format on
    } catch (InstructionException& ex) {
        ex.func_code = function;
        fflush(stdout);
        throw;
    }
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_bcond_inst(uint32_t function, uint32_t rs, uint32_t offset)
{
    bool const link = function & 0x10;
    // clang-format off
    switch (function & 0xf) {
        case 0: return run_bcond_bltz(rs, offset, link);
        case 1: return run_bcond_bgez(rs, offset, link);
        default: throw InstructionException{1, uint16_t(function)};
    }
    // clang-format on
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_inst(uint32_t function, uint32_t rd, uint32_t rt)
{
    // clang-format off
    switch (function) {
        case 0:  return run_cop0_mfc0(rd, rt);
        case 2:  return run_cop0_cfc0(rd, rt);
        case 4:  return run_cop0_mtc0(rd, rt);
        case 6:  return run_cop0_ctc0(rd, rt);
        case 16: return run_cop0_rfe();
        default: throw InstructionException{16, uint16_t(function)};
    }
    // clang-format on
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_inst(uint32_t opcode,
                                            uint32_t rs,
                                            uint32_t rt,
                                            uint32_t imm,
                                            uint32_t target)
{
    try {
        // clang-format off
        switch (opcode) {
            case 0x00: return run_ij_unk  (rs, rt, imm, target);
            case 0x01: return run_ij_unk  (rs, rt, imm, target);
            case 0x02: return run_ij_j    (rs, rt, imm, target);
            case 0x03: return run_ij_jal  (rs, rt, imm, target);
            case 0x04: return run_ij_beq  (rs, rt, imm, target);
            case 0x05: return run_ij_bne  (rs, rt, imm, target);
            case 0x06: return run_ij_blez (rs, rt, imm, target);
            case 0x07: return run_ij_bgtz (rs, rt, imm, target);
            case 0x08: return run_ij_addi (rs, rt, imm, target);
            case 0x09: return run_ij_addiu(rs, rt, imm, target);
            case 0x0a: return run_ij_slti (rs, rt, imm, target);
            case 0x0b: return run_ij_sltiu(rs, rt, imm, target);
            case 0x0c: return run_ij_andi (rs, rt, imm, target);
            case 0x0d: return run_ij_ori  (rs, rt, imm, target);
            case 0x0e: return run_ij_xori (rs, rt, imm, target);
            case 0x0f: return run_ij_lui  (rs, rt, imm, target);
            case 0x10: return run_ij_unk  (rs, rt, imm, target);
            case 0x11: return run_ij_unk  (rs, rt, imm, target);
            case 0x12: return run_ij_unk  (rs, rt, imm, target);
            case 0x13: return run_ij_unk  (rs, rt, imm, target);
            case 0x14: return run_ij_unk  (rs, rt, imm, target);
            case 0x15: return run_ij_unk  (rs, rt, imm, target);
            case 0x16: return run_ij_unk  (rs, rt, imm, target);
            case 0x17: return run_ij_unk  (rs, rt, imm, target);
            case 0x18: return run_ij_unk  (rs, rt, imm, target);
            case 0x19: return run_ij_unk  (rs, rt, imm, target);
            case 0x1a: return run_ij_unk  (rs, rt, imm, target);
            case 0x1b: return run_ij_unk  (rs, rt, imm, target);
            case 0x1c: return run_ij_unk  (rs, rt, imm, target);
            case 0x1d: return run_ij_unk  (rs, rt, imm, target);
            case 0x1e: return run_ij_unk  (rs, rt, imm, target);
            case 0x1f: return run_ij_unk  (rs, rt, imm, target);
            case 0x20: return run_ij_lb   (rs, rt, imm, target);
            case 0x21: return run_ij_lh   (rs, rt, imm, target);
            case 0x22: return run_ij_lwl  (rs, rt, imm, target);
            case 0x23: return run_ij_lw   (rs, rt, imm, target);
            case 0x24: return run_ij_lbu  (rs, rt, imm, target);
            case 0x25: return run_ij_lhu  (rs, rt, imm, target);
            case 0x26: return run_ij_lwr  (rs, rt, imm, target);
            case 0x27: return run_ij_unk  (rs, rt, imm, target);
            case 0x28: return run_ij_sb   (rs, rt, imm, target);
            case 0x29: return run_ij_sh   (rs, rt, imm, target);
            case 0x2a: return run_ij_swl  (rs, rt, imm, target);
            case 0x2b: return run_ij_sw   (rs, rt, imm, target);
            case 0x2c: return run_ij_unk  (rs, rt, imm, target);
            case 0x2d: return run_ij_unk  (rs, rt, imm, target);
            case 0x2e: return run_ij_swr  (rs, rt, imm, target);
            case 0x2f: return run_ij_unk  (rs, rt, imm, target);
            case 0x30: return run_ij_unk  (rs, rt, imm, target);
            case 0x31: return run_ij_unk  (rs, rt, imm, target);
            case 0x32: return run_ij_unk  (rs, rt, imm, target);
            case 0x33: return run_ij_unk  (rs, rt, imm, target);
            case 0x34: return run_ij_unk  (rs, rt, imm, target);
            case 0x35: return run_ij_unk  (rs, rt, imm, target);
            case 0x36: return run_ij_unk  (rs, rt, imm, target);
            case 0x37: return run_ij_unk  (rs, rt, imm, target);
            case 0x38: return run_ij_unk  (rs, rt, imm, target);
            case 0x39: return run_ij_unk  (rs, rt, imm, target);
            case 0x3a: return run_ij_unk  (rs, rt, imm, target);
            case 0x3b: return run_ij_unk  (rs, rt, imm, target);
            case 0x3c: return run_ij_unk  (rs, rt, imm, target);
            case 0x3d: return run_ij_unk  (rs, rt, imm, target);
            case 0x3e: return run_ij_unk  (rs, rt, imm, target);
            case 0x3f: return run_ij_bios (rs, rt, imm, target);
            // `opcode` is 6 bit wide, so it's impossible to receive anything higher than 0x3f (63).
            default: std::unreachable();
        };
        // clang-format on
    } catch (InstructionException& e) {
        e.opcode = opcode;
        fflush(stdout);
        throw;
    }
}

template<R3000CoreConfig c>
void R3000Core<c>::Private::run_branch(uint32_t offset, bool unconditional)
{
    int32_t signed_offset = sign_extend_16(offset);
    signed_offset <<= 2;
    set_branch_target(core.pc + signed_offset, false, unconditional);
}


template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_sll(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rt] << shift;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_srl(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rt] >> shift;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_sra(uint32_t rd, uint32_t, uint32_t rt, uint32_t shift)
{
    print_trace();
    int32_t const signed_rt = core.gpr.r[rt];
    core.gpr.r[rd] = signed_rt >> shift;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_sllv(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rt] << (core.gpr.r[rs] & 0x1f);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_srlv(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rt] >> (core.gpr.r[rs] & 0x1f);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_srav(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rt = core.gpr.r[rt];
    core.gpr.r[rd] = signed_rt >> (core.gpr.r[rs] & 0x1f);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_jr(uint32_t, uint32_t rs, uint32_t, uint32_t)
{
    print_trace();
    set_branch_target(core.gpr.r[rs], false, true);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_jalr(uint32_t rd, uint32_t rs, uint32_t, uint32_t)
{
    // TODO: this instruction traps immediately when core.gpr.r[rs] is an invalid address, and not
    // after the delay slot is executed like other branch instructions.
    print_trace();
    core.gpr.r[rd] = core.pc + sizeof(uint32_t);
    set_branch_target(core.gpr.r[rs], true, true);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_syscall(uint32_t, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    run_exception(ExceptionCode::Syscall);
    return c.bios_mode == BiosMode::HLE ? 100 : 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_break(uint32_t, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    // run_exception(ExceptionCode::Break);
    // return c.bios_mode == BiosMode::HLE ? 100 : 1;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_mfhi(uint32_t rd, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.hi;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_mthi(uint32_t, uint32_t rs, uint32_t, uint32_t)
{
    print_trace();
    core.hi = core.gpr.r[rs];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_mflo(uint32_t rd, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.lo;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_mtlo(uint32_t, uint32_t rs, uint32_t, uint32_t)
{
    print_trace();
    core.lo = core.gpr.r[rs];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_mult(uint32_t, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_rt = core.gpr.r[rt];
    uint64_t const result = (int64_t)signed_rs * signed_rt;
    core.lo = result;
    core.hi = result >> 32;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_multu(uint32_t, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    uint64_t const result = (uint64_t)core.gpr.r[rs] * core.gpr.r[rt];
    core.lo = result;
    core.hi = result >> 32;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_div(uint32_t, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_rt = core.gpr.r[rt];
    if (signed_rt == 0) {
        core.lo = signed_rs > 0 ? -1 : 1;
        core.hi = signed_rs;
    } else if (signed_rs == std::numeric_limits<int32_t>::min() && signed_rt == -1) {
        core.lo = std::numeric_limits<int32_t>::min();
        core.hi = 0;
    } else {
        core.lo = signed_rs / signed_rt;
        core.hi = signed_rs % signed_rt;
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_divu(uint32_t, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    if (core.gpr.r[rt] == 0) {
        core.lo = 0xffffffff;
        core.hi = core.gpr.r[rs];
    } else {
        core.lo = core.gpr.r[rs] / core.gpr.r[rt];
        core.hi = core.gpr.r[rs] % core.gpr.r[rt];
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_add(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_rt = core.gpr.r[rt];
    int32_t result;
    auto const overflow = ckd_add(&result, signed_rs, signed_rt);
    if (overflow) {
        HWAlignmentCheck::disable();
        throw OverflowException{};
    }
    core.gpr.r[rd] = result;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_addu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] + core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_sub(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_rt = core.gpr.r[rt];
    int32_t result;
    auto const overflow = ckd_sub(&result, signed_rs, signed_rt);
    if (overflow) {
        HWAlignmentCheck::disable();
        throw OverflowException{};
    }
    core.gpr.r[rd] = result;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_subu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] - core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_and(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] & core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_or(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] | core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_xor(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] ^ core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_nor(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = ~(core.gpr.r[rs] | core.gpr.r[rt]);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_slt(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_rt = core.gpr.r[rt];
    core.gpr.r[rd] = signed_rs < signed_rt;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_sltu(uint32_t rd, uint32_t rs, uint32_t rt, uint32_t)
{
    print_trace();
    core.gpr.r[rd] = core.gpr.r[rs] < core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_r_unk(uint32_t, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    throw InstructionException{};
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_bcond_bltz(uint32_t rs, uint32_t offset, bool link)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    if (signed_rs < 0) {
        run_branch(offset, false);
    }
    if (link) {
        core.gpr.n.ra = core.pc + sizeof(uint32_t);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_bcond_bgez(uint32_t rs, uint32_t offset, bool link)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    if (signed_rs >= 0) {
        run_branch(offset, rs == 0);
    }
    if (link) {
        core.gpr.n.ra = core.pc + sizeof(uint32_t);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_mfc0(uint32_t rd, uint32_t rt)
{
    print_trace();
    load(rt, cp0.reg.r[rd]);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_cfc0(uint32_t, uint32_t)
{
    print_trace();
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_mtc0(uint32_t rd, uint32_t rt)
{
    print_trace();
    cp0.reg.r[rd] = core.gpr.r[rt];
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_ctc0(uint32_t, uint32_t)
{
    print_trace();
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_cop0_rfe()
{
    print_trace();
    auto& sr = cp0.reg.n.Status.fields;
    sr.IEc = sr.IEp;
    sr.KUc = sr.KUp;
    sr.IEp = sr.IEo;
    sr.KUp = sr.KUo;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_j(uint32_t, uint32_t, uint32_t, uint32_t target)
{
    print_trace();
    auto const target_addr = (core.pc & 0xfc000000u) | (target << 2);
    set_branch_target(target_addr, false, true);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_jal(uint32_t, uint32_t, uint32_t, uint32_t target)
{
    print_trace();
    core.gpr.n.ra = core.pc + sizeof(uint32_t);
    auto const target_addr = (core.pc & 0xfc000000u) | (target << 2);
    set_branch_target(target_addr, true, true);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_beq(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    if (core.gpr.r[rs] == core.gpr.r[rt]) {
        run_branch(imm, rs == rt);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_bne(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    if (core.gpr.r[rs] != core.gpr.r[rt]) {
        run_branch(imm, false);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_blez(uint32_t rs, uint32_t, uint32_t imm, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    if (signed_rs <= 0) {
        run_branch(imm, rs == 0);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_bgtz(uint32_t rs, uint32_t, uint32_t imm, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    if (signed_rs > 0) {
        run_branch(imm, false);
    }
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_addi(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_imm = sign_extend_16(imm);
    int32_t result;
    auto const overflow = ckd_add(&result, signed_rs, signed_imm);
    if (overflow) {
        HWAlignmentCheck::disable();
        throw OverflowException{};
    }
    core.gpr.r[rt] = result;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_addiu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = core.gpr.r[rs] + sign_extend_16(imm);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_slti(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    int32_t const signed_rs = core.gpr.r[rs];
    int32_t const signed_imm = sign_extend_16(imm);
    core.gpr.r[rt] = signed_rs < signed_imm;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_sltiu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = core.gpr.r[rs] < sign_extend_16(imm);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_andi(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = core.gpr.r[rs] & imm;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_ori(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = core.gpr.r[rs] | imm;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_xori(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = core.gpr.r[rs] ^ imm;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lui(uint32_t, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    core.gpr.r[rt] = imm << 16;
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lb(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    load(rt, (int8_t)read_mem<uint8_t>(core.gpr.r[rs] + sign_extend_16(imm)));
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lh(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    load(rt, (int16_t)read_mem<uint16_t>(core.gpr.r[rs] + sign_extend_16(imm)));
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lw(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    load(rt, read_mem<uint32_t>(core.gpr.r[rs] + sign_extend_16(imm)));
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lbu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    load(rt, read_mem<uint8_t>(core.gpr.r[rs] + sign_extend_16(imm)));
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lhu(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    load(rt, read_mem<uint16_t>(core.gpr.r[rs] + sign_extend_16(imm)));
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lwl(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    uint32_t prev_value;
    if constexpr (c.load_delay) {
        prev_value = load_slot.enabled && load_slot.rt == rt ? load_slot.value : core.gpr.r[rt];
    } else {
        prev_value = core.gpr.r[rt];
    }
    auto const addr = core.gpr.r[rs] + sign_extend_16(imm);
    auto const misalignment = addr & 0x3;
    auto const aligned_addr = addr & ~0x3;
    auto const word = read_mem<uint32_t>(aligned_addr);
    auto const mask = 0x00ffffffu >> (misalignment * 8);
    auto const result = (prev_value & mask) | (word << ((3 - misalignment) * 8));
    load(rt, result);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_lwr(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    uint32_t prev_value;
    if constexpr (c.load_delay) {
        prev_value = load_slot.enabled && load_slot.rt == rt ? load_slot.value : core.gpr.r[rt];
    } else {
        prev_value = core.gpr.r[rt];
    }
    auto const addr = core.gpr.r[rs] + sign_extend_16(imm);
    auto const misalignment = addr & 0x3;
    auto const aligned_addr = addr & ~0x3;
    auto const word = read_mem<uint32_t>(aligned_addr);
    auto const mask = 0xffffff00u << ((3 - misalignment) * 8);
    auto const result = (prev_value & mask) | (word >> (misalignment * 8));
    load(rt, result);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_sb(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    uint32_t const addr = core.gpr.r[rs] + sign_extend_16(imm);
    uint8_t const data = core.gpr.r[rt];
    if (sw_hook) {
        sw_hook(parent, 1, addr, data);
    }
    write_mem<uint8_t>(addr, data);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_sh(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    uint32_t const addr = core.gpr.r[rs] + sign_extend_16(imm);
    uint16_t const data = core.gpr.r[rt];
    if (sw_hook) {
        sw_hook(parent, 2, addr, data);
    }
    write_mem<uint16_t>(addr, data);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_sw(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    uint32_t const addr = core.gpr.r[rs] + sign_extend_16(imm);
    uint32_t const data = core.gpr.r[rt];
    if (sw_hook) {
        sw_hook(parent, 4, addr, data);
    }
    write_mem<uint32_t>(addr, data);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_swl(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    auto unaligned_ptr = core.gpr.r[rs] + sign_extend_16(imm);
    auto value = core.gpr.r[rt];
    do {
        write_mem<uint8_t>(unaligned_ptr, value >> 24);
        unaligned_ptr -= 1;
        value <<= 8;
    } while ((unaligned_ptr & 0x3) != 3);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_swr(uint32_t rs, uint32_t rt, uint32_t imm, uint32_t)
{
    print_trace();
    auto unaligned_ptr = core.gpr.r[rs] + sign_extend_16(imm);
    auto value = core.gpr.r[rt];
    do {
        write_mem<uint8_t>(unaligned_ptr, value);
        unaligned_ptr += 1;
        value >>= 8;
    } while (unaligned_ptr & 0x3);
    return 1;
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_bios(uint32_t, uint32_t, uint32_t imm, uint32_t)
{
    print_trace();
    if constexpr (c.bios_mode == BiosMode::LLE) {
        throw InstructionException{};
    } else {
        load_slot_flush();
        HWAlignmentCheck::disable();
        bios.run_bios_fn(*parent, imm);
        HWAlignmentCheck::enable();
        // Return a unified 100 cycles for the emulated HLE function call.
        // TODO: finer grain cycle emulation.
        return 100;
    }
}

template<R3000CoreConfig c>
uint64_t R3000Core<c>::Private::run_ij_unk(uint32_t, uint32_t, uint32_t, uint32_t)
{
    print_trace();
    throw InstructionException{};
}

template<R3000CoreConfig c>
R3000Core<c>::R3000Core()
    : p{std::make_unique<Private>(this)}
{}

template<R3000CoreConfig c>
R3000Core<c>::~R3000Core() = default;

template<R3000CoreConfig c>
void R3000Core<c>::run()
{
    p->run(false, true);
}

template<R3000CoreConfig c>
void R3000Core<c>::Private::run(bool letLongjmpThrough, bool run_until_idle)
{
    Private::HWAlignmentCheck::enable();
    ScopeGuard align_check_guard{[] { Private::HWAlignmentCheck::disable(); }};
    bool reached_idle = false;
    while (!reached_idle && !return_from_callback_flag) {
        handle_longjmp([this,
                        run_until_idle,
                        &reached_idle] { reached_idle = run_instruction(run_until_idle); },
                       [&](auto const&) {
                           if (letLongjmpThrough) {
                               throw;
                           }
                       });
    }
}

template<R3000CoreConfig c>
size_t R3000Core<c>::Private::render_audio(std::span<int16_t> output,
                                           size_t n_samples,
                                           std::chrono::milliseconds max_runtime)
{
    auto const timeout = std::chrono::steady_clock::now() + max_runtime;
    spu.set_output_buffer(output);
    ScopeGuard remove_spu_output{[this] { spu.set_output_buffer({}); }};

    Private::HWAlignmentCheck::enable();
    ScopeGuard align_check_guard{[] { Private::HWAlignmentCheck::disable(); }};

    while (spu.rendered_samples() < n_samples && std::chrono::steady_clock::now() < timeout) {
        handle_longjmp([this] { run_instruction(); }, [&](auto const&) {});
    }

    return spu.rendered_samples();
}

template<R3000CoreConfig c>
void R3000Core<c>::Private::fast_forward(std::chrono::microseconds pos,
                                         std::chrono::milliseconds max_runtime)
{
    auto const timeout = std::chrono::steady_clock::now() + max_runtime;
    auto const clk_target = (pos.count() * CPU_FREQ) / 1000000;

    Private::HWAlignmentCheck::enable();
    ScopeGuard align_check_guard{[] { Private::HWAlignmentCheck::disable(); }};

    while (timing.get_clock() <= clk_target && std::chrono::steady_clock::now() < timeout) {
        handle_longjmp([this] { run_instruction(); }, [&](auto const&) {});
    }
}

template<R3000CoreConfig c>
void R3000Core<c>::init()
{
    p->bus.init(this);
    p->dma.init(this);
    p->spu.init(this);
    p->timers.init(this);
    p->bios.init(this);

    if constexpr (c.bios_mode == BiosMode::LLE) {
        p->core.pc = 0xbfc00000;
        run();
    }
}

template<R3000CoreConfig c>
void R3000Core<c>::load_psf(PSF& psf)
{
    psf.load(get_ram_buffer().span());
    p->core.pc = psf.entry_point;
    p->core.gpr.n.sp = psf.sp;
}

template<R3000CoreConfig c>
uint8_t R3000Core<c>::read_mem_u8(r3000_ptr_t addr) const
{
    return p->template read_mem<uint8_t>(addr);
}

template<R3000CoreConfig c>
uint16_t R3000Core<c>::read_mem_u16(r3000_ptr_t addr) const
{
    return p->template read_mem<uint16_t>(addr);
}

template<R3000CoreConfig c>
uint32_t R3000Core<c>::read_mem_u32(r3000_ptr_t addr) const
{
    return p->template read_mem<uint32_t>(addr);
}

template<R3000CoreConfig c>
void R3000Core<c>::write_mem_u8(r3000_ptr_t addr, uint8_t value)
{
    p->write_mem(addr, value);
}

template<R3000CoreConfig c>
void R3000Core<c>::write_mem_u16(r3000_ptr_t addr, uint16_t value)
{
    p->write_mem(addr, value);
}

template<R3000CoreConfig c>
void R3000Core<c>::write_mem_u32(r3000_ptr_t addr, uint32_t value)
{
    p->write_mem(addr, value);
}

template<R3000CoreConfig c>
Core& R3000Core<c>::core()
{
    return p->core;
}

template<R3000CoreConfig c>
Core const& R3000Core<c>::core() const
{
    return p->core;
}

template<R3000CoreConfig c>
uint8_t* R3000Core<c>::get_buffer_checked(r3000_ptr_t addr, uint32_t size, bool ram) const
{
    using boost::container::static_vector;

    auto const [max_size, base_addr, ptr, prefixes] =
        [&] -> std::tuple<uint32_t, uint32_t, uint8_t*, static_vector<uint32_t, 3>> {
        if (ram) {
            return {0x200000u, 0, p->bus.get_mem_ptr(), {0x0u, 0x80000000u, 0xa0000000u}};
        } else {
            // For devices/scratchpad, only allow the lower mirror (0x1f800000).
            return {0x3000u, HWReg::DEVICE_BASE, p->bus.get_device_mem_ptr(), {0x1f800000u}};
        }
    }();

    if (size > max_size) {
        throw AddressException{addr + size};
    }

    // Check that the base address is within any of the regions.
    if (auto const addr_prefix = addr & 0xffe00000u;
        !std::ranges::contains(prefixes, addr_prefix)) {
        throw AddressException{addr};
    }

    // Lastly, check that addr + size lies within the limits.
    if (auto const addr_suffix = addr & (max_size - 1); addr_suffix + size > max_size) {
        throw AddressException{addr + size};
    }

    if (ram) {
        return ptr + (addr & (max_size - 1));
    }

    return ptr + (addr - base_addr);
}

template<R3000CoreConfig c>
uint32_t& R3000Core<c>::istat()
{
    return p->cp0.istat;
}

template<R3000CoreConfig c>
uint32_t& R3000Core<c>::imask()
{
    return p->cp0.imask;
}

template<R3000CoreConfig c>
CP0R& R3000Core<c>::cp0_regs()
{
    return p->cp0.reg.n;
}

template<R3000CoreConfig c>
void R3000Core<c>::restore_from_exception()
{
    p->run_cop0_rfe();
}

template<R3000CoreConfig c>
void R3000Core<c>::return_from_callback()
{
    p->return_from_callback_flag = true;
}

template<R3000CoreConfig c>
DMA* R3000Core<c>::get_dma()
{
    return &p->dma;
}

template<R3000CoreConfig c>
SPU* R3000Core<c>::get_spu()
{
    return &p->spu;
}

template<R3000CoreConfig c>
TimerHandler* R3000Core<c>::get_timers()
{
    return &p->timers;
}

template<R3000CoreConfig c>
Timing* R3000Core<c>::get_timing()
{
    return &p->timing;
}

template<R3000CoreConfig c>
Misc* R3000Core<c>::get_misc()
{
    return &p->misc;
}

template<R3000CoreConfig c>
uint32_t R3000Core<c>::soft_call(r3000_ptr_t addr)
{
    p->return_from_callback_flag = false;
    auto& core = p->core;

    auto const return_pc = core.pc;
    auto const return_sp = core.gpr.n.sp;

    core.pc = addr;
    core.gpr.n.ra = 0xd0u;

    p->run(true);

    core.pc = return_pc;
    if (core.gpr.n.sp != return_sp) {
        fmt::println(
            "Warning: sp mismatch. Expected: {:#010x} Actual: {:#010x}", return_sp, core.gpr.n.sp);
    }

    p->return_from_callback_flag = false;
    return core.gpr.n.v0;
}

template<R3000CoreConfig c>
size_t R3000Core<c>::render_audio(std::span<int16_t> output,
                                  size_t n_samples,
                                  std::chrono::milliseconds max_runtime)
{
    return p->render_audio(output, n_samples, max_runtime);
}

template<R3000CoreConfig c>
void R3000Core<c>::fast_forward(std::chrono::microseconds pos,
                                std::chrono::milliseconds max_runtime)
{
    return p->fast_forward(pos, max_runtime);
}

template<R3000CoreConfig c>
std::chrono::microseconds R3000Core<c>::tell_seek() const
{
    return std::chrono::microseconds{(p->timing.get_clock() * 1000000) / CPU_FREQ};
}

template<R3000CoreConfig c>
void R3000Core<c>::take_snapshot(SnapshotSerializer& serializer)
{
    serializer.serialize(p->core);
    serializer.serialize(p->cp0);
    serializer.serialize(p->load_slot);
    serializer.serialize(p->branch_slot);
    p->bus.take_snapshot(serializer);
    p->bios.take_snapshot(serializer);
    p->dma.take_snapshot(serializer);
    p->spu.take_snapshot(serializer);
    p->timers.take_snapshot(serializer);
    p->timing.take_snapshot(serializer);
}

template<R3000CoreConfig c>
void R3000Core<c>::restore_snapshot(SnapshotDeserializer& deserializer)
{
    deserializer.deserialize(p->core);
    deserializer.deserialize(p->cp0);
    deserializer.deserialize(p->load_slot);
    deserializer.deserialize(p->branch_slot);
    p->bus.restore_snapshot(deserializer);
    p->bios.restore_snapshot(deserializer);
    p->dma.restore_snapshot(deserializer);
    p->spu.restore_snapshot(deserializer);
    p->timers.restore_snapshot(deserializer);
    p->timing.restore_snapshot(deserializer);
}

template<R3000CoreConfig c>
R3000::Control* R3000Core<c>::get_control()
{
    return &p->control;
}

template<R3000CoreConfig c>
void R3000Core<c>::set_jal_hook(std::move_only_function<void(R3000*)> fn)
{
    p->jal_hook = std::move(fn);
}

template<R3000CoreConfig c>
void R3000Core<c>::set_sw_hook(
    std::move_only_function<void(R3000*, uint32_t, uint32_t, uint32_t)> fn)
{
    p->sw_hook = std::move(fn);
}

template<R3000CoreConfig c>
void R3000Core<c>::flush_reverb()
{
    p->spu.flush_reverb();
}

template<R3000CoreConfig c>
void R3000Core<c>::load_bios(std::filesystem::path path)
{
    if constexpr (c.bios_mode == BiosMode::LLE) {
        p->bus.load_bios(std::move(path));
    }
}

std::unique_ptr<R3000> R3000::build()
{
    return std::make_unique<R3000Core<{
        .fault_check = FaultCheck::SOFTWARE,
        .alignment_check = AlignmentCheck::NO_CHECK,
        .bios_mode = BiosMode::HLE,
        .load_delay = false,
    }>>();
}
