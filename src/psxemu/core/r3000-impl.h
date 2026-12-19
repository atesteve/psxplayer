// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "r3000.h"

struct R3000CoreConfig {
    FaultCheck fault_check{};
    AlignmentCheck alignment_check{};
    BiosMode bios_mode{};
    bool load_delay{true};
};

template<R3000CoreConfig>
class R3000Core : public R3000 {
public:
    explicit R3000Core();
    ~R3000Core() override;

    uint8_t read_mem_u8(r3000_ptr_t addr) const override;
    uint16_t read_mem_u16(r3000_ptr_t addr) const override;
    uint32_t read_mem_u32(r3000_ptr_t addr) const override;

    void write_mem_u8(r3000_ptr_t addr, uint8_t value) override;
    void write_mem_u16(r3000_ptr_t addr, uint16_t value) override;
    void write_mem_u32(r3000_ptr_t addr, uint32_t value) override;

    void init() override;
    void load_psf(PSF& psf) override;
    void run() override;

    Core& core() override;
    Core const& core() const override;

    uint8_t* get_buffer_checked(r3000_ptr_t addr, uint32_t size, bool ram) const override;

    uint32_t& istat() override;
    uint32_t& imask() override;
    CP0R& cp0_regs() override;

    void restore_from_exception() override;
    void return_from_callback() override;

    DMA* get_dma() override;
    SPU* get_spu() override;
    TimerHandler* get_timers() override;
    Timing* get_timing() override;
    Misc* get_misc() override;

    uint32_t soft_call(r3000_ptr_t addr) override;

    size_t render_audio(std::span<int16_t> output,
                        size_t n_samples,
                        std::chrono::milliseconds max_runtime) override;
    void fast_forward(std::chrono::microseconds pos,
                      std::chrono::milliseconds max_runtime) override;

    std::chrono::microseconds tell_seek() const override;

    void take_snapshot(SnapshotSerializer& serializer);
    void restore_snapshot(SnapshotDeserializer& deserializer);

    Control* get_control() override;

    void set_jal_hook(std::move_only_function<void(R3000*)>) override;
    void set_sw_hook(std::move_only_function<void(R3000*, uint32_t, uint32_t, uint32_t)>) override;

    void flush_reverb() override;
    void load_bios(std::filesystem::path path) override;

private:
    struct Private;
    std::unique_ptr<Private> p;
};

class R3000Exception : public std::logic_error {
public:
    using std::logic_error::logic_error;
};
