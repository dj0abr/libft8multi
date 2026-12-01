// SPDX-License-Identifier: GPL-3.0-only
#include <libft8multi/libft8multi.hpp>

#include <algorithm>
#include <bit>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
using namespace std::chrono_literals;

void require(bool condition, const char* reason)
{
    if (!condition) throw std::runtime_error(reason);
}

std::uint32_t little(std::istream& input, unsigned count)
{
    std::uint32_t number = 0;
    for (unsigned index = 0; index < count; ++index) {
        const auto value = input.get();
        require(value != std::char_traits<char>::eof(), "Truncated WAV file");
        number |= static_cast<std::uint32_t>(value) << (index * 8);
    }
    return number;
}

std::string tag(std::istream& input)
{
    char label[4];
    return input.read(label, 4) ? std::string(label, 4) : std::string{};
}

std::vector<ft8multi::Sample> load_wav(const std::filesystem::path& file)
{
    std::ifstream input(file, std::ios::binary);
    require(tag(input) == "RIFF", "Expected RIFF WAV");
    little(input, 4);
    require(tag(input) == "WAVE", "Expected WAVE data");
    bool format_ok = false;
    for (auto id = tag(input); !id.empty(); id = tag(input)) {
        const auto bytes = little(input, 4);
        const auto next = input.tellg() + static_cast<std::streamoff>(bytes + (bytes & 1));
        if (id == "fmt ") {
            require(bytes >= 16, "WAV format chunk too short");
            const auto format = little(input, 2);
            const auto channels = little(input, 2);
            const auto rate = little(input, 4);
            input.ignore(6);
            const auto bits = little(input, 2);
            format_ok = format == 1 && channels == 1 && rate == ft8multi::sample_rate && bits == 16;
        } else if (id == "data") {
            require(format_ok && bytes % 2 == 0 && bytes <= 2 * 180000, "Expected mono PCM16, 12 kHz, one slot");
            std::vector<ft8multi::Sample> samples(bytes / 2);
            for (auto& sample : samples)
                sample = std::bit_cast<ft8multi::Sample>(static_cast<std::uint16_t>(little(input, 2)));
            return samples;
        }
        input.seekg(next);
    }
    throw std::runtime_error("Missing WAV audio");
}

void write_wav(const std::filesystem::path& path, const ft8multi::Encoded& signal, ft8multi::Mode mode)
{
    std::ofstream output(path, std::ios::binary);
    require(static_cast<bool>(output), "Cannot create WAV");
    const auto little_endian = [&](std::uint32_t value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) output.put(static_cast<char>((value >> (8 * i)) & 255));
    };
    const auto count = static_cast<std::uint32_t>(ft8multi::sample_index(ft8multi::Time(ft8multi::slot_duration(mode))));
    const auto offset = mode == ft8multi::Mode::FT4 ? 3600U : 6000U;
    output.write("RIFF", 4);
    little_endian(36 + count * 2, 4);
    output.write("WAVEfmt ", 8);
    little_endian(16, 4);
    little_endian(1, 2);
    little_endian(1, 2);
    little_endian(ft8multi::sample_rate, 4);
    little_endian(ft8multi::sample_rate * 2, 4);
    little_endian(2, 2);
    little_endian(16, 2);
    output.write("data", 4);
    little_endian(count * 2, 4);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto sample = i >= offset && i - offset < signal.samples.size() ? signal.samples[i - offset] : 0;
        little_endian(static_cast<std::uint16_t>(sample), 2);
    }
    require(static_cast<bool>(output), "Error writing WAV");
}

ft8multi::Mode get_mode(std::string_view label)
{
    require(label == "FT4" || label == "FT8", "Mode must be FT4 or FT8");
    return label == "FT4" ? ft8multi::Mode::FT4 : ft8multi::Mode::FT8;
}

void print(const ft8multi::Decode& row)
{
    std::cout << "FT" << static_cast<int>(row.mode) << "  " << row.snr_db << " dB  "
        << row.dt_seconds << " s  " << row.frequency_hz << " Hz  "
        << row.message.text << "  (pass " << row.pass << ")\n";
}

void loopback(ft8multi::Mode mode)
{
    const auto signal = ft8multi::encode(mode, "CQ K1ABC FN42", 1500);
    const auto offset = mode == ft8multi::Mode::FT4 ? 3600 : 6000;
    const auto length = ft8multi::sample_index(ft8multi::Time(ft8multi::slot_duration(mode)));
    std::vector<ft8multi::Sample> slot(length);
    std::copy(signal.samples.begin(), signal.samples.end(), slot.begin() + offset);
    const auto stations = ft8multi::decode(mode, slot, {600, 2600, 2});
    const auto cq = std::find_if(stations.begin(), stations.end(),
        [](const auto& row) { return row.message.text == "CQ K1ABC FN42"; });
    require(cq != stations.end(), "Loopback failed to decode CQ");
    require(cq->frequency_hz > 1495.f && cq->frequency_hz < 1505.f, "Unexpected decoded frequency");
    if (mode == ft8multi::Mode::FT8) require(cq->pass == 41, "FT8 CQ missed the first decode pass");
    print(*cq);
}

void fixture(ft8multi::Mode mode, const std::filesystem::path& path, std::string_view reference)
{
    const auto rows = ft8multi::decode(mode, load_wav(path), {200, 4000, 3});
    require(!rows.empty(), "No decoded signal in upstream WAV");
    require(reference.empty() || std::any_of(rows.begin(), rows.end(),
        [&](const auto& row) { return row.message.text == reference; }), "Missing expected WSJT-X decode");
    std::cout << path.filename().string() << ": " << rows.size() << " decodes\n";
    for (const auto& row : rows) print(row);
}
} // namespace

int main(int argc, char** argv)
try {
    if (argc == 5 && std::string_view(argv[1]) == "--encode") {
        const auto mode = get_mode(argv[2]);
        write_wav(argv[4], ft8multi::encode(mode, argv[3]), mode);
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--wav") {
        fixture(get_mode(argv[2]), argv[3], {});
        return 0;
    }
    if (argc != 1 && !(argc == 3 && std::string_view(argv[1]) == "--self-test"))
        throw std::runtime_error("Usage: ft8-example [--wav FT4|FT8 file.wav | --encode FT4|FT8 message file.wav]");
    loopback(ft8multi::Mode::FT8);
    loopback(ft8multi::Mode::FT4);
    if (argc == 3) {
        const std::filesystem::path directory(argv[2]);
        fixture(ft8multi::Mode::FT8, directory / "ft8.wav", "W1FC F5BZB -08");
        fixture(ft8multi::Mode::FT4, directory / "ft4.wav", "WD9IGY KX1X 73");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

