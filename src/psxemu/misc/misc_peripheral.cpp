// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "misc_peripheral.h"

#include <fmt/format.h>

namespace {
constexpr r3000_ptr_t SPU_DELAY = 0x1f801014;
constexpr r3000_ptr_t MDEC_COMMAND_DATA = 0x1f801820;
constexpr r3000_ptr_t MDEC_CONTROL_STATUS = 0x1f801824;
constexpr r3000_ptr_t GPU_GP0 = 0x1f801810;
constexpr r3000_ptr_t GPU_GP1 = 0x1f801814;
constexpr r3000_ptr_t CDROM_0 = 0x1f801800;
constexpr r3000_ptr_t DRAM_CONTROLLER = 0x1f801060;
constexpr r3000_ptr_t POST_STATUS = 0x1f802040;
constexpr r3000_ptr_t PCSX_EXPANSION = 0x1f802080;
constexpr r3000_ptr_t SYSTEM_BUS_INTERFACE_START = 0x1f801000;
constexpr uint32_t SYSTEM_BUS_INTERFACE_SIZE = 0x24;
} // namespace

void Misc::write_reg(r3000_ptr_t addr, uint32_t value)
{
    switch (addr) {
    case SPU_DELAY:
    case MDEC_COMMAND_DATA:
    case MDEC_CONTROL_STATUS:
    case GPU_GP0:
    case GPU_GP1:
    case CDROM_0:
    case DRAM_CONTROLLER:
    case POST_STATUS:
    case PCSX_EXPANSION:
        // Just ignore all of them.
        break;
    default:
        if (addr >= SYSTEM_BUS_INTERFACE_START
            && addr < SYSTEM_BUS_INTERFACE_START + SYSTEM_BUS_INTERFACE_SIZE) {
            // ignore
            break;
        }
        fmt::println("Write to unknown reg: {:#010x} = {:#010x}", addr, value);
    }
}

uint32_t Misc::read_reg(r3000_ptr_t addr)
{
    switch (addr) {
    case SPU_DELAY:
    case MDEC_COMMAND_DATA:
    case GPU_GP0:
    case CDROM_0:
        // Just ignore all of them.
        return 0;
        break;

    case GPU_GP1:
        // Return this magic value as "initialized"
        return 0x14802000;

    case MDEC_CONTROL_STATUS:
        // Return this magic value as "initialized"
        return 0x80000000;

    case DRAM_CONTROLLER:
        return 0x00000b88;

    default:
        if (addr >= SYSTEM_BUS_INTERFACE_START
            && addr < SYSTEM_BUS_INTERFACE_START + SYSTEM_BUS_INTERFACE_SIZE) {
            // clang-format off
            switch (addr - SYSTEM_BUS_INTERFACE_START) {
                case 0x00: return 0x1f000000;
                case 0x04: return 0x1f802000;
                case 0x08: return 0x0013243f;
                case 0x0c: return 0x00003022;
                case 0x10: return 0x0013243f;
                case 0x14: return 0x200931e1;
                case 0x18: return 0x00020843;
                case 0x1c: return 0x00003022;
                case 0x20: return 0x00031125;
            }
            // clang-format on
            return 0;
        }
        fmt::println("Read from unknown reg: {:#010x}", addr);
        return 0;
    }
}
