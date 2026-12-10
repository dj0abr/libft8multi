// SPDX-License-Identifier: GPL-3.0-only
#include "detail.hpp"
#include "logbook.hpp"

#include <array>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <deque>
#include <list>
#include <set>
#include <stdexcept>
#include <thread>
#include <variant>

namespace ft8multi {
namespace {
using namespace std::chrono;
using detail::Steady;
constexpr auto tick_period = 5ms;
constexpr auto final_decode_grace = 1100ms;
constexpr auto ft8_reply_delay = 1s;
constexpr auto ft4_retry_margin = 15ms;

unsigned parity(Mode mode, Time slot)
{
    return static_cast<unsigned>(floor<milliseconds>(slot.time_since_epoch()) / slot_duration(mode)) & 1U;
}

milliseconds nominal_start(Mode mode) { return mode == Mode::FT4 ? 300ms : 500ms; }

using Control = std::variant<Command, std::string>;

struct AudioBlock {
    std::int64_t first;
    std::vector<Sample> samples;
};

struct Job {
    std::uint64_t generation;
    Mode mode;
    Time slot;
    int pass;
    bool signal;
    detail::Context context;
    std::shared_ptr<const detail::Buffer> audio;
};

struct Result {
    std::uint64_t generation;
    Time slot;
    int pass;
    std::optional<Decode> decode;
};

enum class QsoTransmission { Initial, Reply, FinalReply };

struct TxPlan {
    Time slot;
    milliseconds delay;
};

struct Qso {
    State state;
    unsigned parity;
    std::string peer;
    std::optional<float> rx_hz;
    int tx_hz;
    Time expiry;
    Time last_sent{};
    unsigned attempts = 0;
    bool waiting = false;
    bool final_message = false;
    detail::Contact contact;
    std::optional<Decode> reply_after_tx{};
    std::shared_ptr<const Encoded> frame{};
    std::optional<TxPlan> plan{};
};

std::string format_report(int snr)
{
    char text[5]{};
    std::snprintf(text, sizeof(text), "%+03d", std::clamp(snr, -26, 49));
    return text;
}

int progress(State state)
{
    switch (state) {
    case State::Receiving:
    case State::SendingFreeText:
    case State::CallingCQ: return 0;
    case State::WaitingForReport: return 1;
    case State::WaitingForRogerReport: return 2;
    case State::WaitingForAcknowledgment: return 3;
    case State::Closing: return 4;
    }
    return 0;
}
} // namespace

struct Transceiver::Impl {
    Impl(Config cfg, ClockReader read_clock)
        : config(std::move(cfg)), clock(std::move(read_clock)), mode(config.mode), tx_hz(config.tx_hz),
          dial_frequency_hz(config.dial_frequency_hz), rx_dial_frequency_hz(config.rx_dial_frequency_hz)
    {
        config.validate();
        tx_offsets = parallel_tx_offsets(mode, tx_hz, config.max_parallel_qsos, config.parallel_max_tx_hz);
        if (!config.callsign.empty()) {
            const auto cq = encode(mode, "CQ " + config.callsign + " " + config.locator.substr(0, 4),
                                   static_cast<float>(tx_offsets.front()), config.callsign);
            if (cq.message.kind != Kind::CQ || cq.message.source != config.callsign)
                throw std::invalid_argument("Callsign could not be encoded in a CQ");
        }
        logbook = std::make_unique<detail::Logbook>(config, clock().first,
            [this](Event event) { enqueue_event(std::move(event)); });
        publish(Event(Event::Type::StateChanged));
        decoder = std::jthread([this](std::stop_token token) {
            std::stop_callback on_stop(token, [this] { stop_decode.store(true); job_ready.notify_all(); });
            decode_loop();
        });
        scheduler = std::jthread([this] { run(); });
    }

    ~Impl() { stop(); }

    const Config config;
    const ClockReader clock;
    Mode mode;
    int tx_hz;
    std::vector<int> tx_offsets;
    std::int64_t dial_frequency_hz;
    std::int64_t rx_dial_frequency_hz;
    bool armed = false;
    AutoMode automatic = AutoMode::Off;
    std::atomic<bool> ignore_qso_replies{false};
    std::atomic<bool> decode_during_tx{false};
    std::list<Qso> qsos;
    std::optional<Time> cq_response_slot;
    std::deque<Decode> pending_auto_calls;
    std::optional<Playback> scheduled;
    std::vector<Qso*> transmitting;
    bool handed_off = false;
    bool audio_started = false;
    // Remember confirmed transmit slots for decodes that arrive after TX finishes.
    std::array<Time, 2> last_tx_slots{Time::min(), Time::min()};
    std::uint64_t next_id = 0;
    std::uint64_t generation = 1;
    std::atomic<bool> stop_decode = false;
    Time rx_slot = Time::min();
    std::int64_t rx_offset = 0;
    std::size_t next_pass = 0;
    bool has_signal = false;
    detail::Buffer rx_audio{};
    Time decoded_slot = Time::min();
    std::set<std::pair<std::string, Kind>> seen;
    Time last_final = Time::min();
    std::deque<Decode> recent;

    std::atomic<bool> stopping = false;
    std::mutex shutdown_mutex;
    std::mutex io_mutex;
    std::condition_variable wake;
    std::deque<AudioBlock> audio_input;
    std::optional<std::uint64_t> receive_reset;
    std::deque<Control> commands;
    std::deque<RadioReport> reports;
    std::deque<Result> results;
    std::deque<Event> events;
    std::vector<RadioAction> actions;
    std::optional<TxTiming> tx_timing;

    std::mutex jobs_mutex;
    std::condition_variable job_ready;
    std::deque<Job> jobs;
    std::unique_ptr<detail::Logbook> logbook;
    std::jthread decoder;
    std::jthread scheduler;

    void stop()
    {
        std::scoped_lock lock(shutdown_mutex);
        if (stopping.exchange(true)) return;
        decoder.request_stop();
        wake.notify_all();
        if (scheduler.joinable()) scheduler.join();
        if (decoder.joinable()) decoder.join();
    }

    bool scheduled_cq() const
    {
        return scheduled && scheduled->frame->message.kind == Kind::CQ;
    }

    bool parallel() const { return config.max_parallel_qsos > 1; }

    bool is_transmitting(const Qso& qso) const
    {
        return std::find(transmitting.begin(), transmitting.end(), &qso) != transmitting.end();
    }

    void publish(Event event, const Qso* contact = nullptr)
    {
        if (event.utc == Time{}) event.utc = clock().first;
        event.mode = mode;
        event.armed = armed;
        event.automatic = automatic;
        if (!contact && !qsos.empty()) contact = &qsos.front();
        if (contact) {
            event.state = contact->state;
            event.peer = contact->peer;
            event.retries = contact->attempts > 0 ? contact->attempts - 1 : 0;
        } else if (scheduled) {
            event.state = scheduled_cq() ? State::CallingCQ : State::SendingFreeText;
        }
        if (event.type == Event::Type::StateChanged) {
            for (const auto& qso : qsos) {
                if (!qso.peer.empty())
                    event.active_qsos.push_back({qso.peer, qso.state, qso.tx_hz,
                                                 qso.attempts > 0 ? qso.attempts - 1 : 0});
            }
        }
        enqueue_event(std::move(event));
    }

    void enqueue_event(Event event)
    {
        std::lock_guard lock(io_mutex);
        if (events.size() >= 2048) {
            auto rx = std::find_if(events.begin(), events.end(),
                [](const Event& queued) { return queued.type == Event::Type::Rx; });
            events.erase(rx == events.end() ? events.begin() : rx);
        }
        events.push_back(std::move(event));
    }

    void note(Event::Type type, std::string detail = {})
    {
        Event event(type);
        event.detail = std::move(detail);
        publish(std::move(event));
    }

    void queue_action(RadioAction::Type type, const Playback& playback)
    {
        std::lock_guard lock(io_mutex);
        if (type == RadioAction::Type::Cancel) {
            std::erase_if(actions, [&](const RadioAction& action) { return action.tx.id == playback.id; });
        }
        actions.push_back({type, playback});
    }

    void clear_schedule(bool cancel)
    {
        if (scheduled && handed_off && cancel) queue_action(RadioAction::Type::Cancel, *scheduled);
        scheduled.reset();
        transmitting.clear();
        handed_off = false;
        audio_started = false;
    }

    std::optional<TxPlan> next_plan() const
    {
        std::optional<TxPlan> next;
        for (const auto& qso : qsos) {
            if (!qso.plan) continue;
            if (!next || qso.plan->slot < next->slot) next = qso.plan;
            else if (qso.plan->slot == next->slot) next->delay = std::max(next->delay, qso.plan->delay);
        }
        return next;
    }

    void update_tx_timing()
    {
        std::optional<TxTiming> timing;
        if (scheduled) {
            if (!audio_started) timing = TxTiming{scheduled->audio_start, true};
        } else if (const auto next = next_plan()) {
            timing = TxTiming{next->slot + nominal_start(mode) + next->delay, true};
        } else {
            for (const auto& qso : qsos) {
                if (!qso.waiting || qso.state == State::Closing) continue;
                const auto next = qso.last_sent + 2 * slot_duration(mode) + nominal_start(mode);
                if (!timing || next < timing->audio_start) timing = TxTiming{next, false};
            }
        }
        // The scheduler is the sole writer. Lock only to publish a new value.
        if (timing == tx_timing) return;
        std::lock_guard lock(io_mutex);
        tx_timing = timing;
    }

    void finish_contact(std::list<Qso>::iterator item, Outcome outcome, const std::string& reason)
    {
        auto& qso = *item;
        Event event(Event::Type::Finished);
        event.outcome = outcome;
        event.detail = reason;
        publish(std::move(event), &qso);
        if (outcome == Outcome::Completed && !qso.peer.empty()) {
            try {
                auto& contact = qso.contact;
                contact.call = qso.peer;
                contact.end = clock().first;
                contact.mode = mode;
                logbook->record(std::move(contact));
            } catch (const std::exception& e) {
                note(Event::Type::LogError, e.what());
            }
        }
        qsos.erase(item);
        if (qsos.empty()) cq_response_slot.reset();
    }

    void finish(Outcome outcome, const std::string& reason)
    {
        const bool free_text = scheduled && qsos.empty() && scheduled->frame->message.kind == Kind::Text;
        clear_schedule(outcome != Outcome::Completed);
        pending_auto_calls.clear();
        while (!qsos.empty()) finish_contact(qsos.begin(), outcome, reason);
        if (free_text) {
            Event event(Event::Type::FreeTextFinished);
            event.outcome = outcome;
            event.detail = reason;
            publish(std::move(event));
        }
        note(Event::Type::StateChanged);
    }

    void flush_rx()
    {
        ++generation;
        rx_slot = decoded_slot = last_final = Time::min();
        recent.clear();
        seen.clear();
        pending_auto_calls.clear();
        {
            std::lock_guard lock(jobs_mutex);
            jobs.clear();
        }
    }

    milliseconds late() const
    {
        return milliseconds(mode == Mode::FT4 ? config.ft4_late_ms : config.ft8_late_ms);
    }

    Time next_slot(Time now, std::optional<unsigned> wanted) const
    {
        auto slot = slot_start(mode, now);
        if (now + milliseconds(config.ptt_lead_ms) > slot + nominal_start(mode) + late())
            slot += slot_duration(mode);
        if (wanted && parity(mode, slot) != *wanted) slot += slot_duration(mode);
        return slot;
    }

    Time latest_start(const TxPlan& plan) const
    {
        const auto nominal = plan.slot + nominal_start(mode);
        return plan.delay > 0ms ? std::min(nominal + plan.delay + late(), nominal + ft8_reply_delay)
                                : nominal + late();
    }

    void schedule(const TxPlan& plan, std::shared_ptr<const Encoded> frame, std::vector<TxStream> streams)
    {
        const auto audio_start = plan.slot + nominal_start(mode) + plan.delay;
        const auto audio_end = audio_start + (sample_time(frame->samples.size()) - Time{});
        const float frequency = streams.front().frequency_hz;
        scheduled = Playback{++next_id, plan.slot, audio_start, latest_start(plan), audio_end,
            std::min(plan.slot + slot_duration(mode), audio_end + 350ms), mode, frequency,
            std::move(frame), std::move(streams)};
        handed_off = false;
        audio_started = false;
    }

    void schedule_standalone(Time slot, std::shared_ptr<const Encoded> frame)
    {
        std::vector<TxStream> streams{{static_cast<float>(tx_offsets.front()), frame->message}};
        schedule({slot, 0ms}, std::move(frame), std::move(streams));
    }

    milliseconds reply_lead() const
    {
        return milliseconds(config.ptt_lead_ms) + 2 * tick_period;
    }

    void plan(Qso& qso, Time slot, QsoTransmission transmission = QsoTransmission::Initial)
    {
        const auto now = clock().first;
        auto delay = 0ms;
        if (handed_off && slot <= scheduled->slot)
            slot = std::max(scheduled->slot + 2 * slot_duration(mode), next_slot(now, qso.parity));
        if (mode == Mode::FT8 && transmission != QsoTransmission::Initial) {
            const auto extra = ceil<milliseconds>(now + reply_lead() - (slot + nominal_start(mode)));
            if (extra > ft8_reply_delay) {
                slot = next_slot(now, qso.parity);
            } else if (extra > late()) {
                // Move the whole waveform to keep the first sync block.
                delay = extra;
            }
        }
        if (mode == Mode::FT8 && parallel() && !qso.peer.empty()) {
            // Reserve time for the final RX pass before freezing the shared audio buffer.
            const auto collect = final_decode_grace + reply_lead() - nominal_start(mode);
            delay = std::max(delay, std::min(collect, ft8_reply_delay - 2 * tick_period));
        }
        qso.plan = TxPlan{slot, delay};
        qso.waiting = false;
    }

    void start_free_text(std::string_view text, Time now)
    {
        if (!armed) throw std::runtime_error("Enable TX first");
        if (!qsos.empty() || scheduled) throw std::runtime_error("A QSO or transmission is already active");
        auto frame = std::make_shared<const Encoded>(detail::encode_free_text(mode, text, static_cast<float>(tx_offsets.front())));
        const auto period = slot_duration(mode);
        auto slot = slot_start(mode, now) + period;
        if (clock().first + milliseconds(config.ptt_lead_ms) > slot + nominal_start(mode) + late())
            slot += period;
        schedule_standalone(slot, std::move(frame));
        note(Event::Type::StateChanged);
    }

    void send(Qso& qso, State state, std::string_view payload, Time slot,
              QsoTransmission transmission = QsoTransmission::Initial)
    {
        auto frame = std::make_shared<const Encoded>(encode(mode, payload,
            static_cast<float>(qso.tx_hz), config.callsign, qso.peer));
        qso.state = state;
        qso.attempts = 0;
        qso.final_message = transmission == QsoTransmission::FinalReply;
        qso.frame = std::move(frame);
        plan(qso, slot, transmission);
        note(Event::Type::StateChanged);
    }

    void start_cq(Time now, std::optional<unsigned> wanted)
    {
        const auto slot = next_slot(now, wanted);
        const std::string payload = "CQ " + config.callsign + " " + config.locator.substr(0, 4);
        if (automatic == AutoMode::Off) {
            auto frame = std::make_shared<const Encoded>(encode(mode, payload, static_cast<float>(tx_offsets.front()), config.callsign));
            schedule_standalone(slot, std::move(frame));
            note(Event::Type::StateChanged);
            return;
        }

        auto& qso = qsos.emplace_back(Qso{State::CallingCQ, parity(mode, slot), {}, {}, tx_offsets.front(),
                                          now + seconds(config.qso_timeout_seconds), {}, 0, false, false, {}});
        qso.contact.dial_frequency_hz = dial_frequency_hz;
        qso.contact.rx_dial_frequency_hz = rx_dial_frequency_hz;
        try {
            send(qso, State::CallingCQ, payload, slot);
        } catch (...) {
            qsos.pop_back();
            throw;
        }
    }

    bool supported_peer(std::string_view peer) const
    {
        return detail::standard_callsign(config.callsign) || detail::standard_callsign(peer);
    }

    bool is_direct_call(const Message& message) const
    {
        return message.destination == config.callsign &&
            (message.kind == Kind::Calls || message.kind == Kind::Locator || message.kind == Kind::Report);
    }

    void answer_direct_call(Qso& qso, const Decode& row, std::string calls, Time slot)
    {
        const bool has_report = row.message.kind == Kind::Report;
        send(qso, has_report ? State::WaitingForAcknowledgment : State::WaitingForRogerReport,
             std::move(calls) + (has_report ? " R" : " ") + format_report(row.snr_db), slot,
             QsoTransmission::Reply);
        qso.contact.start = row.slot;
        if (has_report) qso.contact.received = row.message.value;
    }

    bool resume_selected_qso(std::list<Qso>::iterator item, const Decode& row, Time slot)
    {
        if (row.message.destination != config.callsign) return false;
        switch (row.message.kind) {
        case Kind::RogerReport:
            item->state = State::WaitingForRogerReport;
            break;
        case Kind::RRR:
        case Kind::RR73:
            item->state = State::WaitingForAcknowledgment;
            break;
        default:
            return false;
        }
        item->contact.start = row.slot;
        apply_reply(item, row, slot);
        return true;
    }

    bool offset_available(int frequency, const Qso* replacing = nullptr) const
    {
        const int spacing = parallel_qso_spacing(mode);
        return std::none_of(qsos.begin(), qsos.end(), [&](const Qso& qso) {
            return &qso != replacing && std::abs(qso.tx_hz - frequency) < spacing;
        });
    }

    int available_offset() const
    {
        for (const int frequency : tx_offsets) {
            if (offset_available(frequency)) return frequency;
        }
        throw std::runtime_error("No TX offset available");
    }

    std::optional<int> reply_tx_offset(float rx_hz) const
    {
        const auto offset = static_cast<int>(std::lround(rx_hz));
        const int max_hz = parallel() ? std::min(config.decode.max_hz, config.parallel_max_tx_hz) : config.decode.max_hz;
        if (offset < config.decode.min_hz || offset > max_hz) return std::nullopt;
        return offset;
    }

    std::optional<int> available_reply_offset(float rx_hz, const Qso* replacing = nullptr) const
    {
        const auto offset = reply_tx_offset(rx_hz);
        if (!offset || !offset_available(*offset, replacing)) return std::nullopt;
        return offset;
    }

    void start_qso(std::string peer, const std::optional<Decode>& selected,
                   std::optional<unsigned> wanted, Time now, std::optional<int> reply_tx_hz,
                   bool resume_selection = false)
    {
        if (!supported_peer(peer))
            throw std::invalid_argument("A standard FT4/FT8 QSO requires one standard callsign");
        const auto slot = selected ? selected->slot + slot_duration(mode) : next_slot(now, wanted);
        const auto active_parity = parity(mode, slot);
        if (!qsos.empty() && active_parity != qsos.front().parity)
            throw std::invalid_argument("Parallel QSOs must use the same TX parity");
        if (std::any_of(qsos.begin(), qsos.end(), [&](const Qso& qso) { return qso.peer == peer; }))
            throw std::runtime_error("A QSO with this station is already active");
        if (reply_tx_hz && !offset_available(*reply_tx_hz))
            throw std::invalid_argument("Receive offset is too close to an active QSO");
        const auto rx_hz = selected ? std::optional(selected->frequency_hz) : std::nullopt;
        const int frequency = reply_tx_hz ? *reply_tx_hz : available_offset();
        const auto item = qsos.emplace(qsos.end(), Qso{State::WaitingForReport, active_parity, std::move(peer),
                                                     rx_hz, frequency, now + seconds(config.qso_timeout_seconds),
                                                     {}, 0, false, false, {}});
        auto& qso = *item;
        try {
            qso.contact.dial_frequency_hz = dial_frequency_hz;
            qso.contact.rx_dial_frequency_hz = rx_dial_frequency_hz;
            if (selected && (selected->message.kind == Kind::CQ || selected->message.kind == Kind::Locator) &&
                detail::locator_valid(selected->message.value))
                qso.contact.locator = selected->message.value;

            if (resume_selection && selected && resume_selected_qso(item, *selected, slot)) return;

            std::string calls = qso.peer + " " + config.callsign;
            if (selected && is_direct_call(selected->message)) {
                answer_direct_call(qso, *selected, std::move(calls), slot);
            } else {
                send(qso, State::WaitingForReport, detail::standard_callsign(config.callsign)
                    ? calls + " " + config.locator.substr(0, 4) : calls, slot,
                    selected ? QsoTransmission::Reply : QsoTransmission::Initial);
            }
        } catch (...) {
            qsos.erase(item);
            throw;
        }
    }

    void apply(Command cmd, Time now)
    {
        using Type = Command::Type;
        switch (cmd.type) {
        case Type::ArmTx:
            if (config.callsign.empty())
                throw std::runtime_error("Set a callsign and locator to enable TX");
            armed = true;
            break;
        case Type::DisarmTx:
            armed = false;
            [[fallthrough]];
        case Type::Abort:
            automatic = AutoMode::Off;
            finish(Outcome::Aborted, "Canceled by operator");
            return;
        case Type::SetMode: {
            auto offsets = parallel_tx_offsets(cmd.mode, tx_hz, config.max_parallel_qsos, config.parallel_max_tx_hz);
            if (cmd.mode != mode) {
                automatic = AutoMode::Off;
                finish(Outcome::Aborted, "Mode changed");
                mode = cmd.mode;
                tx_offsets = std::move(offsets);
                last_tx_slots.fill(Time::min());
                flush_rx();
            }
            break;
        }
        case Type::SetTxFrequency: {
            auto offsets = parallel_tx_offsets(mode, cmd.tx_hz, config.max_parallel_qsos, config.parallel_max_tx_hz);
            if (!qsos.empty() || scheduled) throw std::runtime_error("TX offset is locked during a QSO or transmission");
            tx_hz = cmd.tx_hz;
            tx_offsets = std::move(offsets);
            break;
        }
        case Type::SetDialFrequency:
            if (cmd.dial_frequency_hz < 0 || cmd.rx_dial_frequency_hz.value_or(0) < 0)
                throw std::invalid_argument("Dial frequencies must be non-negative");
            if (!qsos.empty() || scheduled) throw std::runtime_error("Dial frequency is locked during a QSO or transmission");
            dial_frequency_hz = cmd.dial_frequency_hz;
            if (cmd.rx_dial_frequency_hz) rx_dial_frequency_hz = *cmd.rx_dial_frequency_hz;
            break;
        case Type::SetAuto:
            if (cmd.automatic != AutoMode::Off && !armed) throw std::runtime_error("Enable TX first");
            if (automatic != cmd.automatic) pending_auto_calls.clear();
            automatic = cmd.automatic;
            if (automatic == AutoMode::Off) {
                cq_response_slot.reset();
                if (!qsos.empty() && qsos.front().state == State::CallingCQ) {
                    // Finish a CQ already on the air as a single transmission.
                    transmitting.clear();
                    qsos.clear();
                    if (!audio_started) clear_schedule(true);
                }
            }
            break;
        case Type::CallCQ:
        case Type::StartQso:
            if (!armed) throw std::runtime_error("Enable TX first");
            const bool joining = cmd.type == Type::StartQso && parallel() && !qsos.empty() &&
                                 !qsos.front().peer.empty() &&
                                 qsos.size() < static_cast<std::size_t>(config.max_parallel_qsos);
            if ((!qsos.empty() || scheduled) && !joining)
                throw std::runtime_error("A QSO or transmission is already active");
            if (cmd.tx_parity && *cmd.tx_parity > 1) throw std::invalid_argument("TX parity must be 0 or 1");
            if (cmd.type == Type::CallCQ) {
                start_cq(now, cmd.tx_parity);
                return;
            }
            const bool explicit_selection = cmd.selected.has_value();
            if (cmd.selected && cmd.peer.empty()) cmd.peer = cmd.selected->message.source;
            cmd.peer = detail::canonical(cmd.peer);
            if (!detail::callsign_valid(cmd.peer) || cmd.peer == config.callsign)
                throw std::invalid_argument("Invalid QSO partner");
            if (!cmd.selected) {
                const auto item = std::find_if(recent.rbegin(), recent.rend(), [&](const Decode& row) {
                    return row.message.source == cmd.peer &&
                        (row.message.kind == Kind::CQ || row.message.destination == config.callsign);
                });
                if (item != recent.rend() && now - item->slot < 2 * slot_duration(mode)) cmd.selected = *item;
            }
            std::optional<int> reply_tx_hz;
            if (cmd.selected) {
                const auto& row = *cmd.selected;
                if (row.mode != mode || row.message.source != cmd.peer || !std::isfinite(row.frequency_hz) ||
                    row.frequency_hz < 100 || row.frequency_hz > 5200 ||
                    row.slot > now || row.slot != slot_start(mode, row.slot))
                    throw std::invalid_argument("Selected decode does not match the station, mode or slot");
                if (config.reply_on_rx_frequency) {
                    reply_tx_hz = reply_tx_offset(row.frequency_hz);
                    if (!reply_tx_hz)
                        throw std::invalid_argument("Selected receive offset is outside the configured TX range");
                }
                const auto period = slot_duration(mode);
                if (now - row.slot >= 2 * period) {
                    // Keep the offset and opposite parity when starting a fresh exchange.
                    cmd.tx_parity = parity(mode, row.slot + period);
                    cmd.selected.reset();
                }
            }
            if (joining && !cmd.tx_parity) cmd.tx_parity = qsos.front().parity;
            start_qso(std::move(cmd.peer), cmd.selected, cmd.tx_parity, now, reply_tx_hz, explicit_selection);
            return;
        }
        note(Event::Type::StateChanged);
    }

    void on_decode(Decode row, Time now)
    {
        if (row.slot < decoded_slot) return;
        if (row.slot != decoded_slot) {
            seen.clear();
            pending_auto_calls.clear();
            decoded_slot = row.slot;
        }
        if (!seen.emplace(row.message.text, row.message.kind).second) return;
        const auto& message = row.message;
        const bool worked = message.kind == Kind::CQ && !message.source.empty() &&
                            logbook->worked_recently(message.source, now);
        if (message.kind == Kind::CQ && !message.source.empty() && !config.adif_log_path.empty())
            row.worked_recently = worked;
        recent.push_back(row);
        if (recent.size() > 256) recent.pop_front();
        Event event(Event::Type::Rx);
        event.utc = row.slot;
        event.frequency_hz = row.frequency_hz;
        event.rx = row;
        publish(std::move(event));

        if (!armed || row.slot == last_tx_slots[parity(mode, row.slot)] ||
            message.source.empty() || message.source == config.callsign ||
            !std::isfinite(row.frequency_hz) || row.frequency_hz < 100.f || row.frequency_hz > 5200.f ||
            (row.ap != 0 && row.quality < 0.17f)) return;
        const auto next = row.slot + slot_duration(mode);
        if (row.slot > now || (mode == Mode::FT4 && now > next + nominal_start(mode) + late())) return;
        const bool reply_in_time = mode != Mode::FT8 || now + reply_lead() <= next + nominal_start(mode) + ft8_reply_delay;
        auto item = std::find_if(qsos.begin(), qsos.end(), [&](const Qso& qso) {
            return qso.peer.empty() || qso.peer == message.source;
        });
        const bool direct = is_direct_call(message);
        const bool filtered_auto = automatic == AutoMode::AnswerCQMin0Db;
        if (filtered_auto && (item == qsos.end() || item->state == State::CallingCQ) &&
            (row.snr_db < 0 || worked || (direct && logbook->worked_recently(message.source, now)))) return;

        if (item == qsos.end()) {
            if (!reply_in_time || !supported_peer(message.source)) return;
            const bool auto_answer = (automatic == AutoMode::AnswerCQ || filtered_auto) &&
                                     (direct || (message.kind == Kind::CQ && !worked));
            if (auto_answer) {
                if (parallel()) pending_auto_calls.push_back(std::move(row));
                else if (qsos.empty() && !scheduled) start_automatic_reply(row, now);
            } else if (parallel() && cq_response_slot == row.slot && direct && !ignore_qso_replies.load() &&
                       qsos.size() < static_cast<std::size_t>(config.max_parallel_qsos)) {
                start_automatic_reply(row, now);
            }
            return;
        }
        auto& qso = *item;
        if (ignore_qso_replies.load() || message.destination != config.callsign ||
            (qso.rx_hz && std::abs(row.frequency_hz - *qso.rx_hz) > 75.f) ||
            !expects_reply(qso, message)) return;
        if (qso.state == State::CallingCQ && parallel() && config.reply_on_rx_frequency &&
            !available_reply_offset(row.frequency_hz, &qso)) return;
        if (mode == Mode::FT8) {
            // The previous transmission may already have a retry scheduled.
            if (qso.attempts == 0 || row.slot <= qso.last_sent || parity(mode, row.slot) == qso.parity ||
                now >= next + slot_duration(mode)) return;
        } else if (!qso.waiting || row.slot != qso.last_sent + slot_duration(mode)) {
            return;
        }

        if (is_transmitting(qso)) {
            // Keep the first eligible reply, or prefer a final 73 over another R+report.
            if (!qso.reply_after_tx || message.kind == Kind::SignOff)
                qso.reply_after_tx = std::move(row);
            return;
        }
        apply_reply(item, row, next);
    }

    void start_automatic_reply(const Decode& row, Time now)
    {
        std::optional<int> reply_tx_hz;
        if (config.reply_on_rx_frequency) {
            reply_tx_hz = available_reply_offset(row.frequency_hz);
            if (!reply_tx_hz) return;
        }
        start_qso(row.message.source, row, std::nullopt, now, reply_tx_hz);
    }

    void answer_pending_calls(Time now)
    {
        if (pending_auto_calls.empty()) return;
        const auto receive_slot = pending_auto_calls.front().slot;
        const auto slot = receive_slot + slot_duration(mode);
        const auto lead = mode == Mode::FT8 ? reply_lead() : milliseconds(config.ptt_lead_ms);
        const auto latest = slot + nominal_start(mode) + (mode == Mode::FT8 ? ft8_reply_delay : late());
        if (now + lead > latest || (scheduled && scheduled->slot >= slot) ||
            receive_slot == last_tx_slots[parity(mode, receive_slot)]) {
            pending_auto_calls.clear();
            return;
        }
        if (qsos.empty() ? bool(scheduled) :
            (qsos.front().peer.empty() || qsos.front().parity != parity(mode, slot))) return;

        while (!pending_auto_calls.empty() && qsos.size() < static_cast<std::size_t>(config.max_parallel_qsos)) {
            const auto row = std::move(pending_auto_calls.front());
            pending_auto_calls.pop_front();
            if (std::any_of(qsos.begin(), qsos.end(), [&](const Qso& qso) {
                    return qso.peer == row.message.source;
                })) continue;
            if ((automatic == AutoMode::AnswerCQMin0Db || row.message.kind == Kind::CQ) &&
                logbook->worked_recently(row.message.source, now)) continue;
            try {
                start_automatic_reply(row, now);
            } catch (const std::exception& e) {
                note(Event::Type::CommandRejected, e.what());
            }
        }
    }

    bool expects_reply(const Qso& qso, const Message& message) const
    {
        switch (qso.state) {
        case State::CallingCQ:
            return supported_peer(message.source) && is_direct_call(message);
        case State::WaitingForReport:
            return message.kind == Kind::Report;
        case State::WaitingForRogerReport:
            return message.kind == Kind::RogerReport;
        case State::WaitingForAcknowledgment:
            return message.kind == Kind::RR73 || message.kind == Kind::RRR;
        case State::Closing:
            return !qso.final_message && (message.kind == Kind::SignOff ||
                (message.kind == Kind::RogerReport && qso.attempts < 4));
        case State::Receiving:
        case State::SendingFreeText:
            return false;
        }
        return false;
    }

    void apply_reply(std::list<Qso>::iterator item, const Decode& row, Time slot)
    {
        auto& qso = *item;
        const auto& message = row.message;
        const auto kind = message.kind;
        const auto state = qso.state;
        if (state == State::CallingCQ) {
            if (config.reply_on_rx_frequency) {
                if (const auto offset = available_reply_offset(row.frequency_hz, &qso)) qso.tx_hz = *offset;
                else if (parallel()) return;
            }
            qso.peer = message.source;
            qso.rx_hz = row.frequency_hz;
            try {
                answer_direct_call(qso, row, qso.peer + " " + config.callsign, slot);
                if (kind == Kind::Locator) qso.contact.locator = message.value;
            } catch (...) {
                qso.peer.clear();
                qso.rx_hz.reset();
                qso.tx_hz = tx_offsets.front();
                throw;
            }
            return;
        }
        if (state == State::Closing && kind == Kind::SignOff) {
            finish_contact(item, Outcome::Completed, "73 received");
            note(Event::Type::StateChanged);
            return;
        }

        const std::string prefix = qso.peer + " " + config.callsign + " ";
        if (state == State::WaitingForReport) {
            send(qso, State::WaitingForAcknowledgment, prefix + "R" + format_report(row.snr_db), slot, QsoTransmission::Reply);
            qso.contact.received = message.value;
        } else if (state == State::WaitingForRogerReport) {
            send(qso, State::Closing, prefix + "RR73", slot, QsoTransmission::Reply);
            qso.contact.received = message.value.substr(1);
        } else if (state == State::WaitingForAcknowledgment) {
            send(qso, State::Closing, prefix + "73", slot, QsoTransmission::FinalReply);
        } else if (state == State::Closing) {
            plan(qso, slot, QsoTransmission::Reply);
        }
        qso.rx_hz = row.frequency_hz;
    }

    void radio_failure(std::string reason)
    {
        armed = false;
        automatic = AutoMode::Off;
        note(Event::Type::Radio, reason);
        finish(Outcome::RadioError, std::move(reason));
    }

    void on_report(const RadioReport& report)
    {
        if (!scheduled || !handed_off || scheduled->id != report.id) return;
        using Status = RadioReport::Status;
        if (report.status == Status::Failed) {
            radio_failure(report.detail.empty() ? "Radio rejected transmission" : report.detail);
        } else if (report.status == Status::Started && !audio_started) {
            if (report.audio_start < scheduled->audio_start ||
                !playback_offset(*scheduled, report.audio_start)) {
                radio_failure("TX started outside the authorized window");
                return;
            }
            audio_started = true;
            last_tx_slots[parity(mode, scheduled->slot)] = scheduled->slot;
            if (parallel() && scheduled_cq() && !transmitting.empty())
                cq_response_slot = scheduled->slot + slot_duration(mode);

            for (std::size_t index = 0; index < scheduled->streams.size(); ++index) {
                auto* qso = transmitting.empty() ? nullptr : transmitting[index];
                if (qso && !qso->peer.empty() && !qso->contact.start) qso->contact.start = report.audio_start;
                const auto& stream = scheduled->streams[index];
                Event event(Event::Type::Tx);
                event.utc = scheduled->slot;
                event.audio_start = report.audio_start;
                event.frequency_hz = stream.frequency_hz;
                event.tx = stream.message;
                publish(std::move(event), qso);
            }
        } else if (report.status == Status::Completed) {
            if (!audio_started) {
                radio_failure("Radio completed TX without acknowledging audio start");
                return;
            }
            if (transmitting.empty()) {
                finish(Outcome::Completed, scheduled_cq() ? "CQ gesendet" : "Freitext gesendet");
                return;
            }
            const auto sent_slot = scheduled->slot;
            const auto sent_qsos = std::move(transmitting);
            clear_schedule(false);
            for (auto item = qsos.begin(); item != qsos.end();) {
                auto current = item++;
                auto& qso = *current;
                if (std::find(sent_qsos.begin(), sent_qsos.end(), &qso) == sent_qsos.end()) continue;
                qso.last_sent = sent_slot;
                const auto& sent = qso.frame->message;
                if (sent.kind == Kind::Report) qso.contact.sent = sent.value;
                if (sent.kind == Kind::RogerReport) qso.contact.sent = sent.value.substr(1);
                ++qso.attempts;
                if (qso.final_message) finish_contact(current, Outcome::Completed, "Final 73 sent");
                else qso.waiting = true;
            }
            note(Event::Type::StateChanged);
        }
    }

    void advance_qso(std::list<Qso>::iterator item, Time now)
    {
        auto& qso = *item;
        if (is_transmitting(qso)) return;
        if (now >= qso.expiry) {
            finish_contact(item, Outcome::Timeout, "QSO time limit reached");
            note(Event::Type::StateChanged);
            return;
        }
        const auto period = slot_duration(mode);
        if (qso.reply_after_tx) {
            const auto row = std::exchange(qso.reply_after_tx, std::nullopt);
            if (expects_reply(qso, row->message)) {
                apply_reply(item, *row, std::max(row->slot + period, qso.last_sent + 2 * period));
                return;
            }
        }
        if (!qso.waiting) return;
        const auto receive_slot = qso.last_sent + period;
        const auto reply_slot = receive_slot + period;
        // Hold the previous RX slot open until the final decoder pass or timeout.
        const auto retry_at = mode == Mode::FT8
            ? reply_slot + final_decode_grace + tick_period
            : reply_slot + nominal_start(mode) + late() - milliseconds(config.ptt_lead_ms) - ft4_retry_margin;
        if (last_final < receive_slot && now < retry_at) return;
        if (qso.state == State::Closing) {
            // RR73 already acknowledged both reports. A final 73 is optional.
            if (now >= reply_slot + nominal_start(mode) + late()) {
                finish_contact(item, Outcome::Completed, "RR73 sent; no final 73 received");
                note(Event::Type::StateChanged);
            }
        } else if (qso.attempts >= 4) {
            finish_contact(item, Outcome::Timeout, "No answer after three repetitions");
            note(Event::Type::StateChanged);
        } else if (mode == Mode::FT8 && parallel() && !qso.peer.empty()) {
            plan(qso, reply_slot, QsoTransmission::Reply);
        } else {
            plan(qso, std::max(reply_slot, next_slot(now, qso.parity)));
        }
    }

    void schedule_batch(const TxPlan& next)
    {
        for (auto& qso : qsos) {
            if (qso.plan && qso.plan->slot == next.slot) transmitting.push_back(&qso);
        }
        std::sort(transmitting.begin(), transmitting.end(),
                  [](const Qso* left, const Qso* right) { return left->tx_hz < right->tx_hz; });
        std::vector<TxStream> streams;
        streams.reserve(transmitting.size());
        for (const auto* qso : transmitting)
            streams.push_back({static_cast<float>(qso->tx_hz), qso->frame->message});

        auto frame = transmitting.front()->frame;
        if (transmitting.size() > 1) {
            std::vector<int> sum(frame->samples.size());
            for (const auto* qso : transmitting)
                std::transform(sum.begin(), sum.end(), qso->frame->samples.begin(), sum.begin(), std::plus<int>{});

            const auto [low, high] = std::minmax_element(sum.begin(), sum.end());
            const int peak = std::max(-*low, *high);
            const double scale = peak > detail::encoded_peak ? static_cast<double>(detail::encoded_peak) / peak : 1.0;
            auto mixed = std::make_shared<Encoded>(Encoded{frame->message, std::vector<Sample>(sum.size())});
            std::transform(sum.begin(), sum.end(), mixed->samples.begin(),
                           [scale](int sample) { return static_cast<Sample>(std::lround(sample * scale)); });
            frame = std::move(mixed);
        }
        schedule(next, std::move(frame), std::move(streams));
        for (auto* qso : transmitting) qso->plan.reset();
    }

    void missed_slot(Time slot)
    {
        Event event(Event::Type::SlotMissed);
        event.utc = slot;
        event.detail = "Audio and PTT cannot be ready within this slot";
        publish(std::move(event));
    }

    void tick(Time now)
    {
        const auto lead = milliseconds(config.ptt_lead_ms);
        if (qsos.empty() && !scheduled && armed && automatic == AutoMode::CallCQ)
            start_cq(now, std::nullopt);

        for (auto item = qsos.begin(); item != qsos.end();) {
            const auto current = item++;
            advance_qso(current, now);
        }
        // An acknowledgment decoded later in the same slot can free a TX stream.
        answer_pending_calls(clock().first);
        if (handed_off) {
            if ((!audio_started && now > scheduled->latest_audio_start + 100ms) ||
                now > scheduled->ptt_deadline + 60ms) radio_failure("Radio acknowledgement timed out");
            return;
        }
        if (scheduled) {
            if (now + lead > scheduled->latest_audio_start) {
                missed_slot(scheduled->slot);
                if (scheduled_cq())
                    schedule_standalone(next_slot(now, parity(mode, scheduled->slot)), scheduled->frame);
                else finish(Outcome::Timeout, "Freitext-Sendeslot verpasst");
                return;
            }
        } else if (const auto next = next_plan()) {
            if (now + lead > latest_start(*next)) {
                missed_slot(next->slot);
                for (auto& qso : qsos) {
                    if (qso.plan && qso.plan->slot == next->slot)
                        plan(qso, std::max(next->slot + 2 * slot_duration(mode), next_slot(now, qso.parity)));
                }
                return;
            }
            // Let the FT4 decoder finish the RX slot, including contacts that may need a retry.
            const bool waiting_for_ft4_decode = mode == Mode::FT4 && parallel() &&
                last_final < next->slot - slot_duration(mode) && now + lead + ft4_retry_margin < latest_start(*next) &&
                std::any_of(qsos.begin(), qsos.end(), [&](const Qso& qso) {
                    return !qso.peer.empty() && qso.plan && qso.plan->slot == next->slot;
                });
            if (!waiting_for_ft4_decode && now + lead >= next->slot + nominal_start(mode) + next->delay)
                schedule_batch(*next);
        }
        if (scheduled && now + lead >= scheduled->audio_start) {
            queue_action(RadioAction::Type::Transmit, *scheduled);
            handed_off = true;
        }
    }

    void queue_pass(int pass)
    {
        detail::Context context;
        context.own = config.callsign;
        context.tx_hz = tx_offsets.front();
        if (qsos.size() == 1) {
            const auto& qso = qsos.front();
            context.progress = progress(qso.state);
            context.peer = qso.peer;
            context.tx_hz = qso.tx_hz;
            if (qso.rx_hz) context.rx_hz = static_cast<int>(std::lround(*qso.rx_hz));
            context.ap = config.use_ap && !qso.peer.empty();
        }
        auto snapshot = has_signal ? std::make_shared<const detail::Buffer>(rx_audio) : nullptr;
        std::lock_guard lock(jobs_mutex);
        while (!jobs.empty() && jobs.front().slot < rx_slot - slot_duration(mode)) jobs.pop_front();
        jobs.push_back({generation, mode, rx_slot, pass, has_signal, std::move(context), std::move(snapshot)});
        job_ready.notify_one();
    }

    void receive(const AudioBlock& block, Time now)
    {
        const auto period = slot_duration(mode);
        const auto slot_samples = sample_index(Time(period));
        const bool receive_during_tx = decode_during_tx.load(std::memory_order_relaxed);
        auto first = block.first;
        std::size_t used = 0;
        while (used < block.samples.size()) {
            const auto slot = slot_start(mode, sample_time(first));
            const auto offset = first - sample_index(slot);
            const auto count = static_cast<std::size_t>(std::min<std::int64_t>(slot_samples - offset,
                static_cast<std::int64_t>(block.samples.size() - used)));
            const bool tx_slot = (scheduled && handed_off && scheduled->slot == slot) ||
                                 last_tx_slots[parity(mode, slot)] == slot;
            if (slot >= rx_slot && slot + period + 2s >= now && slot <= now + 1s &&
                (receive_during_tx || !tx_slot)) {
                if (rx_slot != slot) {
                    rx_slot = slot;
                    rx_offset = 0;
                    next_pass = 0;
                    rx_audio.fill(0);
                    has_signal = false;
                }
                const auto end = offset + static_cast<std::int64_t>(count);
                auto cursor = std::max(offset, rx_offset);
                const auto passes = mode == Mode::FT4 ? std::size_t{1} : detail::phases.size();
                while (next_pass < passes) {
                    const auto cutoff = mode == Mode::FT4 ? detail::ft4_cutoff : detail::ft8_cutoffs[next_pass];
                    if (cursor < std::min(end, cutoff)) {
                        const auto from = block.samples.begin() + static_cast<std::ptrdiff_t>(used + (cursor - offset));
                        const auto n = std::min(end, cutoff) - cursor;
                        std::copy_n(from, n, rx_audio.begin() + cursor);
                        has_signal |= std::any_of(from, from + n, [](Sample sample) { return sample != 0; });
                        cursor += n;
                    }
                    if (end < cutoff) break;
                    queue_pass(mode == Mode::FT4 ? 21 : detail::phases[next_pass]);
                    ++next_pass;
                }
                rx_offset = std::max(rx_offset, end);
            }
            used += count;
            first += static_cast<std::int64_t>(count);
        }
    }

    void result(Result item)
    {
        std::lock_guard lock(io_mutex);
        if (results.size() >= 1024 && !results.empty()) results.pop_front();
        results.push_back(std::move(item));
        wake.notify_one();
    }

    void decode_loop()
    {
        std::unique_lock<std::mutex> codec_lock;
        Time held_slot = Time::min();
        std::uint64_t held_generation = 0;
        const auto unlock = [&] {
            if (codec_lock.owns_lock()) codec_lock.unlock();
            held_slot = Time::min();
        };
        while (!stop_decode.load()) {
            std::optional<Job> job;
            {
                std::unique_lock lock(jobs_mutex);
                // Retain the RX state only until the end of the current staged slot.
                job_ready.wait_for(lock, 25ms, [&] { return !jobs.empty() || stop_decode.load(); });
                if (stop_decode.load()) break;
                if (!jobs.empty()) {
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
            }
            if (!job) {
                if (held_slot != Time::min() && clock().first > held_slot + 16s) unlock();
                continue;
            }
            const auto& item = *job;
            const bool final = item.pass == 21 || item.pass == 50;
            const bool compatible = held_slot == item.slot && held_generation == item.generation;
            if (!compatible) unlock();
            if (item.signal) {
                const auto period = slot_duration(item.mode);
                const auto deadline = item.slot + (item.pass == 41 ? 13400ms :
                    item.pass == 47 ? 14300ms : period + final_decode_grace);
                if ((final || item.pass == 41 || compatible) &&
                    (clock().first < deadline || (item.pass == 47 && compatible))) {
                    if (!codec_lock.owns_lock()) {
                        codec_lock = std::unique_lock(detail::receive_codec, std::try_to_lock);
                        if (codec_lock.owns_lock()) {
                            held_slot = item.slot;
                            held_generation = item.generation;
                        }
                    }
                    if (codec_lock.owns_lock()) {
                        try {
                            // A busy/missing first stage must still permit a fresh final pass.
                            if (item.pass == 50 && !compatible) {
                                auto reset_options = config.decode;
                                reset_options.depth = 1;
                                detail::decode_pass(item.mode, item.slot, *item.audio, 41, reset_options,
                                    item.context, {}, [](Decode) {});
                            }
                            detail::decode_pass(item.mode, item.slot, *item.audio, item.pass, config.decode,
                                item.context, {Steady::now() + (deadline - clock().first), &stop_decode},
                                [&](Decode row) { result({item.generation, item.slot, item.pass, std::move(row)}); });
                        } catch (...) {
                            // A callback allocation failure must not strand the codec lock.
                            unlock();
                        }
                    }
                }
            }
            if (final) {
                unlock();
                result({item.generation, item.slot, item.pass, {}});
            }
        }
    }

    bool enqueue_control(Control control, bool urgent = false)
    {
        std::lock_guard lock(io_mutex);
        if (stopping.load()) return false;
        if (urgent) commands.clear();
        if (commands.size() >= 128) return false;
        commands.push_back(std::move(control));
        wake.notify_one();
        return true;
    }

    void run()
    {
        auto [last_wall, last_steady] = clock();
        while (!stopping.load()) {
            std::deque<AudioBlock> audio;
            std::optional<std::uint64_t> reset;
            std::deque<Control> incoming;
            std::deque<RadioReport> radio;
            std::deque<Result> decoded;
            {
                std::unique_lock lock(io_mutex);
                wake.wait_for(lock, tick_period, [&] {
                    return stopping.load() || !audio_input.empty() || !commands.empty() ||
                           receive_reset || !reports.empty() || !results.empty();
                });
                audio.swap(audio_input);
                reset = std::exchange(receive_reset, std::nullopt);
                incoming.swap(commands);
                radio.swap(reports);
                decoded.swap(results);
            }
            if (stopping.load()) break;
            const auto [now, monotonic] = clock();
            const auto step = (now - last_wall) - (monotonic - last_steady);
            if (step > 150ms || step < -150ms) {
                armed = false;
                automatic = AutoMode::Off;
                finish(Outcome::ClockChanged, "UTC clock changed");
                last_tx_slots.fill(Time::min());
                flush_rx();
            }
            last_wall = now;
            last_steady = monotonic;

            if (reset) {
                flush_rx();
                Event event(Event::Type::ReceiveReset);
                event.request_id = *reset;
                publish(std::move(event));
            }
            for (auto& cmd : incoming) {
                auto* command = std::get_if<Command>(&cmd);
                const auto id = command ? command->request_id : 0;
                try {
                    if (command) apply(std::move(*command), now);
                    else start_free_text(std::get<std::string>(cmd), now);
                    if (id) {
                        Event event(Event::Type::CommandApplied);
                        event.request_id = id;
                        publish(std::move(event));
                    }
                } catch (const std::exception& e) {
                    Event event(Event::Type::CommandRejected);
                    event.request_id = id;
                    event.detail = e.what();
                    publish(std::move(event));
                }
            }
            for (const auto& report : radio) on_report(report);
            for (const auto& item : decoded) {
                if (item.generation != generation) continue;
                if (item.decode) {
                    try {
                        on_decode(*item.decode, now);
                    } catch (const std::exception& e) {
                        note(Event::Type::CommandRejected, e.what());
                    }
                } else {
                    last_final = std::max(last_final, item.slot);
                }
            }
            try {
                tick(clock().first);
                for (const auto& block : audio) receive(block, now);
            } catch (const std::exception& e) {
                radio_failure(e.what());
            }
            update_tx_timing();
        }
        armed = false;
        automatic = AutoMode::Off;
        finish(Outcome::Aborted, "Transceiver stopped");
        update_tx_timing();
    }
};

Transceiver::Transceiver(Config config)
    : Transceiver(std::move(config), [] { return std::pair{Time::clock::now(), Steady::now()}; }) {}

Transceiver::Transceiver(Config config, ClockReader clock)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(clock))) {}
Transceiver::~Transceiver() = default;

bool Transceiver::reset_receive(std::uint64_t request_id)
{
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load()) return false;
    impl_->audio_input.clear();
    impl_->receive_reset = request_id;
    impl_->wake.notify_one();
    return true;
}

bool Transceiver::submit_audio(std::int64_t first, std::span<const Sample> samples)
{
    if (samples.empty() || samples.size() > static_cast<std::size_t>(sample_rate)) return false;
    const auto now = sample_index(impl_->clock().first);
    if (first < now - 35LL * sample_rate || first > now + 2LL * sample_rate) return false;
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load() || impl_->audio_input.size() >= 128) return false;
    impl_->audio_input.push_back({first, {samples.begin(), samples.end()}});
    impl_->wake.notify_one();
    return true;
}

bool Transceiver::command(Command command)
{
    const bool urgent = command.type == Command::Type::Abort || command.type == Command::Type::DisarmTx;
    return impl_->enqueue_control(std::move(command), urgent);
}

bool Transceiver::send_free_text(std::string_view text)
{
    return impl_->enqueue_control(std::string(text));
}

void Transceiver::set_ignore_qso_replies(bool ignore) noexcept
{
    impl_->ignore_qso_replies.store(ignore);
}

void Transceiver::set_decode_during_tx(bool enabled) noexcept
{
    impl_->decode_during_tx.store(enabled, std::memory_order_relaxed);
}

bool Transceiver::report_radio(RadioReport report)
{
    std::lock_guard lock(impl_->io_mutex);
    if (impl_->stopping.load() || impl_->reports.size() >= 128) return false;
    impl_->reports.push_back(std::move(report));
    impl_->wake.notify_one();
    return true;
}

std::vector<RadioAction> Transceiver::take_radio_actions()
{
    std::lock_guard lock(impl_->io_mutex);
    std::vector<RadioAction> result;
    result.swap(impl_->actions);
    return result;
}

std::vector<Event> Transceiver::take_events()
{
    return take_events_with_timing().first;
}

std::pair<std::vector<Event>, std::optional<TxTiming>> Transceiver::take_events_with_timing()
{
    std::lock_guard lock(impl_->io_mutex);
    std::vector<Event> output(std::make_move_iterator(impl_->events.begin()),
                              std::make_move_iterator(impl_->events.end()));
    impl_->events.clear();
    return {std::move(output), impl_->tx_timing};
}

void Transceiver::stop() { impl_->stop(); }
} // namespace ft8multi

