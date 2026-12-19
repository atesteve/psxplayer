// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "bios.h"

#include "util/util.h"

#include <fmt/format.h>

#include <unordered_map>
#include <variant>
#include <functional>

namespace {

constexpr r3000_ptr_t B0TableLocation = 0x400;
constexpr r3000_ptr_t C0TableLocation = 0x800;
constexpr r3000_ptr_t BuildIdLocation = 0x1000;
constexpr uint32_t BiosTableSize = 256 * sizeof(uint32_t);

using bios_call_result = std::variant<std::monostate, uint32_t, HLEBios::noreturn>;

template<auto Fn, typename Signature>
struct bcall_impl;

template<auto Fn, typename Result, typename... Args>
struct bcall_impl<Fn, Result (HLEBios::*)(Args...)> {

    static uint32_t get_raw_arg(R3000 const& emu, Core const& core, size_t index)
    {
        if (index <= 3) { // Registers $a0 - $a3
            return core.gpr.r[index + 4];
        }
        // Parameters from the stack.
        return emu.read_mem<uint32_t>(core.gpr.n.sp);
    }

    template<typename Arg, size_t Index>
    static decltype(auto) get_argument(R3000& emu, Core const& core)
    {
        if constexpr (std::is_same_v<Arg, R3000&>) {
            return emu;
        } else if constexpr (requires(Arg a) { a.size_bytes(); }) {
            uint32_t const raw_arg = get_raw_arg(emu, core, Index);
            return emu.get_buffer<typename Arg::type>(raw_arg, 1);
        } else {
            return get_raw_arg(emu, core, Index);
        }
    }

    template<size_t... Ints>
    static bios_call_result run(HLEBios& bios, R3000& emu, std::index_sequence<Ints...>)
    {
        constexpr bool sub_one = std::is_same_v<Args...[0], R3000&>;
        auto const& core = emu.core();

        if constexpr (std::is_void_v<Result>) {
            std::invoke(Fn, bios, get_argument<Args, Ints - sub_one>(emu, core)...);
            return {};
        } else if constexpr (std::is_convertible_v<Result, uint32_t>) {
            return (uint32_t)std::invoke(
                Fn, bios, get_argument<Args, Ints - sub_one>(emu, core)...);
        } else {
            return std::invoke(Fn, bios, get_argument<Args, Ints - sub_one>(emu, core)...);
        }
    }

    static bios_call_result run(HLEBios& bios, R3000&, std::index_sequence<>)
    {
        if constexpr (std::is_void_v<Result>) {
            std::invoke(Fn, bios);
            return {};
        } else {
            return std::invoke(Fn, bios);
        }
    }

    static bios_call_result run(HLEBios& bios, R3000& emu)
    {
        return run(bios, emu, std::make_index_sequence<sizeof...(Args)>{});
    }
};

template<auto Fn>
bios_call_result bcall(HLEBios& bios, R3000& emu)
{
    return bcall_impl<Fn, decltype(Fn)>::run(bios, emu);
}

struct BiosCall {
    consteval BiosCall(bios_call_result (*fn)(HLEBios& bios, R3000& emu),
                       std::string_view name1,
                       std::string_view name2 = "")
    {
        this->fn = fn;
        this->name = name2.empty() ? name1 : name2;
    }

    bios_call_result (*fn)(HLEBios& bios, R3000& emu);
    std::string_view name;
};

#define BCALL(name, ...) {bcall<&HLEBios::name>, #name, __VA_ARGS__}

std::unordered_map<uint32_t, BiosCall> const bios_fns = {
    {0xa00b, BCALL(noop_return<BuildIdLocation>, "OBHandler")},
    {0xa013, BCALL(setjmp)},
    {0xa014, BCALL(longjmp)},
    {0xa015, BCALL(strcat)},
    {0xa019, BCALL(strcpy)},
    {0xa028, BCALL(bzero)},
    {0xa02a, BCALL(memcpy)},
    {0xa02b, BCALL(memset)},
    {0xa039, BCALL(InitHeap)},
    {0xa03f, BCALL(printf)},
    {0xa044, BCALL(noop, "FlushCache")},
    {0xa070, BCALL(noop_return<0>, "InitBackupUnit")},
    {0xa071, BCALL(noop, "initCDRom")},
    {0xa072, BCALL(noop, "deinitCDRom")},
    {0xa09f, BCALL(noop, "SetMemSize")},

    {0xb007, BCALL(deliverEvent)},
    {0xb008, BCALL(openEvent)},
    {0xb009, BCALL(closeEvent)},
    {0xb00a, BCALL(waitEvent)},
    {0xb00b, BCALL(testEvent)},
    {0xb00c, BCALL(enableEvent)},
    {0xb00d, BCALL(disableEvent)},
    {0xb014, BCALL(noop, "stopPad")},
    {0xb019, BCALL(HookEntryInt)},
    {0xb017, BCALL(returnFromException)},
    {0xb032, BCALL(noop_return<-5>, "open")},
    {0xb033, BCALL(noop_return<-1>, "lseek")},
    {0xb034, BCALL(noop_return<-1>, "read")},
    {0xb035, BCALL(noop_return<-1>, "write")},
    {0xb036, BCALL(noop_return<0>, "close")},
    {0xb03f, BCALL(puts)},
    {0xb04a, BCALL(noop_return<1>, "InitCard")},
    {0xb04b, BCALL(noop_return<1>, "StartCard")},
    {0xb056, BCALL(noop_return<B0TableLocation>, "getB0Table")},
    {0xb057, BCALL(noop_return<C0TableLocation>, "getC0Table")},
    {0xb05b, BCALL(noop, "setSIO0AutoAck")},

    {0xc00a, BCALL(setTimerAutoAck)},
};

} // namespace

void HLEBios::run_bios_fn(R3000& emu, uint32_t group)
{
    auto& core = emu.core();

    if (group == 0xd0u) {
        emu.return_from_callback();
        return;
    }

    auto const index = core.gpr.n.t1;
    auto const key = (group << 8) | index;
    auto const it = bios_fns.find(key);

    if (it == bios_fns.cend()) {
        fmt::println("Unimplemented bios call: {:x} {:x}", group, index);
        core.gpr.n.v0 = 0;
        return;
    }

    auto const result = it->second.fn(*this, emu);

    result.visit(Visitor{
        [&](uint32_t r) {
            core.gpr.n.v0 = r;
            core.pc = core.gpr.n.ra;
        },
        [&](std::monostate) { core.pc = core.gpr.n.ra; },
        [&](noreturn) { /* Do nothing in this case, the function already assigned the PC. */ },
    });
}

void HLEBios::init(R3000* emu)
{
    auto ram = emu->get_ram_buffer();

    init_exception_handlers();

    // These are "special" instructions interpretable by the emulator.
    *(uint32_t*)&ram[0xa0] = 0xfc0000a0; // Call A0 BIOS function.
    *(uint32_t*)&ram[0xb0] = 0xfc0000b0; // Call B0 BIOS function.
    *(uint32_t*)&ram[0xc0] = 0xfc0000c0; // Call C0 BIOS function.
    *(uint32_t*)&ram[0xd0] = 0xfc0000d0; // Return to BIOS.

    // Fill the simulated BIOS table region with 0xff for now, if any game tries to use them it will
    // at least crash.
    std::fill_n(&ram[B0TableLocation], BiosTableSize * 2, 0xff);

    // Init timer_auto_ack to 1
    std::ranges::fill(state.timer_auto_ack, 1);

    struct BuildId {
        uint32_t namesz;
        uint32_t descsz;
        uint32_t type;
        uint8_t strings[16];
    };

    auto* buildId = std::start_lifetime_as<BuildId>(&ram[BuildIdLocation]);
    buildId->namesz = 1;
    buildId->descsz = 2;
    buildId->type = 3;
    std::ranges::copy("blahblah", buildId->strings);
}

void HLEBios::take_snapshot(SnapshotSerializer& s)
{
    s.serialize(state);
}

void HLEBios::restore_snapshot(SnapshotDeserializer& s)
{
    s.deserialize(state);
}

void LLEBios::init(R3000* emu)
{
    emu->load_bios("");
}
