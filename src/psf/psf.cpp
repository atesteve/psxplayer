// SPDX-FileCopyrightText: 2026 Aitor Esteve Alvarado
// SPDX-License-Identifier: GPL-3.0-only

#include "psf.h"

#include "parse-bin/parse-bin.h"

#include <fmt/format.h>
#include <zlib.h>
#include <ctre.hpp>

#include <spanstream>
#include <fstream>
#include <algorithm>
#include <locale>
#include <optional>
#include <string_view>

using namespace std::literals;

namespace {

constexpr size_t MAX_SIZE = 4 * 1024 * 1024; // 4MB
constexpr size_t MAX_UNCOMPRESSED_SIZE = 2033664;
constexpr size_t PSX_RAM_SIZE = 2 * 1024 * 1024; // 2MB;
constexpr size_t PSX_EXE_HEADER_SIZE = 0x800;

// clang-format doesn't know about annotations yet, so exclude these for now.
// clang-format off
struct [[=Endianness::Little{}]] PSFHeader {
    [[=StrDecodeMode::FixedSize(3)]]
    std::string magic;
    uint8_t version;
    uint32_t reserved_size;
    uint32_t payload_size;
    uint32_t payload_crc;
};

struct [[=Endianness::Little{}]] PSXExeHeader {
    [[=StrDecodeMode::FixedSize(8)]]
    std::string magic;
    [[=Offset(0x10)]]
    uint32_t entry_point;
    [[=Offset(0x18)]]
    uint32_t text_addr;
    [[=Offset(0x1c)]]
    uint32_t text_size;
    [[=Offset(0x20)]]
    uint32_t data_addr;
    [[=Offset(0x24)]]
    uint32_t data_size;
    [[=Offset(0x28)]]
    uint32_t bss_addr;
    [[=Offset(0x2c)]]
    uint32_t bss_size;
    [[=Offset(0x30)]]
    uint32_t sp;
    [[=Offset(0x4c), =StrDecodeMode::NullTerminated{}]]
    std::string marker;
};

struct TagHeader {
    [[=StrDecodeMode::FixedSize(5)]]
    std::string magic;
};

// clang-format on

void load_psexe(PSXExeHeader const& exe_header,
                std::vector<uint8_t> const& psexe,
                std::span<uint8_t>& psx_ram)
{
    // Copy the text section to the PSX RAM. Use (PSX_RAM_SIZE - 1) to mask off the top bits of the
    // destination address.
    // Should copy only `exe_header.text_size` bytes, but some PSFs have payloads larger than the
    // field, so copy everything. At least make sure we don't overflow the RAM.
    auto const start_addr = exe_header.text_addr & (PSX_RAM_SIZE - 1);
    auto const bytes_to_copy =
        std::min(psexe.size() - PSX_EXE_HEADER_SIZE, PSX_RAM_SIZE - start_addr);
    std::copy_n(psexe.begin() + PSX_EXE_HEADER_SIZE, bytes_to_copy, psx_ram.begin() + start_addr);
}

std::expected<PSF, std::string> load_psf_internal(std::filesystem::path path,
                                                  std::string const& file_name,
                                                  std::vector<std::vector<uint8_t>>& psexe_queue,
                                                  int recursion_level)
{
    if (recursion_level >= 4) {
        return std::unexpected{"Too many recursive libraries"};
    }

    std::fstream f{};
    f.open(path, std::ios::in | std::ios::binary);

    if (!f) {
        return std::unexpected{fmt::format("Can't open the file: {}", file_name)};
    }

    auto const header = parse<PSFHeader>(f);

    if (!header || header->magic != "PSF") {
        return std::unexpected{fmt::format("Not a PSF file: {}", file_name)};
    }

    // Only version 1 PSF files are supported.
    if (header->version != 1) {
        return std::unexpected{
            fmt::format("Unsupported PSF version {}: {}", header->version, file_name)};
    }

    if (header->reserved_size > MAX_SIZE || header->payload_size > MAX_SIZE) {
        return std::unexpected{fmt::format("PSF sections are too big: {}", file_name)};
    }

    // Skip reserved area.
    f.seekg(header->reserved_size, std::ios::cur);

    std::vector<uint8_t> buffer;
    buffer.resize(header->payload_size);
    f.read(reinterpret_cast<char*>(buffer.data()), header->payload_size);

    if (f.gcount() != header->payload_size) {
        return std::unexpected{fmt::format("PSF is truncated: {}", file_name)};
    }

    auto const computed_crc = crc32(0, buffer.data(), buffer.size());

    if (header->payload_crc != computed_crc) {
        return std::unexpected{
            fmt::format("CRC mismatch (expected: {:#010x}, actual: {:#010x}): {}",
                        header->payload_crc,
                        computed_crc,
                        file_name)};
    }

    // The module to return.
    PSF psf{};
    std::vector<uint8_t> payload;
    payload.resize(MAX_UNCOMPRESSED_SIZE);

    unsigned long destLen = payload.size();
    auto const result = uncompress(payload.data(), &destLen, buffer.data(), buffer.size());

    if (result != Z_OK) {
        return std::unexpected{fmt::format("Could not decompress payload: {}", file_name)};
    }

    payload.resize(destLen);

    std::basic_ispanstream iss{std::span{payload}};
    auto const exe_header = parse<PSXExeHeader>(iss);

    if (!exe_header || exe_header->magic != "PS-X EXE") {
        return std::unexpected{fmt::format("Invalid PSX EXE format: {}", file_name)};
    }

    // Many PSFs have broken headers, the text_size field is unreliable. For that reason, we are
    // just copying the complete payload into memory, and ignore the size field. At least check that
    // the payload is big enough to hold the header.
#if 0
    if (payload.size() < exe_header->text_size + PSX_EXE_HEADER_SIZE) {
        return std::unexpected{
            fmt::format("Text size is larger than the payload: {}", file_name)};
    }
#else
    if (payload.size() <= PSX_EXE_HEADER_SIZE) {
        return std::unexpected{fmt::format("Payload is too small: {}", file_name)};
    }
#endif

    psf.entry_point = exe_header->entry_point;
    psf.sp = exe_header->sp;

    auto const tag_header = parse<TagHeader>(f);

    if (!tag_header || tag_header->magic != "[TAG]") {
        // There are no tags, so just copy the payload and return.
        psexe_queue.emplace_back(std::move(payload));
        return psf;
    }

    std::string line;
    auto& tags = psf.tags;

    auto const load_psf_lib = [&](std::string lib_name,
                                  std::string_view module) -> std::expected<PSF, std::string> {
        std::ranges::replace(lib_name, '\\', '/');
        path.remove_filename();
        auto ret = load_psf_internal(path / lib_name, lib_name, psexe_queue, recursion_level + 1);
        if (ret) {
            return ret;
        }
        return std::unexpected{std::format("While loading \"{}\": {}", module, ret.error())};
    };

    // PSF specifies that anything less or equal to 0x20 (i.e. ' ') is considered "whitespace".
    auto const is_whitespace = [](uint8_t c) { return c <= ' '; };
    static auto const locale = std::locale{"C"};

    while (get_tok(f, line, '\n')) {
        std::istringstream line_iss{line};
        std::string key, value;
        get_tok(line_iss, key, '=', is_whitespace);
        get_tok(line_iss, value, '=', is_whitespace);
        std::ranges::transform(key, key.begin(), [](char c) { return std::tolower(c, locale); });
        auto& entry = tags[std::move(key)];
        if (entry.empty()) {
            entry = std::move(value);
        } else {
            entry += value;
        }
    }

    // Load "_lib" if any.
    if (auto const it = tags.find("_lib"); it != tags.end()) {
        auto ret = load_psf_lib(it->second, "_lib");
        if (!ret) {
            return ret;
        }
        // _lib is loaded "on top" of the minipsf, so we need to use its entry point and SP.
        psf.entry_point = ret->entry_point;
        psf.sp = ret->sp;
    }

    // After _lib has been loaded, but before _libN, enqueue the payload.
    psexe_queue.emplace_back(std::move(payload));

    // Now load "_libN" libraries.
    for (auto i = 2u; i < 10; i++) {
        std::string const lib = fmt::format("_lib{}", i);
        if (auto const it = tags.find(lib); it != tags.end()) {
            auto ret = load_psf_lib(it->second, lib);
            if (!ret) {
                return ret;
            }
        } else {
            break;
        }
    }

    return psf;
}

template<typename T>
constexpr auto to = []<typename U>(U&& u) { return T{std::forward<U>(u)}; };

} // namespace

std::expected<PSF, std::string> load_psf(std::filesystem::path path)
{
    std::vector<std::vector<uint8_t>> psexe_queue;
    auto ret = load_psf_internal(path, path.filename().string(), psexe_queue, 0);

    if (ret) {
        ret->psexe_queue = std::move(psexe_queue);
    }

    return ret;
}

void PSF::load(std::span<uint8_t> psx_ram) const
{
    for (auto const& psexe : psexe_queue) {
        std::basic_ispanstream<uint8_t> iss{std::span{psexe}};
        auto const exe_header = parse<PSXExeHeader>(iss);
        load_psexe(*exe_header, psexe, psx_ram);
    }

    // Patches and hacks.
    auto get_u32 = [&](uint32_t addr) -> uint32_t& {
        return *(uint32_t*)(&psx_ram[addr & (psx_ram.size() - 1)]);
    };

    // Conditional jump in the slot of a load intruction.
    if (get_u32(0x801778c0) == 0x8d220014 && get_u32(0x801778c4) == 0x1040001a) {
        for (uint32_t addr = 0x801778b0; addr < 0x801778c0; addr += 4) {
            get_u32(addr) = get_u32(addr + 4);
        }
        get_u32(0x801778c0) = 0;
    }
}

std::chrono::milliseconds PSF::get_length() const
{
    return decode_length("length");
}

std::chrono::milliseconds PSF::get_fadeout_length() const
{
    return decode_length("fade");
}

std::chrono::milliseconds PSF::decode_length(std::string_view key) const
{
    auto const it = tags.find(std::string{key});
    if (it == tags.cend()) {
        return 0ms;
    }

    static constexpr auto matcher = ctre::match<
        R"(^\s*(((?<hours>\d+)[:;])?(?<minutes>\d+)[:;])?(?<seconds>\d+)([,\.](?<fract>\d+))?\s*$)">;

    if (auto const m = matcher(it->second)) {
        // clang-format off
        auto const hours = m.get<"hours">()
                                 .to_optional_number()
                                 .transform(to<std::chrono::hours>)
                                 .value_or(0h);

        auto const minutes = m.get<"minutes">()
                                 .to_optional_number()
                                 .transform(to<std::chrono::minutes>)
                                 .value_or(0min);

        auto const seconds = m.get<"seconds">()
                                 .to_optional_number()
                                 .transform(to<std::chrono::seconds>)
                                 .value_or(0s);

        auto const milliseconds = m.get<"fract">()
                                 .to_optional_view()
                                 .transform([](auto sv) {
                                     std::string fract_s{sv.substr(0, std::min(3uz, sv.length()))};
                                     fract_s.resize(3, '0');
                                     return std::chrono::milliseconds(std::stoi(fract_s));
                                 })
                                 .value_or(0s);

        return hours + minutes + seconds + milliseconds;
        // clang-format on
    } else {
        return 0ms;
    }
}
