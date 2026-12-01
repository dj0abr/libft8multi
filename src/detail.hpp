// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <libft8multi/libft8multi.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <mutex>

namespace ft8multi::detail {
inline constexpr int encoded_peak = 22000;
inline constexpr std::array phases{41, 47, 50};
inline constexpr std::array<std::int64_t, 3> ft8_cutoffs{41 * 3456, 47 * 3456, 50 * 3456};
inline constexpr std::int64_t ft4_cutoff = 21 * 3456;
inline constexpr std::size_t max_samples = 180000;
using Buffer = std::array<Sample, max_samples>;
using Steady = std::chrono::steady_clock;
struct Context {
    int progress = 0;
    int rx_hz = 1500;
    int tx_hz = 1500;
    std::string own;
    std::string peer;
    bool ap = false;
};
struct Budget {
    Steady::time_point deadline = Steady::time_point::max();
    const std::atomic<bool>* stop = nullptr;
};
using Sink = std::function<void(Decode)>;
extern std::mutex receive_codec;
void decode_pass(Mode mode, Time utc, const Buffer& audio, int phase,
                 DecodeOptions options, const Context& context,
                 Budget budget, const Sink& sink);
Encoded encode_free_text(Mode mode, std::string_view text, float frequency_hz);
std::string canonical(std::string_view text);
bool callsign_valid(std::string_view value);
bool standard_callsign(std::string_view value);
std::string wire_message(std::string text);
bool locator_valid(std::string_view value);
void validate_decode(DecodeOptions options);
void validate_tx_offsets(Mode mode, int base_hz, int max_parallel_qsos);
void validate_mode(Mode mode);
} // namespace ft8multi::detail

