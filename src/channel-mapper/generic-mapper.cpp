// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "generic-mapper.h"
#include "null-mapper.h"
#include "parse-bin/parse-bin.h"

#include <spanstream>
#include <vector>

namespace {

struct[[= Endianness::Big{}]] SeqpHeader {
    uint32_t magic;
    uint32_t version;
    uint16_t ticks_per_beat;
    uint32_t tempo : 24;
    uint8_t sig_n;
    uint8_t sig_d;
};

struct[[= Endianness::Big{}]] Tempo {
    uint32_t tempo : 24;
};

struct[[= Endianness::Big{}]] TimeSignature {
    uint8_t sig_n;
    uint8_t sig_d;
    uint8_t _;
    uint8_t _;
};

std::optional<uint32_t> get_var_int(std::basic_istream<uint8_t>& iss)
{
    uint32_t ret = 0;
    for (auto i = 0; i < 4; i++) {
        uint8_t c;
        if (!iss.get(c)) {
            return std::nullopt;
        }
        ret = (ret << 7) | (c & 0x7f);
        if ((c & 0x80) == 0) {
            break;
        }
    }
    return ret;
}

struct InstrumentEvent {
    uint8_t channel;
    uint8_t instrument;
    bool on_off;
};

std::optional<std::vector<InstrumentEvent>> decode_seqp(std::basic_istream<uint8_t>& iss)
{
    static constexpr size_t seq_event_lengths[] = {2, 2, 2, 2, 1, 1, 2};

    auto const header = parse<SeqpHeader>(iss);
    if (!header || header->magic != 0x70514553 || header->version != 1) {
        return std::nullopt;
    }

    uint32_t tempo = header->tempo;
    uint8_t sig_n = header->sig_n;
    uint16_t sig_d = 1 << header->sig_d;
    std::vector<InstrumentEvent> ret;
    uint64_t ticks = 0;

    uint8_t status = 0;
    while (true) {
        auto const pos = iss.tellg();
        auto const delta_time = get_var_int(iss);
        if (!delta_time) {
            return std::nullopt;
        }

        ticks += *delta_time;

        uint8_t c, c2;

        if (!iss.get(c)) {
            return std::nullopt;
        }
        if ((c & 0x80) != 0) {
            // New status
            status = c;
        } else {
            // The byte wasn't a status, so rewind.
            iss.seekg(-1, std::ios::cur);
        }

        if ((status & 0x80) == 0) {
            return std::nullopt;
        }

        // Meta event
        if (status >= 0xf0) {
            if (status != 0xff) {
                return std::nullopt;
            }
            if (!iss.get(c)) {
                return std::nullopt;
            }
            if (c == 0x2f) {
                return {std::move(ret)};
            }

            int skip;

            switch (c) {
            case 0x51: {
                // Set tempo.
                auto const ntempo = parse<Tempo>(iss);
                if (!ntempo) {
                    return std::nullopt;
                }
                tempo = ntempo->tempo;
                skip = 0;
                break;
            }
            case 0x54: {
                skip = 5;
                break;
            }
            case 0x58: {
                // Set time signature.
                auto const sig = parse<TimeSignature>(iss);
                if (!sig) {
                    return std::nullopt;
                }
                sig_n = sig->sig_n;
                sig_d = 1 << sig->sig_d;
                skip = 0;
                break;
            }
            case 0x59: {
                skip = 2;
                break;
            }
            default: {
                return std::nullopt;
            }
            }

            // Skip unnedded bytes.
            iss.seekg(skip, std::ios::cur);
        } else {
            if (!iss.get(c)) {
                return std::nullopt;
            }
            uint8_t const status_type = status >> 4;
            if (status_type == 0x8 || status_type == 0x9) {
                if (!iss.get(c2)) {
                    return std::nullopt;
                }
                ret.push_back({
                    .channel = uint8_t(status & 0x0f),
                    .instrument = c,
                    .on_off = status_type == 0x90 && c2 != 0,
                });
            } else {
                iss.seekg(seq_event_lengths[status_type - 8] - 1, std::ios::cur);
            }
        }
    }
}

} // namespace

std::unique_ptr<ChannelMapper> GenericMapper::get(R3000* emu)
{
    auto const ram = emu->get_ram_buffer().span();

    std::basic_ispanstream<uint8_t> iss{ram};
    iss.seekg(0xa0000);
    auto const ret = decode_seqp(iss);
    auto const p = iss.tellg();

    return std::make_unique<NullMapper>(24);
}
