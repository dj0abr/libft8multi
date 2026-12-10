// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ft8multi {
namespace detail { struct ReplayClock; }
inline constexpr int sample_rate = 12000;
inline constexpr int qso_spacing_hz = 50;
inline constexpr int parallel_tx_wrap_hz = 300;
using Time = std::chrono::system_clock::time_point;
using Sample = std::int16_t;

enum class Mode { FT4 = 4, FT8 = 8 };
inline constexpr int parallel_qso_spacing(Mode mode) { return mode == Mode::FT4 ? 250 : qso_spacing_hz; }
// In assignment order, starting at base_hz and wrapping to 300 Hz for parallel TX.
std::vector<int> parallel_tx_offsets(Mode mode, int base_hz, int count, int max_hz = 4900);
enum class Kind { Text, CQ, Locator, Report, RogerReport, RRR, RR73, SignOff, Calls };
enum class AutoMode { Off, CallCQ, AnswerCQ, AnswerCQMin0Db };
enum class State { Receiving, CallingCQ, WaitingForReport, WaitingForRogerReport,
                   WaitingForAcknowledgment, Closing, SendingFreeText };
enum class Outcome { Completed, Aborted, Timeout, RadioError, ClockChanged };

std::chrono::milliseconds slot_duration(Mode mode);
Time slot_start(Mode mode, Time utc);
std::int64_t sample_index(Time utc);
Time sample_time(std::int64_t index);

struct Message {
    // Text retains angle brackets around hashed calls. An unresolved call has an empty structured field.
    std::string text;
    std::string source;
    std::string destination;
    Kind kind = Kind::Text;
    std::string value;
};
Message parse_message(std::string_view text);

struct Decode {
    Time slot{};
    Mode mode = Mode::FT8;
    Message message;
    int snr_db = 0;
    float dt_seconds = 0;
    float frequency_hz = 0;
    float sync = 0;
    float quality = 0;
    int ap = 0;
    int pass = 0;
    std::optional<bool> worked_recently;
};

struct Encoded {
    Message message;
    std::vector<Sample> samples;
};

struct DecodeOptions {
    int min_hz = 200;
    int max_hz = 4000;
    int depth = 2;
};

struct Config {
    // Leave callsign and locator empty for receive-only operation.
    std::string callsign;
    std::string locator;
    Mode mode = Mode::FT8;
    DecodeOptions decode;
    int tx_hz = 1500;
    // Reply on the rounded RX offset within the decode range and applicable parallel TX limits.
    bool reply_on_rx_frequency = false;
    int ptt_lead_ms = 120;
    int ft8_late_ms = 180;
    int ft4_late_ms = 100;
    int qso_timeout_seconds = 300;
    bool use_ap = true;
    std::filesystem::path adif_log_path = "libft8multi.adi";
    std::string qrz_api_key;
    std::int64_t dial_frequency_hz = 0;

    std::int64_t rx_dial_frequency_hz = 0;
    std::string prop_mode;
    std::string sat_name;
    int max_parallel_qsos = 1; // Range 1 to 3.
    int parallel_max_tx_hz = 4900; // Highest tone start in parallel mode, after reserving the signal width.

    static Config load(const std::filesystem::path& path);
    void validate() const;
};

// The audio begins at the UTC slot boundary. Short samples are zero-padded.
// Offline decoding shares the RX codec with live decoding.
std::vector<Decode> decode(Mode mode, std::span<const Sample> pcm,
                           DecodeOptions options = {}, Time utc = {});
// Formats plain structured messages with one nonstandard call. Use angle brackets to choose the hashed call explicitly.
Encoded encode(Mode mode, std::string_view text, float frequency_hz = 1500,
               std::string_view own = {}, std::string_view peer = {});

struct Command {
    enum class Type { ArmTx, DisarmTx, CallCQ, StartQso, Abort, SetAuto, SetMode, SetTxFrequency, SetDialFrequency };
    explicit Command(Type command_type) : type(command_type) {}
    Type type;
    AutoMode automatic = AutoMode::Off;
    Mode mode = Mode::FT8;
    int tx_hz = 1500;
    std::string peer;
    std::optional<Decode> selected;
    std::optional<unsigned> tx_parity;
    std::int64_t dial_frequency_hz = 0;
    // For SetDialFrequency: omitted keeps the existing RX frequency; zero clears it.
    std::optional<std::int64_t> rx_dial_frequency_hz;
    // A nonzero ID is echoed in CommandApplied or CommandRejected.
    std::uint64_t request_id = 0;
};

struct TxStream {
    float frequency_hz = 0;
    Message message;
};

struct Playback {
    std::uint64_t id = 0;
    Time slot{};
    Time audio_start{};
    Time latest_audio_start{};
    Time audio_end{};
    Time ptt_deadline{};
    Mode mode = Mode::FT8;
    float frequency_hz = 0;
    // Samples hold the complete mono signal. For multiple streams, frame->message
    // and frequency_hz describe the first stream; streams describes all of them.
    std::shared_ptr<const Encoded> frame;
    std::vector<TxStream> streams;
};

// Apply this to the estimated DAC time of the first sample. An expired plan
// must be rejected. At a late start, skip the returned prefix.
std::optional<std::size_t> playback_offset(const Playback& tx, Time first_audio);

struct RadioAction {
    enum class Type { Transmit, Cancel };
    Type type;
    Playback tx;
};

struct RadioReport {
    enum class Status { Started, Completed, Failed };
    std::uint64_t id;
    Status status;
    Time audio_start{};
    std::string detail;
};

struct QsoStatus {
    std::string peer;
    State state;
    int tx_hz;
    unsigned retries;
};

struct Event {
    enum class Type { Rx, Tx, StateChanged, CommandRejected, SlotMissed, Finished, Radio,
                      LogSaved, LogError, QrzUploaded, QrzError, FreeTextFinished, ReceiveReset, CommandApplied };
    Type type;
    Time utc{};
    Mode mode = Mode::FT8;
    State state = State::Receiving;
    AutoMode automatic = AutoMode::Off;
    bool armed = false;
    unsigned retries = 0;
    float frequency_hz = 0;
    std::string peer;
    std::string detail;
    std::optional<Decode> rx;
    std::optional<Message> tx;
    std::optional<Outcome> outcome;
    std::optional<Time> audio_start;
    std::uint64_t request_id = 0;
    std::vector<QsoStatus> active_qsos; // Snapshot on StateChanged.
    explicit Event(Type event_type) : type(event_type) {}
};

struct TxTiming {
    Time audio_start;
    bool planned;
    bool operator==(const TxTiming&) const = default;
};

// Thread-safe in-process transport: any producer can submit commands and RX
// blocks. One radio consumer and one UI/event consumer drain their queues.
class Transceiver {
public:
    explicit Transceiver(Config config);
    ~Transceiver();
    Transceiver(const Transceiver&) = delete;
    Transceiver& operator=(const Transceiver&) = delete;

    // first_sample is the UTC index at the ADC, not the packet's arrival time.
    // Flush queued audio and decodes when the upstream receiver changes.
    // ReceiveReset echoes request_id before any decodes from newly submitted audio.
    bool reset_receive(std::uint64_t request_id);
    bool submit_audio(std::int64_t first_sample, std::span<const Sample> samples);
    bool command(Command command);
    // Queue one type 0.0 message for the next available slot. Invalid or busy requests
    // publish CommandRejected. The return value reports queue admission.
    bool send_free_text(std::string_view text);
    // Test a missing reply during a QSO while still publishing all RX decodes.
    void set_ignore_qso_replies(bool ignore) noexcept;
    // Publish RX decodes from local transmit slots without using them for automatic QSOs.
    // Enable only when the radio supplies receive audio during TX. Disabled by default.
    void set_decode_during_tx(bool enabled) noexcept;
    bool report_radio(RadioReport report);
    std::vector<RadioAction> take_radio_actions();
    std::vector<Event> take_events();
    // Also read the latest planned or earliest possible TX audio start.
    std::pair<std::vector<Event>, std::optional<TxTiming>> take_events_with_timing();

    // Quiesce the scheduler, then drain the remaining Cancel action before
    // destroying the radio adapter. The adapter separately honors ptt_deadline.
    void stop();

private:
    using ClockReader = std::function<std::pair<Time, std::chrono::steady_clock::time_point>()>;
    friend struct detail::ReplayClock;
    Transceiver(Config config, ClockReader clock);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace ft8multi

