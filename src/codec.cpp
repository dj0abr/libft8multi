// SPDX-License-Identifier: GPL-3.0-only
#include "detail.hpp"

#include <cmath>
#include <exception>
#include <set>
#include <stdexcept>

namespace {
using Callback = void (*)(const char*, int, int, float, float, float, float, int, bool, void*);
extern "C" void libft8multi_decode_pass(int mode, const ft8multi::Sample*, int phase, int utc,
                                   int low, int high, int depth, int progress, int rx,
                                   int tx, const char* own, const char* peer, int ap,
                                   Callback callback, void* context);
extern "C" void libft8multi_render(int mode, const char* text, const char* own, const char* peer,
                              float hz, float* waveform, int length, char* decoded, bool free_text);
thread_local ft8multi::detail::Budget budget;
std::mutex transmit_codec;

template<std::size_t N>
std::array<char, N> fortran_text(std::string_view input)
{
    std::array<char, N> result;
    result.fill(' ');
    std::copy_n(input.begin(), std::min(input.size(), N), result.begin());
    return result;
}

struct CallbackContext {
    const ft8multi::detail::Sink& sink;
    ft8multi::Mode mode;
    ft8multi::Time utc;
    int phase;
    std::exception_ptr error;
};

void on_result(const char* text, int length, int snr, float dt, float freq, float sync,
               float quality, int ap, bool free_text, void* opaque)
{
    auto& ctx = *static_cast<CallbackContext*>(opaque);
    if (ctx.error) return;
    try {
        const std::string_view decoded(text, static_cast<std::size_t>(length));
        auto message = free_text ? ft8multi::Message{std::string(decoded), {}, {}, ft8multi::Kind::Text, {}}
                                 : ft8multi::parse_message(decoded);
        ctx.sink({ctx.utc, ctx.mode, std::move(message), snr, dt, freq, sync, quality, ap, ctx.phase, {}});
    } catch (...) {
        ctx.error = std::current_exception();
    }
}
} // namespace

extern "C" bool libft8multi_codec_should_stop()
{
    return (budget.stop && budget.stop->load(std::memory_order_relaxed)) ||
           ft8multi::detail::Steady::now() >= budget.deadline;
}

namespace ft8multi {
std::mutex detail::receive_codec;
using namespace std::chrono;

milliseconds slot_duration(Mode mode) { return milliseconds(mode == Mode::FT4 ? 7500 : 15000); }

Time slot_start(Mode mode, Time utc)
{
    const auto period = slot_duration(mode);
    const auto age = floor<milliseconds>(utc.time_since_epoch());
    return Time(age - ((age % period + period) % period));
}

using SampleTicks = duration<std::int64_t, std::ratio<1, sample_rate>>;
std::int64_t sample_index(Time utc)
{
    const auto whole = duration_cast<seconds>(utc.time_since_epoch());
    return whole.count() * sample_rate + round<SampleTicks>(utc.time_since_epoch() - whole).count();
}

Time sample_time(std::int64_t index)
{
    const auto whole = seconds(index / sample_rate);
    const auto remainder = round<Time::duration>(SampleTicks(index % sample_rate));
    return Time(whole + remainder);
}

std::optional<std::size_t> playback_offset(const Playback& tx, Time first_audio)
{
    if (!tx.frame || first_audio > tx.latest_audio_start || first_audio >= tx.audio_end)
        return std::nullopt;
    if (first_audio <= tx.audio_start) return 0;
    const auto offset = ceil<SampleTicks>(first_audio - tx.audio_start).count();
    if (static_cast<std::size_t>(offset) >= tx.frame->samples.size()) return std::nullopt;
    return static_cast<std::size_t>(offset);
}

void detail::decode_pass(Mode mode, Time utc, const Buffer& audio, int phase,
                         DecodeOptions options, const Context& context,
                         Budget until, const Sink& sink)
{
    auto seconds = duration_cast<std::chrono::seconds>(utc - floor<days>(utc)).count();
    const auto hhmmss = static_cast<int>(seconds / 3600 * 10000 + seconds / 60 % 60 * 100 + seconds % 60);
    auto own = fortran_text<12>(context.own);
    auto peer = fortran_text<12>(context.peer);
    CallbackContext results{sink, mode, utc, phase, {}};
    budget = until;
    libft8multi_decode_pass(static_cast<int>(mode), audio.data(), phase, hhmmss, options.min_hz,
                       options.max_hz, options.depth, context.progress, context.rx_hz,
                       context.tx_hz, own.data(), peer.data(), context.ap, on_result, &results);
    budget = {};
    if (results.error) std::rethrow_exception(results.error);
}

std::vector<Decode> decode(Mode mode, std::span<const Sample> pcm, DecodeOptions options, Time utc)
{
    detail::validate_mode(mode);
    detail::validate_decode(options);
    const auto max = sample_index(Time(slot_duration(mode)));
    if (pcm.size() > static_cast<std::size_t>(max)) throw std::invalid_argument("Audio exceeds one slot");
    utc = slot_start(mode, utc);
    auto partial = std::make_unique<detail::Buffer>();
    std::vector<Decode> results;
    std::set<std::pair<std::string, Kind>> seen;
    auto sink = [&](Decode item) {
        if (seen.emplace(item.message.text, item.message.kind).second) results.push_back(std::move(item));
    };
    std::lock_guard lock(detail::receive_codec);
    if (mode == Mode::FT4) {
        std::copy_n(pcm.begin(), std::min<std::size_t>(pcm.size(), detail::ft4_cutoff), partial->begin());
        detail::decode_pass(mode, utc, *partial, 21, options, {}, {}, sink);
    } else {
        for (std::size_t i = 0; i < detail::phases.size(); ++i) {
            auto length = i == 2 ? pcm.size() : std::min<std::size_t>(pcm.size(), detail::ft8_cutoffs[i]);
            std::copy_n(pcm.begin(), length, partial->begin());
            detail::decode_pass(mode, utc, *partial, detail::phases[i], options, {}, {}, sink);
        }
    }
    return results;
}

namespace {
Encoded render(Mode mode, const std::string& requested, float frequency_hz,
               std::string_view own, std::string_view peer, bool free_text)
{
    if (!std::isfinite(frequency_hz) || frequency_hz < 200 || frequency_hz > 4900)
        throw std::invalid_argument("TX offset out of range");
    const auto input = fortran_text<37>(requested);
    const auto mycall = fortran_text<12>(own);
    const auto dxcall = fortran_text<12>(peer);
    std::array<char, 37> output{};
    const int length = mode == Mode::FT4 ? 105 * 576 : 79 * 1920;
    std::vector<float> waveform(length);
    {
        std::lock_guard lock(transmit_codec);
        libft8multi_render(static_cast<int>(mode), input.data(), mycall.data(), dxcall.data(),
                      frequency_hz, waveform.data(), length, output.data(), free_text);
    }
    auto message = free_text ? Message{requested, {}, {}, Kind::Text, {}}
                             : parse_message({output.data(), output.size()});
    Encoded result{std::move(message), std::vector<Sample>(length)};
    std::transform(waveform.begin(), waveform.end(), result.samples.begin(),
                   [](float x) { return static_cast<Sample>(std::lrint(detail::encoded_peak * std::clamp(x, -1.f, 1.f))); });
    return result;
}
} // namespace

Encoded encode(Mode mode, std::string_view text, float frequency_hz,
               std::string_view own, std::string_view peer)
{
    detail::validate_mode(mode);
    auto requested = detail::canonical(text);
    if (requested.empty() || requested.size() > 37 ||
        requested.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 +-./?<>;") != std::string::npos)
        throw std::invalid_argument("Unsupported FT4/FT8 message");
    requested = detail::wire_message(std::move(requested));
    auto result = render(mode, requested, frequency_hz, own, peer, false);
    auto unhash = [](std::string value) {
        std::erase(value, '<');
        std::erase(value, '>');
        return value;
    };
    if (unhash(result.message.text) != unhash(requested))
        throw std::invalid_argument("Message cannot be encoded exactly: " + requested);
    return result;
}

Encoded detail::encode_free_text(Mode mode, std::string_view text, float frequency_hz)
{
    const auto first = text.find_first_not_of(' ');
    if (first == std::string_view::npos) throw std::invalid_argument("Free text is empty");
    text = text.substr(first, text.find_last_not_of(' ') - first + 1);
    if (text.size() > 13) throw std::invalid_argument("Free text can contain at most 13 characters");
    std::string message(text);
    for (auto& c : message) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    if (message.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 +-./?") != std::string::npos)
        throw std::invalid_argument("Free text allows A-Z, 0-9, space and + - . / ?");
    return render(mode, message, frequency_hz, {}, {}, true);
}
} // namespace ft8multi

