// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "spu.h"
#include "spu_registers.h"
#include "psxemu/dma/dma.h"
#include "gauss.h"

#include <fmt/format.h>

#include <cstddef>
#include <utility>
#include <numeric>

namespace {

constexpr size_t OUT_SAMPLE_SIZE = 256;

struct ADPCMBlockHeader {
    uint8_t shift : 4;
    uint8_t filter : 4;
    uint8_t loop_end : 1;
    uint8_t loop_repeat : 1;
    uint8_t loop_start : 1;
    uint8_t : 5;
};

struct ADPCM_block {
    ADPCMBlockHeader header;
    struct Data {
        int8_t lo_sample : 4;
        int8_t hi_sample : 4;
    } data[14];
};

int16_t adpcm_filter(uint8_t filter, int32_t sample, int32_t a, int32_t b)
{
    // clang-format off
    auto const ret = [&] {
        switch (filter) {
            case 0: return sample;
            case 1: return sample + (60  * a          + 32) / 64;
            case 2: return sample + (115 * a - 52 * b + 32) / 64;
            case 3: return sample + (98  * a - 55 * b + 32) / 64;
            case 4: return sample + (122 * a - 60 * b + 32) / 64;
            // Invalid, just return the raw sample.
            default: return sample;
        }
    }();
    // clang-format on
    return std::saturating_cast<int16_t>(ret);
}

ADPCMBlockHeader decode_adpcm_block(std::span<uint16_t const> ram,
                                    uint32_t addr,
                                    std::pair<int16_t, int16_t> prev_samples,
                                    std::span<int16_t> out)
{
    if (addr + sizeof(ADPCM_block) / 2 > ram.size()) {
        return {};
    }

    auto [a, b] = prev_samples;
    auto const* block = std::start_lifetime_as<ADPCM_block>(&ram[addr]);

    for (auto const& [i, data] : std::ranges::enumerate_view{block->data}) {
        auto const process_sample = [&](int32_t sample) {
            auto const shifted = block->header.shift <= 12 ? sample << (12 - block->header.shift)
                                                           : sample >> (block->header.shift - 12);
            auto const ret = adpcm_filter(block->header.filter, shifted, a, b);
            b = std::exchange(a, ret);
            return ret;
        };

        auto const s1 = process_sample(data.lo_sample);
        auto const s2 = process_sample(data.hi_sample);

        out[i * 2] = s1;
        out[i * 2 + 1] = s2;
    }

    return block->header;
}

// CPU cycles per each sample emmitted by the SPU, including both channels (L and R).
constexpr uint64_t SAMPLE_RATE_CYCLES = 768;

constexpr size_t spu_offset(r3000_ptr_t addr, ...)
{
    return addr - SPU_BASE;
}

constexpr bool in_range(r3000_ptr_t addr, r3000_ptr_t range)
{
    return addr == range;
}

constexpr bool in_range(r3000_ptr_t addr, r3000_ptr_t start, r3000_ptr_t end)
{
    return addr >= start && addr < end;
}

constexpr size_t range_size(r3000_ptr_t)
{
    return 2;
}

constexpr size_t range_size(r3000_ptr_t start, r3000_ptr_t end)
{
    return end - start;
}

constexpr auto get_first(auto first, ...)
{
    return first;
}

uint32_t write_32bit_reg(uint32_t* reg, uint16_t value, r3000_ptr_t offset)
{
    if (offset == 0) {
        uint32_t const effective_value = value;
        *reg = (*reg & 0xffff0000) | effective_value;
        return effective_value;
    } else {
        uint32_t const effective_value = uint32_t(value) << 16;
        *reg = (*reg & 0x0000ffff) | effective_value;
        return effective_value;
    }
}

uint16_t read_32bit_reg(uint32_t const& reg, r3000_ptr_t offset)
{
    if (offset == 0) {
        return reg;
    } else {
        return reg >> 16;
    }
}

constexpr int16_t smooth_clamp(int32_t sample)
{
    // This is essentially fixed-point math, that's why it looks kind of funky.
    // Assuming the range -32768..32767 maps to -1..1, this code implements this function:
    // sample = clamp(sample, -1.5, 1.5);
    // sample = sample - 4 * pow(sample, 3) / 27;

    // 1.5 times the range size. The two ends aren't equal to avoid overflow.
    int64_t const sample64 = std::clamp(sample, -49000, 48900);
    int64_t const sample64_3 = sample64 * sample64 * sample64;
    // 38836 >> 18 == 4/27, plus 30 bits from the cube operation gives 48 shift bits.
    return sample64 - ((38836 * sample64_3) >> 48);
}

} // namespace

struct FilterBuffer {
    uint64_t buf{};

    void reset() { buf = 0; }

    // Intentionally unsigned integer to avoid sign extension in the bit operation.
    void push(uint16_t sample)
    {
        buf <<= 16;
        buf |= sample;
    }

    int16_t get_filtered_gaussian(uint32_t fract) const
    {
        fract >>= 4;
        auto const samples = std::bit_cast<std::array<int16_t, 4>>(buf);
        auto const gauss_entry = psx_gauss_table[fract];
        auto const gauss_entries = std::bit_cast<std::array<int16_t, 4>>(gauss_entry);

        int32_t out = 0;
        for (auto i = 0u; i < samples.size(); i++) {
            int32_t const sample = samples[i];
            out += gauss_entries[i] * sample;
        }
        return out >> 15;
    }

    int16_t get_filtered_cubic(int32_t fract) const
    {
        auto const samples = std::bit_cast<std::array<int16_t, 4>>(buf);
        int32_t const y0 = samples[3];
        int32_t const y1 = samples[2];
        int32_t const y2 = samples[1];
        int32_t const y3 = samples[0];

        // This curve interpolates between y1 and y2 while maintaining the slope at y1 and y2
        // "pointing to" y0 and y3 respetively. More formally, the slope at y1 is (y1-y0), and the
        // slope at y2 is (y3-y2).
        int32_t result = -y0 + 3 * y1 - 3 * y2 + y3;
        result = (result * fract) >> 12;
        result += 2 * y0 - 5 * y1 + 4 * y2 - y3;
        result = (result * fract) >> 12;
        result += -y0 + y1;
        result = (result * fract) >> 12;
        result += y1;

        return smooth_clamp(result);
    }
};

enum class AdsrPhase : uint8_t {
    ATTACK,
    DECAY,
    SUSTAIN,
    RELEASE,
};

struct AdsrState {
    uint16_t counter{};
    AdsrPhase phase{};

    struct {
        bool exponential{};
        bool decrease{};
        int shift{};
        int step{};
    } settings{};

    void start(auto& state)
    {
        *this = {.settings = {
                     .exponential = state.adsr_regs.fields.attack_exp,
                     .decrease = false,
                     .shift = state.adsr_regs.fields.attack_shift,
                     .step = state.adsr_regs.fields.attack_step,
                 }};
    }

    void release(auto& state)
    {
        phase = AdsrPhase::RELEASE;
        settings = {
            .exponential = state.adsr_regs.fields.release_exp,
            .decrease = true,
            .shift = state.adsr_regs.fields.release_shift,
            .step = 0,
        };
    }

    bool tick(auto& state)
    {
        using enum AdsrPhase;

        auto& volume = state.adsr_vol;

        int vol_inc = 7 - settings.step;
        int const vol_inc_negated = ~vol_inc;
        vol_inc *= !settings.decrease;
        vol_inc += vol_inc_negated * settings.decrease;

        int vol_shift = std::max(0, 11 - settings.shift);
        int counter_shift = std::max(0, settings.shift - 11);
        vol_inc <<= vol_shift;
        int counter_inc = 0x8000 >> counter_shift;

        bool const exp_increase = settings.exponential && !settings.decrease && volume > 0x6000;
        bool const exp_decrease = !exp_increase && settings.exponential && settings.decrease;

        auto const vol_inc_pre = vol_inc;
        auto const counter_inc_pre = counter_inc;

        vol_inc *= !exp_increase;
        vol_inc *= !exp_decrease;
        vol_inc += (vol_inc_pre >> (1 + (settings.shift < 10))) * exp_increase;
        vol_inc += ((vol_inc_pre * volume) >> 15) * exp_decrease;

        counter_inc *= !exp_increase;
        counter_inc += (counter_inc_pre >> (1 + (settings.shift >= 11))) * exp_increase;

        counter += counter_inc;
        if (counter < 0x8000) {
            return false;
        }

        counter = 0;
        volume = std::saturating_add<int16_t>(volume, vol_inc);

        switch (phase) {
        case ATTACK:
            if (volume == std::numeric_limits<int16_t>::max()) {
                phase = DECAY;
                settings = {
                    .exponential = true,
                    .decrease = true,
                    .shift = state.adsr_regs.fields.decay_shift,
                    .step = 0,
                };
            }
            return false;

        case DECAY:
            if (int const sustain_level = ((state.adsr_regs.fields.sustain_level + 1) << 12);
                volume <= sustain_level) {
                phase = SUSTAIN;
                settings = {
                    .exponential = state.adsr_regs.fields.sustain_exp,
                    .decrease = state.adsr_regs.fields.sustain_dir,
                    .shift = state.adsr_regs.fields.sustain_shift,
                    .step = state.adsr_regs.fields.sustain_step,
                };
            }
            return false;

        case SUSTAIN:
            if (settings.decrease && volume < 0) {
                volume = 0;
            }
            return false;

        case RELEASE:
            return volume <= 0;

        default:
            std::unreachable();
        };
    }
};

struct Sample : public R3000::Sample {
    std::optional<spu_compressed_addr_t> loop_addr{};
};

enum class VoiceStatus : uint8_t {
    OFF,
    ON,
    LOOP_END,
};

struct SamplePos {
    size_t pos;
    uint64_t frac;
};

struct VoiceState {
    bool key_on_requested{};
    bool key_off_requested{};
    SamplePos sample_pos{};
    FilterBuffer filter_buffer{};
    AdsrState adsr{};
    VoiceStatus status{};
    bool ignore_loop_start{};

    vol_reg_t vol_left{};
    vol_reg_t vol_right{};
    int16_t adsr_vol{};
    uint16_t adpcm_sample_rate{};
    spu_compressed_addr_t adpcm_start_addr{};
    spu_compressed_addr_t adpcm_repeat_addr{};
    adsr_reg_t adsr_regs{};
    Sample* sample{};
};

struct FIR {
    // clang-format off
    static constexpr int16_t COEFFICIENTS[]{
        -0x0001, 0x0000,  0x0002, 0x0000, -0x000a, 0x0000,  0x0023, 0x0000, -0x0067, 0x0000,
         0x010a, 0x0000, -0x0268, 0x0000,  0x0534, 0x0000, -0x0b90, 0x0000,  0x2806, 0x4000,
         0x2806, 0x0000, -0x0b90, 0x0000,  0x0534, 0x0000, -0x0268, 0x0000,  0x010a, 0x0000,
        -0x0067, 0x0000,  0x0023, 0x0000, -0x000a, 0x0000,  0x0002, 0x0000, -0x0001,
    };
    // clang-format on
    static constexpr auto SIZE = std::size(COEFFICIENTS);

    std::array<int16_t, SIZE> buf{};
    size_t p{};

    void push(int16_t sample)
    {
        buf[p++] = sample;
        if (p >= SIZE) {
            p = 0;
        }
    }

    int16_t filter(bool mult_by_two = false) const
    {
        int32_t o{};
        auto p = this->p;
        for (auto const coeff : COEFFICIENTS) {
            auto const sample = buf[p++];
            if (p >= SIZE) {
                p = 0;
            }
            o += sample * coeff;
        }
        return std::saturating_cast<int16_t>(o >> (15 - mult_by_two));
    }

    void flush() {
        std::ranges::fill(buf, 0);
        p = 0;
    }
};

// Small ad-hoc 16-bit saturanting fixed-point helper type.
struct Fixed16 {
    Fixed16(int16_t i)
        : raw{i}
    {}

    friend Fixed16 operator*(Fixed16 a, Fixed16 b) { return (a.raw * b.raw) >> 15; }

    friend Fixed16 operator+(Fixed16 a, Fixed16 b) { return std::saturating_add(a.raw, b.raw); }

    friend Fixed16 operator-(Fixed16 a, Fixed16 b) { return std::saturating_sub(a.raw, b.raw); }

    int16_t raw;
};

struct ReverbState {
    FIR input_filter[2];
    FIR output_filter[2];
    uint32_t current{};
    bool do_left{};
};

struct SPU::Private {
    void write_register(r3000_ptr_t addr, uint16_t value);
    uint16_t read_register(r3000_ptr_t addr);

    uint64_t dma_write(r3000_ptr_t addr, uint32_t nbytes);
    uint64_t dma_read(r3000_ptr_t addr, uint32_t nbytes);

    void update_status();
    void update_key_on_off(uint32_t effective_value, bool on);

    uint64_t run_spu(Timing::Event& event, uint64_t clock_cycle, uint64_t iterations);
    [[gnu::always_inline]] inline void tick(uint64_t rt_cycle, bool no_output);
    [[gnu::always_inline]] inline std::pair<int16_t, int16_t>
        tick_voice(size_t v, uint64_t rt_cycle, bool no_output);
    std::pair<int16_t, int16_t> tick_reverb(std::pair<int16_t, int16_t> input);

    uint64_t load_sample(size_t v);

    void flush_reverb();

    R3000* emu;
    R3000::Control* control;
    DMA* dma;
    EmuBuffer<spu_regs_t> reg;

    struct State {
        uint32_t transfer_addr{};
        std::array<VoiceState, N_VOICES> voice{};
        ReverbState reverb{};
        uint64_t last_rt_cycle{};
    } state{};

    std::unordered_map<uint64_t, Sample> sample_cache;
    EmuBuffer<uint16_t> system_ram;
    Timing* timing;
    std::span<int16_t> out{};
    size_t out_p{};
    alignas(uint32_t) std::array<uint16_t, SPU_RAM_SIZE_WORDS> ram;
};

uint64_t SPU::Private::dma_write(r3000_ptr_t addr, uint32_t nbytes)
{
    addr /= sizeof(uint16_t);
    for (auto i = 0u; i < nbytes; i += sizeof(uint16_t)) {
        ram[state.transfer_addr] = system_ram[addr];
        addr++;
        state.transfer_addr = (state.transfer_addr + 1) % SPU_RAM_SIZE_WORDS;
    }
    return nbytes;
}

uint64_t SPU::Private::dma_read(r3000_ptr_t addr, uint32_t nbytes)
{
    addr /= sizeof(uint16_t);
    for (auto i = 0u; i < nbytes; i += sizeof(uint16_t)) {
        system_ram[addr] = ram[state.transfer_addr];
        addr += sizeof(uint16_t);
        state.transfer_addr = (state.transfer_addr + 1) % SPU_RAM_SIZE_WORDS;
    }
    return nbytes;
}

void SPU::Private::update_status()
{
    auto& status = reg->status;
    auto const& control = reg->control.fields;
    status.fields.cd_audio_en = control.cd_audio_en;
    status.fields.ext_audio_en = control.ext_audio_en;
    status.fields.cd_audio_reverb = control.cd_audio_reverb;
    status.fields.ext_audio_reverb = control.ext_audio_reverb;
    status.fields.transfer_mode = control.transfer_mode;
    status.fields.irq_flag = 0;
    status.fields.dma_req = control.transfer_mode >= 2;
    status.fields.dma_write_req = control.transfer_mode == 2;
    status.fields.dma_read_req = control.transfer_mode == 3;
}

void SPU::Private::update_key_on_off(uint32_t effective_value, bool on)
{
    if (!reg->control.fields.enable) {
        return;
    }

    uint32_t bit;
    while ((bit = std::countr_zero(effective_value)) != 32) {
        effective_value &= ~(1u << bit);
        if (bit >= state.voice.size()) {
            break;
        }
        if (on) {
            state.voice[bit].key_on_requested = true;
        } else {
            state.voice[bit].key_off_requested = true;
        }
    }
}

#define start_reg_handling() if (false) {

#define handle_reg(field_name, ...)                                                        \
    }                                                                                      \
    else if (in_range(addr, __VA_ARGS__))                                                  \
    {                                                                                      \
        static_assert(offsetof(spu_regs_t, field_name) == spu_offset(__VA_ARGS__));        \
        static_assert(sizeof(spu_regs_t::field_name) == range_size(__VA_ARGS__));          \
        [[maybe_unused]] static constexpr r3000_ptr_t RANGE_BASE = get_first(__VA_ARGS__); \
        [[maybe_unused]] auto& field_name = reg->field_name;
#define handle_unhandled() \
    }                      \
    else                   \
    {
#define end_reg_handling() }

void SPU::Private::write_register(r3000_ptr_t addr, uint16_t value)
{
    start_reg_handling();
    handle_reg(voice, 0x1f801c00, 0x1f801d80)
    {
        auto const offset = addr - RANGE_BASE;
        auto const voice_n = offset / sizeof(voice[0]);
        auto const index = (offset % sizeof(voice[0])) / sizeof(uint16_t);
        auto& v = state.voice[voice_n];
        // clang-format off
        switch (index) {
            case 0: v.vol_left.raw             = value;     break;
            case 1: v.vol_right.raw            = value;     break;
            case 2: if (v.status != VoiceStatus::OFF &&
                            (std::max<int>(v.adpcm_sample_rate, value) * 1000) /
                            std::min<int>(v.adpcm_sample_rate, value) > 1041) {
                        control->channel[voice_n].fire = true;
                    }
                    control->channel[voice_n].adpcm_freq = value;
                    v.adpcm_sample_rate        = value;     break;
            case 3: v.adpcm_start_addr.raw     = value;     break;
            case 4: write_32bit_reg(&v.adsr_regs.raw, value, 0); break;
            case 5: write_32bit_reg(&v.adsr_regs.raw, value, 2); break;
            case 6: v.adsr_vol                 = value;     break;
            case 7: v.adpcm_repeat_addr.raw    = value;
                    v.ignore_loop_start        = true;
                    break;
        }
        // clang-format on
    }
    handle_reg(mixer_vol_left, 0x1f801d80)
    {
        mixer_vol_left = value;
        reg->current_mixer_vol_left = value;
    }
    handle_reg(mixer_vol_right, 0x1f801d82)
    {
        mixer_vol_right = value;
        reg->current_mixer_vol_right = value;
    }
    handle_reg(reverb_vol_left, 0x1f801d84)
    {
        reverb_vol_left = value;
    }
    handle_reg(reverb_vol_right, 0x1f801d86)
    {
        reverb_vol_right = value;
    }
    handle_reg(voice_key_on, 0x1f801d88, 0x1f801d8c)
    {
        auto effective_value = write_32bit_reg(&voice_key_on, value, addr - RANGE_BASE);
        update_key_on_off(effective_value, true);
    }
    handle_reg(voice_key_off, 0x1f801d8c, 0x1f801d90)
    {
        auto effective_value = write_32bit_reg(&voice_key_off, value, addr - RANGE_BASE);
        update_key_on_off(effective_value, false);
    }
    handle_reg(voice_fmod_en, 0x1f801d90, 0x1f801d94)
    {
        write_32bit_reg(&voice_fmod_en, value, addr - RANGE_BASE);
    }
    handle_reg(voice_noise_on, 0x1f801d94, 0x1f801d98)
    {
        write_32bit_reg(&voice_noise_on, value, addr - RANGE_BASE);
    }
    handle_reg(voice_reverb_on, 0x1f801d98, 0x1f801d9c)
    {
        write_32bit_reg(&voice_reverb_on, value, addr - RANGE_BASE);
    }
    handle_reg(voice_end, 0x1f801d9c, 0x1f801da0)
    {
        // Read-only, do nothing.
    }
    handle_reg(reverb_base_addr, 0x1f801da2)
    {
        reverb_base_addr.raw = value;
        state.reverb.current = 0;
    }
    handle_reg(irq_addr, 0x1f801da4)
    {
        irq_addr.raw = value;
    }
    handle_reg(transfer_addr, 0x1f801da6)
    {
        transfer_addr.raw = value;
        state.transfer_addr = transfer_addr.get();
    }
    handle_reg(transfer_data, 0x1f801da8)
    {
        ram[state.transfer_addr] = value;
        state.transfer_addr = (state.transfer_addr + 1) % SPU_RAM_SIZE_WORDS;
    }
    handle_reg(control, 0x1f801daa)
    {
        control.raw = value;
        update_status();
        dma->request_transfer(4, reg->status.fields.dma_req);
    }
    handle_reg(transfer_control, 0x1f801dac)
    {
        transfer_control = value;
    }
    handle_reg(status, 0x1f801dae)
    {
        // Read-only, do nothing.
    }
    handle_reg(cd_audio_left, 0x1f801db0)
    {
        cd_audio_left = value;
    }
    handle_reg(cd_audio_right, 0x1f801db2)
    {
        cd_audio_right = value;
    }
    handle_reg(ext_vol_left, 0x1f801db4)
    {
        ext_vol_left = value;
    }
    handle_reg(ext_vol_right, 0x1f801db6)
    {
        ext_vol_right = value;
    }
    handle_reg(current_mixer_vol_left, 0x1f801db8)
    {
        // Read-only register, do nothing.
    }
    handle_reg(current_mixer_vol_right, 0x1f801dba)
    {
        // Read-only register, do nothing.
    }
    handle_reg(reverb_config, 0x1f801dc0, 0x1f801e00)
    {
        reverb_config.r[(addr - RANGE_BASE) / sizeof(uint16_t)] = value;
    }
    handle_reg(voice_current_vol, 0x1f801e00, 0x1f801e60)
    {
        // Read-only registers, do nothing.
    }
    handle_unhandled()
    {
        fmt::println("Unhandled SPU write: {:#010x} = {:#06x}", addr, value);
    }
    end_reg_handling();
}

uint16_t SPU::Private::read_register(r3000_ptr_t addr)
{
    start_reg_handling();
    handle_reg(voice, 0x1f801c00, 0x1f801d80)
    {
        auto const offset = addr - RANGE_BASE;
        auto const voice_n = offset / sizeof(voice[0]);
        auto const index = (offset % sizeof(voice[0])) / sizeof(uint16_t);
        auto& v = state.voice[voice_n];
        // clang-format off
        switch (index) {
            case 0: return v.vol_left.raw;
            case 1: return v.vol_right.raw;
            case 2: return v.adpcm_sample_rate;
            case 3: return v.adpcm_start_addr.raw;
            case 4: return read_32bit_reg(v.adsr_regs.raw, 0);
            case 5: return read_32bit_reg(v.adsr_regs.raw, 2);
            case 6: return v.adsr_vol;
            case 7: return v.adpcm_repeat_addr.raw;
        }
        // clang-format on
    }
    handle_reg(mixer_vol_left, 0x1f801d80)
    {
        return mixer_vol_left;
    }
    handle_reg(mixer_vol_right, 0x1f801d82)
    {
        return mixer_vol_right;
    }
    handle_reg(reverb_vol_left, 0x1f801d84)
    {
        return reverb_vol_left;
    }
    handle_reg(reverb_vol_right, 0x1f801d86)
    {
        return reverb_vol_right;
    }
    handle_reg(voice_key_on, 0x1f801d88, 0x1f801d8c)
    {
        return read_32bit_reg(voice_key_on, addr - RANGE_BASE);
    }
    handle_reg(voice_key_off, 0x1f801d8c, 0x1f801d90)
    {
        return read_32bit_reg(voice_key_off, addr - RANGE_BASE);
    }
    handle_reg(voice_fmod_en, 0x1f801d90, 0x1f801d94)
    {
        return read_32bit_reg(voice_fmod_en, addr - RANGE_BASE);
    }
    handle_reg(voice_noise_on, 0x1f801d94, 0x1f801d98)
    {
        return read_32bit_reg(voice_noise_on, addr - RANGE_BASE);
    }
    handle_reg(voice_reverb_on, 0x1f801d98, 0x1f801d9c)
    {
        return read_32bit_reg(voice_reverb_on, addr - RANGE_BASE);
    }
    handle_reg(voice_end, 0x1f801d9c, 0x1f801da0)
    {
        return read_32bit_reg(voice_end, addr - RANGE_BASE);
    }
    handle_reg(reverb_base_addr, 0x1f801da2)
    {
        return reverb_base_addr.raw;
    }
    handle_reg(irq_addr, 0x1f801da4)
    {
        return irq_addr.raw;
    }
    handle_reg(transfer_addr, 0x1f801da6)
    {
        return transfer_addr.raw;
    }
    handle_reg(transfer_data, 0x1f801da8)
    {
        // There is no way to read data "manually", this register always reads as 0xffff.
        return 0xffffu;
    }
    handle_reg(control, 0x1f801daa)
    {
        return control.raw;
    }
    handle_reg(transfer_control, 0x1f801dac)
    {
        return transfer_control;
    }
    handle_reg(status, 0x1f801dae)
    {
        return status.raw;
    }
    handle_reg(cd_audio_left, 0x1f801db0)
    {
        return cd_audio_left;
    }
    handle_reg(cd_audio_right, 0x1f801db2)
    {
        return cd_audio_right;
    }
    handle_reg(ext_vol_left, 0x1f801db4)
    {
        return ext_vol_left;
    }
    handle_reg(ext_vol_right, 0x1f801db6)
    {
        return ext_vol_right;
    }
    handle_reg(current_mixer_vol_left, 0x1f801db8)
    {
        return current_mixer_vol_left;
    }
    handle_reg(current_mixer_vol_right, 0x1f801dba)
    {
        return current_mixer_vol_right;
    }
    handle_reg(reverb_config, 0x1f801dc0, 0x1f801e00)
    {
        return reverb_config.r[(addr - RANGE_BASE) / sizeof(uint16_t)];
    }
    handle_reg(voice_current_vol, 0x1f801e00, 0x1f801e60)
    {
        auto const offset = addr - RANGE_BASE;
        auto const voice_n = offset / sizeof(voice_current_vol[0]);
        auto const index = (offset % sizeof(voice_current_vol[0])) / sizeof(uint16_t);
        auto& v = voice_current_vol[voice_n];
        switch (index) {
        case 0:
            return v.left;
        case 1:
            return v.right;
        }
    }
    handle_unhandled()
    {
        fmt::println("Unhandled SPU read: {:#010x}", addr);
    }
    end_reg_handling();

    return 0;
}

uint64_t SPU::Private::load_sample(size_t v)
{
    auto& voice_state = state.voice[v];
    uint64_t const key =
        voice_state.adpcm_start_addr.get() | (voice_state.adpcm_repeat_addr.get() << 32);
    auto& sample = sample_cache[key];
    auto& samples = sample.samples;
    voice_state.sample = &sample;
    if (!samples.empty()) {
        if (sample.loop_addr) {
            voice_state.adpcm_repeat_addr = *sample.loop_addr;
        }
        return key;
    }

    auto sample_p = voice_state.adpcm_start_addr;
    auto repeat_addr = voice_state.adpcm_repeat_addr;
    std::pair<int16_t, int16_t> last_samples{};
    std::optional<std::pair<int16_t, int16_t>> repeat_last_samples;
    int loops = 0;

    while (samples.size() < SPU_RAM_SIZE_WORDS * 14) {
        if (!samples.empty()) {
            last_samples = std::make_pair(samples[samples.size() - 1],
                                          samples[samples.size() - 2]);
        }
        samples.resize(samples.size() + 28);
        auto const header = decode_adpcm_block(
            ram, sample_p.get(), last_samples, std::span{samples}.last(28));
        if (header.loop_start || sample_p == repeat_addr) {
            repeat_addr = sample_p;
            repeat_last_samples = last_samples;
            sample.loop = sample.samples.size() - 28;
            sample.loop_addr = sample_p;
        }
        if (header.loop_end) {
            sample_p = repeat_addr;
            reg->voice_end |= 1 << v;
            if (!header.loop_repeat) {
                sample.loop = -1;
                break;
            }
            loops++;
            if (loops >= 3) {
                break;
            }
            auto const new_last_samples = std::make_pair(samples[samples.size() - 1],
                                                         samples[samples.size() - 2]);
            if (repeat_last_samples
                && std::abs(repeat_last_samples->first - new_last_samples.first) < 20
                && std::abs(repeat_last_samples->second - new_last_samples.second) < 20) {
                break;
            }
        } else {
            sample_p.raw += 2;
        }
    }

    samples.shrink_to_fit();
    if (sample.loop_addr) {
        voice_state.adpcm_repeat_addr = *sample.loop_addr;
    }

    return key;
}

uint64_t SPU::Private::run_spu(Timing::Event& event, uint64_t clock_cycle, uint64_t iterations)
{
    if (!reg->control.fields.enable) {
        return 1;
    }

    bool const no_output = out.size() == 0;

    for (auto v = 0u; v < N_VOICES; v++) {
        auto& voice_state = state.voice[v];

        if (voice_state.key_on_requested) {
            voice_state.key_on_requested = false;
            voice_state.sample_pos = {};
            voice_state.filter_buffer.reset();
            voice_state.adsr.start(voice_state);
            voice_state.status = VoiceStatus::ON;
            voice_state.ignore_loop_start = false;
            voice_state.adsr_vol = 0;
            reg->voice_end &= ~(1 << v);
            auto const sample_key = load_sample(v);
            control->channel[v].fire = true;
            control->channel[v].playing = true;
            control->channel[v].sample = voice_state.sample;
            control->channel[v].sample_key = sample_key;
        }

        if (voice_state.key_off_requested) {
            voice_state.key_off_requested = false;
            voice_state.adsr.release(voice_state);
        }
    }

    for (auto i = 0u; i < iterations; i++) {
        uint64_t const rt_cycle = clock_cycle / SAMPLE_RATE_CYCLES;
        tick(rt_cycle, no_output);
        clock_cycle += event.period;
    }

    event.period = (SAMPLE_RATE_CYCLES * control->playback_speed) >> 8;

    return iterations;
}

void SPU::Private::tick(uint64_t const rt_cycle, bool no_output)
{
    std::pair<int32_t, int32_t> sum{};
    std::pair<int32_t, int32_t> reverbSum{};

    for (auto v = 0u; v < N_VOICES; v++) {
        auto sample = tick_voice(v, rt_cycle, no_output);

        if (no_output) {
            continue;
        }

        auto& cc = control->channel[v];
        cc.window_l[cc.window_p] = sample.first;
        cc.window_r[cc.window_p] = sample.second;
        cc.window_p = (cc.window_p + 1) % OUT_SAMPLE_SIZE;

        if (cc.muted) {
            continue;
        }

        sample.first = (sample.first * control->channel[v].volume) >> 15;
        sample.second = (sample.second * control->channel[v].volume) >> 15;

        sum.first += sample.first;
        sum.second += sample.second;
        if (reg->voice_reverb_on & (1 << v)) {
            reverbSum.first += sample.first;
            reverbSum.second += sample.second;
        }
    }

    state.last_rt_cycle = rt_cycle;

    if (no_output) {
        return;
    }

    if (reg->control.fields.reverb_en) {
        auto const clamped =
            std::make_pair(smooth_clamp(reverbSum.first), smooth_clamp(reverbSum.second));
        auto const reverb_sample = tick_reverb(clamped);
        sum.first += reverb_sample.first;
        sum.second += reverb_sample.second;
    }

    auto const out_l = smooth_clamp(sum.first);
    auto const out_r = smooth_clamp(sum.second);

    if (out.size() >= out_p + 2) {
        out[out_p] = out_l;
        out[out_p + 1] = out_r;
        out_p += 2;
    }

    control->window_l[control->window_p] = out_l;
    control->window_r[control->window_p] = out_r;
    control->window_p = (control->window_p + 1) % OUT_SAMPLE_SIZE;
}

std::pair<int16_t, int16_t>
    SPU::Private::tick_voice(size_t const v, uint64_t rt_cycle, bool no_output)
{
    auto& voice_state = state.voice[v];

    if (voice_state.status == VoiceStatus::OFF) {
        return {0, 0};
    }

    uint32_t const adpcm_sample_rate = std::min<uint16_t>(voice_state.adpcm_sample_rate, 0x4000);
    if (no_output) {
        voice_state.sample_pos.frac += (adpcm_sample_rate * control->playback_speed) / 256;
        if (voice_state.sample_pos.frac >= 0x1000) {
            auto const overflow = voice_state.sample_pos.frac - 0x1000;
            voice_state.sample_pos.frac = overflow % 0x1000;
            auto const samples = overflow / 0x1000 + 1;
            voice_state.sample_pos.pos += samples;
            if (voice_state.sample_pos.pos >= voice_state.sample->samples.size()) {
                if (voice_state.sample->loop < voice_state.sample->samples.size()) {
                    auto const module =
                        voice_state.sample->samples.size() - voice_state.sample->loop;
                    voice_state.sample_pos.pos = voice_state.sample->loop
                        + (voice_state.sample_pos.pos - voice_state.sample->samples.size())
                            % module;
                } else {
                    voice_state.status = VoiceStatus::OFF;
                    voice_state.adsr_vol = 0;
                    control->channel[v].playing = false;
                    return {0, 0};
                }
            }
        }
    } else {
        auto const effective_sample_rate = [&] -> uint32_t {
            if (control->transpose_cents == 0) {
                return adpcm_sample_rate;
            }
            return adpcm_sample_rate * std::pow(2, control->transpose_cents / 1200.f);
        }();
        voice_state.sample_pos.frac += effective_sample_rate;
        while (voice_state.sample_pos.frac >= 0x1000) {
            auto const sample = voice_state.sample->samples[voice_state.sample_pos.pos];
            voice_state.sample_pos.pos++;
            if (voice_state.sample_pos.pos >= voice_state.sample->samples.size()) {
                reg->voice_end |= 1 << v;
                if (voice_state.sample->loop < voice_state.sample->samples.size()) {
                    voice_state.sample_pos.pos = voice_state.sample->loop;
                } else {
                    voice_state.status = VoiceStatus::OFF;
                    voice_state.adsr_vol = 0;
                    control->channel[v].playing = false;
                    return {0, 0};
                }
            }
            voice_state.filter_buffer.push(sample);
            voice_state.sample_pos.frac -= 0x1000;
        }
    }

    // Run the ADSR once per "real time" cycle. That way, the ADSR speed scales smoothly with the
    // playback speed. For speeds faster than real time, that means running ADSR twice or more per
    // sample. For slower speeds, some samples would skip ADSR.
    for (auto i = state.last_rt_cycle; i < rt_cycle; i++) {
        auto const turn_off_voice = voice_state.adsr.tick(voice_state);
        if (turn_off_voice) {
            voice_state.status = VoiceStatus::OFF;
            voice_state.adsr_vol = 0;
            control->channel[v].playing = false;
            break;
        }
    }

    if (no_output) {
        return {0, 0};
    }

    auto filtered_sample =
        voice_state.filter_buffer.get_filtered_cubic(voice_state.sample_pos.frac);
    filtered_sample = (filtered_sample * int(voice_state.adsr_vol)) >> 15;

    auto apply_vol = [&](int16_t sample, auto const& vol_reg) -> int16_t {
        if (!vol_reg.sweep_mode.mode) {
            return (sample * vol_reg.direct_mode.volume) >> 14;
        } else {
            fmt::println("Unsupported volume sweep mode");
            return sample;
        }
    };

    return {apply_vol(filtered_sample, voice_state.vol_left),
            apply_vol(filtered_sample, voice_state.vol_right)};
}

std::pair<int16_t, int16_t> SPU::Private::tick_reverb(std::pair<int16_t, int16_t> input_raw)
{
    auto& reverb_state = state.reverb;
    auto& reverb_regs = reg->reverb_config.n;
    reverb_state.input_filter[0].push(input_raw.first);
    reverb_state.input_filter[1].push(input_raw.second);

    auto const c = reverb_state.do_left;
    auto const buffer_size = SPU_RAM_SIZE_WORDS - reg->reverb_base_addr.get();
    reverb_state.do_left = !reverb_state.do_left;
    int16_t const input = (reverb_state.input_filter[c].filter() * reverb_regs.vol_in[c]) >> 15;

    auto reverb_addr = [&](spu_compressed_addr_t offset_c, uint32_t sub = 0) {
        int32_t offset = reverb_state.current + offset_c.get() - sub;
        offset %= buffer_size;
        if (offset < 0) {
            offset += buffer_size;
        }
        return reg->reverb_base_addr.get() + offset;
    };

    auto tick_reflection = [&](auto m_addr_c, auto d_addr_c) {
        auto const m_addr = reverb_addr(m_addr_c);
        auto const m_addr_p = reverb_addr(m_addr_c, 1);
        auto const d_addr = reverb_addr(d_addr_c);
        Fixed16 const input_sample = input;
        Fixed16 const d_v = ram[d_addr];
        Fixed16 const m_v = ram[m_addr_p];
        Fixed16 const v_wall = reverb_regs.v_wall;
        Fixed16 const v_iir = reverb_regs.v_iir;
        auto const out = (input_sample + d_v * v_wall - m_v) * v_iir + m_v;
        ram[m_addr] = out.raw;
    };

    auto tick_comb = [&] {
        Fixed16 const v_comb1 = reverb_regs.v_comb1;
        Fixed16 const v_comb2 = reverb_regs.v_comb2;
        Fixed16 const v_comb3 = reverb_regs.v_comb3;
        Fixed16 const v_comb4 = reverb_regs.v_comb4;
        Fixed16 const m_comb1 = ram[reverb_addr(reverb_regs.m_comb1[c])];
        Fixed16 const m_comb2 = ram[reverb_addr(reverb_regs.m_comb2[c])];
        Fixed16 const m_comb3 = ram[reverb_addr(reverb_regs.m_comb3[c])];
        Fixed16 const m_comb4 = ram[reverb_addr(reverb_regs.m_comb4[c])];
        auto const out =
            v_comb1 * m_comb1 + v_comb2 * m_comb2 + v_comb3 * m_comb3 + v_comb4 * m_comb4;
        return out;
    };

    auto tick_all_pass = [&](Fixed16 input_sample, Fixed16 v_apf, auto m_apf_c, auto d_apf_c) {
        auto const ram_out_addr = reverb_addr(m_apf_c);
        auto const ram_in_addr = reverb_addr(m_apf_c, d_apf_c.get());
        Fixed16 const ram_in = ram[ram_in_addr];
        Fixed16 const tmp = input_sample - v_apf * ram_in;
        ram[ram_out_addr] = tmp.raw;
        auto const out = v_apf * tmp + ram_in;
        return out;
    };

    // Same side reflection
    tick_reflection(reverb_regs.m_same[c], reverb_regs.d_same[c]);
    // Different side reflection
    tick_reflection(reverb_regs.m_diff[!c], reverb_regs.d_diff[c]);
    // Comb filter
    auto const comb_out = tick_comb();
    // Two all-pass filters
    auto const apf1_out =
        tick_all_pass(comb_out, reverb_regs.v_apf1, reverb_regs.m_apf1[c], reverb_regs.d_apf1);
    auto const apf2_out =
        tick_all_pass(apf1_out, reverb_regs.v_apf2, reverb_regs.m_apf2[c], reverb_regs.d_apf2);

    reverb_state.output_filter[c].push(apf2_out.raw);
    reverb_state.output_filter[!c].push(0);

    int16_t const out_l = reverb_state.output_filter[0].filter(true);
    int16_t const out_r = reverb_state.output_filter[1].filter(true);

    if (c) {
        reverb_state.current++;
        if (reverb_state.current >= buffer_size) {
            reverb_state.current = 0;
        }
    }

    return {(out_l * reg->reverb_vol_left) >> 15, (out_r * reg->reverb_vol_right) >> 15};
}

void SPU::Private::flush_reverb()
{
    if (!reg->reverb_base_addr.get()) {
        return;
    }
    std::ranges::fill(std::span(ram).subspan(reg->reverb_base_addr.get()), 0);
    state.reverb.input_filter[0].flush();
    state.reverb.input_filter[1].flush();
    state.reverb.output_filter[0].flush();
    state.reverb.output_filter[1].flush();
}

void SPU::write_reg(r3000_ptr_t addr, uint16_t value)
{
    _p->write_register(addr, value);
}

uint16_t SPU::read_reg(r3000_ptr_t addr)
{
    return _p->read_register(addr);
}

uint64_t SPU::dma_write(r3000_ptr_t addr, uint32_t nbytes)
{
    return _p->dma_write(addr, nbytes);
}

uint64_t SPU::dma_read(r3000_ptr_t addr, uint32_t nbytes)
{
    return _p->dma_read(addr, nbytes);
}

void SPU::set_output_buffer(std::span<int16_t> output)
{
    _p->out = output;
    _p->out_p = 0;
}

size_t SPU::rendered_samples() const
{
    return _p->out_p / 2;
}

void SPU::flush_reverb()
{
    _p->flush_reverb();
}

void SPU::init(R3000* emu)
{
    _p->emu = emu;
    _p->control = emu->get_control();
    _p->control->window_l.resize(OUT_SAMPLE_SIZE);
    _p->control->window_r.resize(OUT_SAMPLE_SIZE);
    for (auto& c : _p->control->channel) {
        c.window_l.resize(OUT_SAMPLE_SIZE);
        c.window_r.resize(OUT_SAMPLE_SIZE);
    }
    _p->dma = emu->get_dma();
    _p->reg = emu->get_device_buffer<spu_regs_t>(SPU_BASE);
    _p->system_ram = emu->get_buffer<uint16_t>(0, 0x100000);
    _p->timing = emu->get_timing();
    _p->timing->schedule(Timing::Event{
        .name = "spu_tick",
        .type = Timing::Event::Type::PERIODIC,
        .period = (SAMPLE_RATE_CYCLES << 8) / 256,
        .callback = {_p.get(),
                     [](SPU::Private* p, auto, auto& event, uint64_t cycle, uint64_t its) {
                         return p->run_spu(event, cycle, its);
                     }},
        .cpu_visible = false,
    });
}

void SPU::take_snapshot(SnapshotSerializer& s)
{
    s.serialize(_p->state);
    s.serialize(_p->ram);
}

void SPU::restore_snapshot(SnapshotDeserializer& s)
{
    s.deserialize(_p->state);
    s.deserialize(_p->ram);
}

SPU::SPU()
    : _p{std::make_unique<Private>()}
{}

SPU::~SPU() = default;
