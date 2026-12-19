// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "bios.h"

#include <cstring>

uint32_t HLEBios::setjmp(R3000& emu, EmuBuffer<psx_jmp_buf> buf)
{
    auto const& regs = emu.core().gpr;
    *buf = {
        .ra = regs.n.ra,
        .sp = regs.n.sp,
        .s8 = regs.n.s8,
        .s0 = regs.n.s0,
        .s1 = regs.n.s1,
        .s2 = regs.n.s2,
        .s3 = regs.n.s3,
        .s4 = regs.n.s4,
        .s5 = regs.n.s5,
        .s6 = regs.n.s6,
        .s7 = regs.n.s7,
        .gp = regs.n.gp,
    };
    return 0;
}

HLEBios::noreturn HLEBios::longjmp(R3000& emu, EmuBuffer<psx_jmp_buf> buf, uint32_t ret)
{
    auto& core = emu.core();
    core.gpr.n.ra = buf->ra;
    core.gpr.n.sp = buf->sp;
    core.gpr.n.s8 = buf->s8;
    core.gpr.n.s0 = buf->s0;
    core.gpr.n.s1 = buf->s1;
    core.gpr.n.s2 = buf->s2;
    core.gpr.n.s3 = buf->s3;
    core.gpr.n.s4 = buf->s4;
    core.gpr.n.s5 = buf->s5;
    core.gpr.n.s6 = buf->s6;
    core.gpr.n.s7 = buf->s7;
    core.gpr.n.gp = buf->gp;
    core.gpr.n.v0 = ret;
    core.pc = buf->ra;
    throw LongjmpException{};
}

r3000_ptr_t HLEBios::strcat(R3000& emu, r3000_ptr_t dst, r3000_ptr_t src)
{
    size_t p = 0;
    while (emu.read_mem<uint8_t>(dst + p)) {
        p++;
    }
    strcpy(emu, dst + p, src);
    return dst;
}

r3000_ptr_t HLEBios::strcpy(R3000& emu, r3000_ptr_t dst, r3000_ptr_t src)
{
    size_t p = 0;
    uint8_t c;
    do {
        c = emu.read_mem<uint8_t>(src + p);
        emu.write_mem(dst + p, c);
        p++;
    } while (c != 0);
    return dst + p;
}

r3000_ptr_t HLEBios::bzero(R3000& emu, r3000_ptr_t ptr, int32_t n)
{
    if (!ptr || n <= 0) {
        return 0;
    }
    auto buf = emu.get_buffer(ptr, n);
    ::memset(&buf[0], 0, n);
    return ptr;
}

r3000_ptr_t HLEBios::memset(R3000& emu, r3000_ptr_t s, int32_t c, uint32_t n)
{
    auto buf = emu.get_buffer(s, n);
    ::memset(&buf[0], c, n);
    return s;
}

r3000_ptr_t HLEBios::memcpy(R3000& emu, r3000_ptr_t d, r3000_ptr_t s, uint32_t n)
{
    auto dst = emu.get_buffer(d, n);
    auto src = emu.get_buffer(s, n);
    ::memcpy(&dst[0], &src[0], n);
    return s;
}
