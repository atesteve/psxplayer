// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "bios.h"

#include <cstdio>

namespace {

// clang-format off

enum event_class {
    EVENT_VBLANK = 0xf0000001,  // IRQ0
    EVENT_GPU    = 0xf0000002,  // IRQ1
    EVENT_CDROM  = 0xf0000003,  // IRQ2
    EVENT_DMA    = 0xf0000004,  // IRQ3
    EVENT_RTC0   = 0xf0000005,  // IRQ4 - Timer 0
    EVENT_RTC1   = 0xf0000006,  // IRQ5 - Timer 1 or 2
    //  0xf0000007 - unused, should be Timer 2
    EVENT_JOY    = 0xf0000008,  // IRQ7
    EVENT_SPU    = 0xf0000009,  // IRQ9
    EVENT_PIO    = 0xf000000a,  // IRQ10
    EVENT_SIO    = 0xf000000b,  // IRQ8
    EVENT_CARD   = 0xf0000011,
    EVENT_BU     = 0xf4000001,
};

enum event_mode {
    EVENT_MODE_CALLBACK    = 0x1000,
    EVENT_MODE_NO_CALLBACK = 0x2000,
};

enum event_flag {
    EVENT_FLAG_FREE     = 0x0000,
    EVENT_FLAG_DISABLED = 0x1000,
    EVENT_FLAG_ENABLED  = 0x2000,
    EVENT_FLAG_PENDING  = 0x4000,
};

enum event_spec {
  SPEC_ZERO    = 0x0001, // counter becomes zero
  SPEC_INT     = 0x0002, // interrupted
  SPEC_EOF     = 0x0004, // end of i/o
  SPEC_CLOSED  = 0x0008, // file was closed
  SPEC_ACK     = 0x0010, // command acknowledged
  SPEC_COMP    = 0x0020, // command completed
  SPEC_READY   = 0x0040, // data ready
  SPEC_END     = 0x0080, // data end
  SPEC_TIMEOUT = 0x0100, // time out
  SPEC_UNK     = 0x0200, // unknown command
  SPEC_REND    = 0x0400, // end of read buffer
  SPEC_WEND    = 0x0800, // end of write buffer
  SPEC_IRQ     = 0x1000, // general interrupt
  SPEC_NEW     = 0x2000, // new device
  SPEC_SYSCALL = 0x4000, // system call instruction ;SYS(04h..FFFFFFFFh)
  SPEC_ERR     = 0x8000, // error happened
  SPEC_WERR    = 0x8001, // previous write error happened
  SPEC_MDOM    = 0x0301, // domain error in libmath
  SPEC_MRANGE  = 0x0302, // range error in libmath
};

// clang-format on

} // namespace

void HLEBios::deliverEvent(R3000& emu, uint32_t clazz, uint32_t spec)
{
    for (auto& event : state.events) {
        if (event.flags != EVENT_FLAG_ENABLED || event.clazz != clazz || event.spec != spec) {
            continue;
        }
        if (event.mode == EVENT_MODE_NO_CALLBACK) {
            event.flags = EVENT_FLAG_PENDING;
        } else if (event.mode == EVENT_MODE_CALLBACK && event.handler) {
            emu.soft_call(event.handler);
            return;
        }
    }
}

uint32_t HLEBios::openEvent(uint32_t clazz, uint32_t spec, uint32_t mode, uint32_t handler)
{
    auto const it = std::ranges::find_if(state.events,
                                         [&](auto const& e) { return e.flags == EVENT_FLAG_FREE; });
    if (it == state.events.cend()) {
        return -1;
    }

    uint32_t const id = (it - state.events.begin()) | 0xf1000000;
    *it = {
        .clazz = clazz,
        .spec = spec,
        .mode = mode,
        .handler = handler,
        .flags = EVENT_FLAG_DISABLED,
    };
    return id;
}

int32_t HLEBios::closeEvent(uint32_t event)
{
    auto const index = event & 0xf;
    if (index >= state.events.size()) {
        return -1;
    }
    state.events[index].flags = EVENT_FLAG_FREE;
    return 1;
}

int32_t HLEBios::waitEvent(R3000& emu, uint32_t event)
{
    auto const index = event & 0xf;
    if (index >= state.events.size()) {
        return 0;
    }

    auto& flags = state.events[index].flags;

    if (flags == EVENT_FLAG_PENDING) {
        flags = EVENT_FLAG_ENABLED;
        return 1;
    }

    if (flags == EVENT_FLAG_ENABLED) {
        while (flags != EVENT_FLAG_PENDING) {
            emu.get_timing()->fast_forward();
        }
        flags = EVENT_FLAG_ENABLED;
        return 1;
    }

    return 0;
}

int32_t HLEBios::enableEvent(uint32_t event)
{
    auto const index = event & 0xf;
    if (index >= state.events.size()) {
        return -1;
    }
    state.events[index].flags = EVENT_FLAG_ENABLED;
    return 1;
}

int32_t HLEBios::disableEvent(uint32_t event)
{
    auto const index = event & 0xf;
    if (index >= state.events.size()) {
        return -1;
    }
    state.events[index].flags = EVENT_FLAG_DISABLED;
    return 1;
}

int32_t HLEBios::testEvent(uint32_t event)
{
    auto const index = event & 0xf;
    if (index >= state.events.size()) {
        return -1;
    }
    if (state.events[index].flags == EVENT_FLAG_PENDING) {
        state.events[index].flags = EVENT_FLAG_ENABLED;
        return 1;
    }
    return 0;
}

void HLEBios::HookEntryInt(EmuBuffer<psx_jmp_buf> buf)
{
    state.unhandled_irq_farjmp = buf;
}

HLEBios::noreturn HLEBios::returnFromException(R3000& emu)
{
    emu.core() = state.saved_state.core;
    emu.cp0_regs().Status.fields = state.saved_state.sr;
    emu.restore_from_exception();
    throw LongjmpException{};
}

int32_t HLEBios::puts(R3000& emu, r3000_ptr_t str)
{
    char c;
    while ((c = emu.read_mem<uint8_t>(str++))) {
        ::putc(c, ::stdout);
    }
    ::putc('\n', ::stdout);
    return 0;
}
