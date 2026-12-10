// SPDX-License-Identifier: GPL-3.0-only
#include "temp_directory.hpp"
#include <libft8multi/libft8multi.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

using namespace std::chrono;
using namespace std::chrono_literals;

namespace ft8multi::detail {
struct ReplayClock {
    std::atomic<std::int64_t> elapsed_ms{0};
    const Time origin;

    std::unique_ptr<Transceiver> make(Config config)
    {
        return std::unique_ptr<Transceiver>(new Transceiver(std::move(config), [this] {
            const auto elapsed = milliseconds(elapsed_ms.load());
            return std::pair{origin + elapsed, steady_clock::time_point(elapsed)};
        }));
    }

    void advance(Time now)
    {
        const auto step = duration_cast<milliseconds>(now - origin).count();
        if (step < elapsed_ms.load()) throw std::runtime_error("Replay went backwards");
        elapsed_ms.store(step);
    }
};
} // namespace ft8multi::detail

namespace {
using Type = ft8multi::Command::Type;
using EventType = ft8multi::Event::Type;

void check(bool good, std::string message)
{
    if (!good) throw std::runtime_error(std::move(message));
}

struct Replay {
    TempDirectory temp;
    ft8multi::detail::ReplayClock clock;
    const ft8multi::Mode mode;
    const milliseconds period;
    const milliseconds nominal;
    const milliseconds late;
    const milliseconds lead;
    std::unique_ptr<ft8multi::Transceiver> engine;
    std::vector<ft8multi::Event> events;

    explicit Replay(ft8multi::Mode requested, std::string own = "K1ABC",
                    std::filesystem::path log = {}, ft8multi::Time start = ft8multi::Time(12h),
                    milliseconds ptt_lead = 120ms, bool satellite = false, int max_parallel_qsos = 1,
                    int tx_hz = 1500, int parallel_max_tx_hz = 4900, bool reply_on_rx_frequency = false)
        : clock{.origin = start}, mode(requested), period(ft8multi::slot_duration(mode)),
          nominal(mode == ft8multi::Mode::FT4 ? 300ms : 500ms),
          late(mode == ft8multi::Mode::FT4 ? 100ms : 180ms), lead(ptt_lead)
    {
        ft8multi::Config config;
        config.callsign = std::move(own);
        config.locator = "FN42";
        config.mode = mode;
        config.max_parallel_qsos = max_parallel_qsos;
        config.tx_hz = tx_hz;
        config.parallel_max_tx_hz = parallel_max_tx_hz;
        config.reply_on_rx_frequency = reply_on_rx_frequency;
        config.decode = {600, 2600, 2};
        config.ptt_lead_ms = static_cast<int>(lead.count());
        config.dial_frequency_hz = 14074000;
        if (satellite) {
            config.prop_mode = "SAT";
            config.sat_name = "QO-100";
            config.rx_dial_frequency_hz = 10489540000;
        }
        config.adif_log_path = log.empty() ? temp.path / "qso.adi" : std::move(log);
        engine = clock.make(config);
    }

    ft8multi::Time slot(int number) const { return clock.origin + number * period; }

    void cmd(Type type) { check(engine->command(ft8multi::Command{type}), "command queue rejected"); }

    void arm()
    {
        cmd(Type::ArmTx);
        await_event([](const auto& e) { return e.type == EventType::StateChanged && e.armed; }, "Arm");
    }

    ft8multi::Event set_auto(ft8multi::AutoMode mode)
    {
        ft8multi::Command command{Type::SetAuto};
        command.automatic = mode;
        check(engine->command(command), "enqueue auto-mode change");
        return await_event([&](const auto& e) {
            return e.type == EventType::StateChanged && e.automatic == mode;
        }, "auto-mode change");
    }

    template<class Predicate>
    ft8multi::Event await_event(Predicate predicate, const std::string& description)
    {
        const auto deadline = steady_clock::now() + 2s;
        do {
            auto pending = engine->take_events();
            for (auto& e : pending) {
                if ((e.type == EventType::Radio || e.type == EventType::CommandRejected) && !predicate(e))
                    throw std::runtime_error("Engine rejected " + description + ": " + e.detail);
                events.push_back(std::move(e));
            }
            const auto match = std::find_if(events.begin(), events.end(), predicate);
            if (match != events.end()) {
                auto result = std::move(*match);
                events.erase(events.begin(), std::next(match));
                return result;
            }
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error("Timed out waiting for " + description);
    }

    ft8multi::Playback await_tx(int number, ft8multi::Kind kind, bool retry = false)
    {
        clock.advance(slot(number) + nominal - lead + 5ms + (retry ? late - 15ms : 0ms));
        return take_tx(number, kind);
    }

    ft8multi::Playback take_tx(int number, std::optional<ft8multi::Kind> kind = std::nullopt)
    {
        const auto origin = slot(number);
        const auto deadline = steady_clock::now() + 2s;
        do {
            for (const auto& action : engine->take_radio_actions()) {
                if (action.type == ft8multi::RadioAction::Type::Transmit) {
                    check(action.tx.slot == origin, "Transmission missed the next slot");
                    check(!kind || action.tx.frame->message.kind == *kind,
                          "Unexpected TX: " + action.tx.frame->message.text);
                    return action.tx;
                }
            }
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error("No transmit action for slot " + std::to_string(number));
    }

    ft8multi::Message tx(int number, ft8multi::Kind kind, bool retry = false)
    {
        const auto action = await_tx(number, kind, retry);
        complete_tx(action);
        return action.frame->message;
    }

    void start_tx(const ft8multi::Playback& action)
    {
        const auto first_audio = std::max(action.audio_start, clock.origin + milliseconds(clock.elapsed_ms.load()));
        clock.advance(first_audio);
        check(engine->report_radio({action.id, ft8multi::RadioReport::Status::Started,
                                   first_audio, {}}), "TX start report");
        await_event([&](const auto& row) { return row.type == EventType::Tx && row.utc == action.slot; }, "Start TX");
    }

    ft8multi::Event complete_tx(const ft8multi::Playback& action)
    {
        start_tx(action);
        return finish_tx(action);
    }

    ft8multi::Event finish_tx(const ft8multi::Playback& action)
    {
        clock.advance(action.audio_end);
        check(engine->report_radio({action.id, ft8multi::RadioReport::Status::Completed, {}, {}}), "TX completion report");
        const auto kind = action.frame->message.kind;
        const auto completion = await_event([&](const auto& row) {
            if (kind == ft8multi::Kind::Text) return row.type == EventType::FreeTextFinished;
            return row.type == EventType::StateChanged || row.type == EventType::Finished;
        }, "Complete TX");
        if (kind == ft8multi::Kind::SignOff || kind == ft8multi::Kind::Text)
            check(completion.outcome == ft8multi::Outcome::Completed, "Missing transmission completion");
        return completion;
    }

    ft8multi::Decode rx(int number, std::string_view message, std::string_view second = {},
                       int frequency_hz = 1500, int noise_amplitude = 0)
    {
        const auto wave = ft8multi::encode(mode, message, frequency_hz);
        std::vector<ft8multi::Sample> pcm(ft8multi::sample_index(ft8multi::Time(period)));
        auto signal_start = pcm.begin() + ft8multi::sample_index(ft8multi::Time(nominal));
        std::copy(wave.samples.begin(), wave.samples.end(), signal_start);
        if (!second.empty()) {
            const auto other = ft8multi::encode(mode, second, 1950);
            std::transform(wave.samples.begin(), wave.samples.end(), other.samples.begin(), signal_start,
                [](ft8multi::Sample a, ft8multi::Sample b) { return static_cast<ft8multi::Sample>((a + b) / 2); });
        }
        if (noise_amplitude) {
            // Fixed integer noise keeps the measured SNR repeatable across runs.
            std::mt19937 random(3);
            for (auto& sample : pcm) {
                int noise = 0;
                for (int i = 0; i < 4; ++i) noise += static_cast<int>(random() & 1023U) - 512;
                sample = static_cast<ft8multi::Sample>(sample / 24 + noise * noise_amplitude / 1024);
            }
        }
        const auto origin = slot(number);
        const auto cutoff = mode == ft8multi::Mode::FT4 ? 6048ms : 11808ms;
        clock.advance(origin + cutoff);
        const auto begin = ft8multi::sample_index(origin);
        const auto cutoff_samples = ft8multi::sample_index(ft8multi::Time(cutoff));
        for (std::int64_t start = 0; start < cutoff_samples; start += ft8multi::sample_rate) {
            const auto count = std::min<std::int64_t>(ft8multi::sample_rate, cutoff_samples - start);
            check(engine->submit_audio(begin + start, std::span(pcm).subspan(start, count)), "PCM input rejected");
        }
        const auto received = await_event([&](const auto& row) {
            return row.rx && row.rx->slot == origin &&
                   (row.rx->message.text == message || (!second.empty() && row.rx->message.text == second));
        }, std::string(message));
        check(received.rx->pass == (mode == ft8multi::Mode::FT4 ? 21 : 41), "Missing early RX decode");
        if (mode == ft8multi::Mode::FT8) {
            clock.advance(origin + 14400ms);
            for (std::int64_t start = cutoff_samples; start < 172800; start += ft8multi::sample_rate) {
                const auto count = std::min<std::int64_t>(ft8multi::sample_rate, 172800 - start);
                check(engine->submit_audio(begin + start, std::span(pcm).subspan(start, count)), "PCM tail rejected");
            }
        }
        if (!second.empty()) {
            const auto remaining = received.rx->message.text == message ? second : message;
            await_event([&](const auto& row) {
                return row.rx && row.rx->slot == origin && row.rx->message.text == remaining;
            }, std::string(remaining));
        }
        return *received.rx;
    }

    void finished(ft8multi::Outcome outcome)
    {
        const auto at_end = await_event([](const auto& e) {
            return e.type == EventType::Finished;
        }, "QSO result");
        check(at_end.outcome == outcome, "Unexpected QSO outcome: " + at_end.detail);
    }
};

void calling(ft8multi::Mode mode, bool receives_report)
{
    Replay run(mode);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8multi::State::CallingCQ; }, "CQ state");
    run.tx(0, ft8multi::Kind::CQ);
    const auto received = run.rx(1, receives_report ? "K1ABC W9XYZ -12" : "K1ABC W9XYZ EN50");
    const auto reply = run.tx(2, receives_report ? ft8multi::Kind::RogerReport : ft8multi::Kind::Report);
    const auto sent_report = reply.value.substr(receives_report ? 1 : 0);
    check(reply.destination == "W9XYZ" && std::stoi(sent_report) == std::clamp(received.snr_db, -26, 49),
          "CQ reply must address the caller and report the received SNR");
    if (receives_report) {
        run.rx(3, "K1ABC W9XYZ RR73");
        run.tx(4, ft8multi::Kind::SignOff);
    } else {
        run.rx(3, "K1ABC W9XYZ R-12");
        run.tx(4, ft8multi::Kind::RR73);
        run.rx(5, "K1ABC W9XYZ 73");
        run.finished(ft8multi::Outcome::Completed);
    }
    run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "CQ QSO logged");
    std::ifstream input(run.temp.path / "qso.adi");
    const std::string adif{std::istreambuf_iterator<char>(input), {}};
    check(adif.find(mode == ft8multi::Mode::FT4 ? "<TIME_ON:6>120007" : "<TIME_ON:6>120015") != std::string::npos,
          "CQ QSO must start at the caller's RX slot");
    check(adif.find("<RST_SENT:3>" + sent_report) != std::string::npos &&
          adif.find("<RST_RCVD:3>-12") != std::string::npos, "Missing CQ QSO reports");
    check((adif.find("<GRIDSQUARE:4>EN50") != std::string::npos) == !receives_report,
          "CQ QSO must log a locator only when received");
}

void answering(ft8multi::Mode mode, std::string_view acknowledgment = "RR73")
{
    Replay run(mode);
    run.arm();
    ft8multi::Command automatic{Type::SetAuto};
    automatic.automatic = ft8multi::AutoMode::AnswerCQ;
    check(run.engine->command(automatic), "auto-answer queue");
    run.await_event([](const auto& e) { return e.automatic == ft8multi::AutoMode::AnswerCQ; }, "auto-answer state");
    const auto peer = run.rx(0, "CQ W9XYZ EN50", "CQ N0ABC EM00").message.source;
    check(run.tx(1, ft8multi::Kind::Locator).destination == peer, "Answer must go to the first decoded CQ");
    const int frequency_hz = peer == "W9XYZ" ? 1500 : 1950;
    run.rx(2, "K1ABC " + peer + " -10", {}, frequency_hz);
    run.tx(3, ft8multi::Kind::RogerReport);
    run.rx(4, "K1ABC " + peer + " " + std::string(acknowledgment), {}, frequency_hz);
    check(run.tx(5, ft8multi::Kind::SignOff).text == peer + " K1ABC 73", "Sign-off must address the CQ station");
    run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "QSO logged after 73");
}

void snr_filtered_auto_answer(ft8multi::Mode mode, bool direct)
{
    using ft8multi::Kind;
    constexpr auto automatic = ft8multi::AutoMode::AnswerCQMin0Db;
    Replay run(mode);
    run.arm();
    run.set_auto(automatic);
    const auto call = direct ? "K1ABC W9XYZ EN50" : "CQ W9XYZ EN50";
    check(run.rx(0, call, {}, 1500, 1900).snr_db == -1, "Expected a decode just below 0 dB");
    check(run.set_auto(automatic).active_qsos.empty(), "Must skip a call below 0 dB");
    check(run.rx(2, call, {}, 1500, 1680).snr_db == 0, "Expected a decode at exactly 0 dB");
    check(run.tx(3, direct ? Kind::Report : Kind::Locator).destination == "W9XYZ",
          "Must answer a call at exactly 0 dB");
    const auto report = run.rx(4, direct ? "K1ABC W9XYZ R-10" : "K1ABC W9XYZ -10", {}, 1500, 2400);
    check(report.snr_db < 0, "Expected a below-threshold report during the QSO");
    check(run.tx(5, direct ? Kind::RR73 : Kind::RogerReport).destination == "W9XYZ",
          "Must continue an established QSO below 0 dB");
}

void weak_ft4_rrr()
{
    Replay run(ft8multi::Mode::FT4);
    run.arm();
    run.set_auto(ft8multi::AutoMode::AnswerCQ);
    run.rx(0, "CQ W9XYZ EN50");
    run.tx(1, ft8multi::Kind::Locator);
    run.rx(2, "K1ABC W9XYZ -10");
    run.tx(3, ft8multi::Kind::RogerReport);
    const auto acknowledgment = run.rx(4, "K1ABC W9XYZ RRR", {}, 1500, 14250);
    check(acknowledgment.ap == 4, "Weak RRR must be decoded by the RRR AP pass");
    check(run.tx(5, ft8multi::Kind::SignOff).text == "W9XYZ K1ABC 73", "Weak RRR must trigger the final 73");
    run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "QSO logged after weak RRR");
}

void free_text(ft8multi::Mode mode)
{
    Replay run(mode);
    const auto rejected = [&](std::string_view reason) {
        const auto event = run.await_event([](const auto& e) { return e.type == EventType::CommandRejected; }, "rejection");
        check(event.detail.find(reason) != std::string::npos, "Unexpected free-text rejection: " + event.detail);
    };
    check(run.engine->send_free_text("TEST"), "enqueue unarmed text");
    rejected("Enable TX");
    run.arm();
    check(run.engine->send_free_text("ABCDEFGHIJKLMN"), "enqueue oversized text");
    rejected("13 characters");
    check(run.engine->send_free_text("TEST!"), "enqueue unsupported character");
    rejected("allows A-Z");
    check(run.engine->send_free_text("  dj0abr dl1abc  "), "enqueue free text");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::SendingFreeText; }, "free text scheduled");
    check(run.engine->send_free_text("ANOTHER"), "enqueue additional text");
    rejected("already active");

    const auto action = run.await_tx(1, ft8multi::Kind::Text);
    check(action.frame->message.text == "DJ0ABR DL1ABC", "Wrong text on transmit");
    run.complete_tx(action);
    std::vector<ft8multi::Sample> pcm(ft8multi::sample_index(ft8multi::Time(run.period)));
    std::copy(action.frame->samples.begin(), action.frame->samples.end(),
              pcm.begin() + ft8multi::sample_index(ft8multi::Time(run.nominal)));
    const auto decoded = ft8multi::decode(mode, pcm, {600, 2600, 2});
    check(std::any_of(decoded.begin(), decoded.end(), [](const auto& row) {
        return row.message.kind == ft8multi::Kind::Text && row.message.text == "DJ0ABR DL1ABC" &&
               row.message.source.empty() && row.message.destination.empty();
    }), "Type 0.0 reinterpreted as a direct call");

    run.clock.advance(run.slot(2) + 1s);
    check(run.engine->take_radio_actions().empty(), "Free text must not repeat");
    check(run.engine->send_free_text("STOP  73/+-.?"), "enqueue another text");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::SendingFreeText; }, "second free text scheduled");
    const auto cancel = run.await_tx(3, ft8multi::Kind::Text);
    check(cancel.frame->message.text == "STOP  73/+-.?", "Spacing or punctuation was lost");
    run.cmd(Type::Abort);
    const auto aborted = run.await_event([](const auto& e) { return e.type == EventType::FreeTextFinished; }, "aborted text");
    check(aborted.outcome == ft8multi::Outcome::Aborted, "Free text did not abort");
    const auto actions = run.engine->take_radio_actions();
    check(actions.size() == 1 && actions.front().type == ft8multi::RadioAction::Type::Cancel &&
          actions.front().tx.id == cancel.id, "Missing radio cancel");
    run.engine.reset();
    check(!std::filesystem::exists(run.temp.path / "qso.adi"), "Free text must not enter the QSO log");
}

void decode_transmit_slot()
{
    Replay run(ft8multi::Mode::FT4);
    run.engine->set_decode_during_tx(true);
    run.arm();
    run.set_auto(ft8multi::AutoMode::AnswerCQ);
    check(run.engine->send_free_text("TNX 73"), "enqueue full-duplex test transmission");
    run.await_event([](const auto& event) {
        return event.state == ft8multi::State::SendingFreeText;
    }, "full-duplex test transmission scheduled");
    run.tx(1, ft8multi::Kind::Text);

    // FT4 delivers its decode after the one-shot transmission has completed.
    run.rx(1, "TNX 73", "CQ W9XYZ EN50");
    ft8multi::Command tune{Type::SetTxFrequency};
    tune.tx_hz = 1500;
    tune.request_id = 19;
    check(run.engine->command(tune), "enqueue idle TX frequency change");
    run.await_event([](const auto& event) {
        return event.type == EventType::CommandApplied && event.request_id == 19;
    }, "idle after decoding the transmit slot");
    check(!run.engine->take_events_with_timing().second, "Auto CQ reply from a local transmit slot");
}

void direct_answer(ft8multi::Mode mode, std::string_view incoming, bool has_report)
{
    Replay run(mode, "DJ0ABR");
    run.arm();
    ft8multi::Command set{Type::SetAuto};
    set.automatic = ft8multi::AutoMode::AnswerCQ;
    check(run.engine->command(set), "enable direct auto-answer");
    run.await_event([](const auto& e) { return e.automatic == ft8multi::AutoMode::AnswerCQ; }, "auto-answer");

    run.rx(0, "W9XYZ DL1ABC");
    run.rx(2, "DJ0ABR DL1ABC RR73");
    run.rx(4, incoming);
    if (has_report) {
        check(run.tx(5, ft8multi::Kind::RogerReport).destination == "DL1ABC", "Report reply went to wrong station");
        run.rx(6, "DJ0ABR DL1ABC RR73");
        run.tx(7, ft8multi::Kind::SignOff);
    } else {
        check(run.tx(5, ft8multi::Kind::Report).destination == "DL1ABC", "Direct call reply went to wrong station");
        run.rx(6, "DJ0ABR DL1ABC R-12");
        run.tx(7, ft8multi::Kind::RR73);
        run.rx(8, "DJ0ABR DL1ABC 73");
        run.finished(ft8multi::Outcome::Completed);
    }
}

void manual_cq(ft8multi::Mode mode)
{
    Replay run(mode);
    run.arm();
    ft8multi::Command cq{Type::CallCQ};
    cq.tx_parity = 1;
    check(run.engine->command(cq), "enqueue one CQ with odd parity");

    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::CallingCQ;
    }, "manual CQ queued");
    run.clock.advance(run.slot(1) + run.nominal + run.late);
    run.await_event([](const auto& e) { return e.type == EventType::SlotMissed; }, "first manual CQ slot missed");
    const auto completion = run.complete_tx(run.await_tx(3, ft8multi::Kind::CQ));
    check(completion.state == ft8multi::State::Receiving && completion.armed &&
          completion.automatic == ft8multi::AutoMode::Off, "Manual CQ must return to RX after one transmission");

    const auto next = run.slot(5) + run.nominal - 115ms;
    run.clock.advance(next);
    run.cmd(Type::ArmTx);
    const auto idle = run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.utc == next;
    }, "manual CQ next transmit slot");
    check(idle.state == ft8multi::State::Receiving && run.engine->take_radio_actions().empty(),
          "Manual CQ repeated without an answer");
}

void manual_direct_answer(ft8multi::Mode mode)
{
    Replay run(mode, "DJ0ABR");
    run.arm();
    run.cmd(Type::CallCQ);
    run.tx(0, ft8multi::Kind::CQ);

    auto selected = run.rx(1, "DJ0ABR R8LCA MO27");
    selected.snr_db = 20;
    const auto next = run.slot(2) + run.nominal - 115ms;
    run.clock.advance(next);
    run.cmd(Type::ArmTx);
    const auto idle = run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.utc == next;
    }, "manual CQ response slot");
    check(idle.state == ft8multi::State::Receiving && run.engine->take_radio_actions().empty(),
          "A response to manual CQ must wait for operator selection");

    ft8multi::Command start{Type::StartQso};
    start.peer = "R8LCA";
    start.selected = std::move(selected);
    check(run.engine->command(start), "enqueue selected reply to manual CQ");

    check(run.tx(2, ft8multi::Kind::Report).text == "R8LCA DJ0ABR +20",
          "Manual reply must use the SNR of the selected directed call");
    run.rx(3, "DJ0ABR R8LCA R-12");
    run.tx(4, ft8multi::Kind::RR73);
    run.rx(5, "DJ0ABR R8LCA 73");
    run.finished(ft8multi::Outcome::Completed);
}

void manual_selected_reply(ft8multi::Mode mode, std::string_view incoming, ft8multi::Kind kind,
                           std::string_view expected)
{
    Replay run(mode, "DJ0ABR");
    run.arm();
    auto selected = run.rx(0, incoming);
    selected.snr_db = -8;
    ft8multi::Command start(Type::StartQso);
    start.peer = selected.message.source;
    start.selected = selected;
    check(run.engine->command(start), "enqueue clicked decode");

    const auto reply = run.tx(1, kind);
    check(reply.text == expected, "Wrong reply to clicked decode: " + std::string(incoming));
    if (kind == ft8multi::Kind::RogerReport) {
        run.rx(2, "DJ0ABR DL1ABC RR73");
        run.tx(3, ft8multi::Kind::SignOff);
    } else if (kind == ft8multi::Kind::RR73) {
        run.rx(2, "DJ0ABR DL1ABC 73");
        run.finished(ft8multi::Outcome::Completed);
    }
    if (kind != ft8multi::Kind::Locator)
        run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "QSO from a clicked decode logged");
}

void call_from_old_decode(ft8multi::Mode mode, bool reply_on_rx_frequency)
{
    const ft8multi::Time received(12h + 25min + 30s);
    Replay run(mode, "DJ0ABR", {}, received, 120ms, false, 1, 1500, 4900, reply_on_rx_frequency);
    run.arm();
    run.clock.advance(received + 58s);

    ft8multi::Command start{Type::StartQso};
    start.peer = "RD4AAK";
    ft8multi::Decode selected;
    selected.mode = mode;
    selected.slot = received;
    selected.message = ft8multi::parse_message("DJ0ABR RD4AAK -05");
    selected.snr_db = -4;
    selected.frequency_hz = 1104.6f;
    start.selected = selected;
    check(run.engine->command(start), "enqueue call from an older decode");
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::WaitingForReport;
    }, "fresh exchange with the station from the old decode");

    const auto first = mode == ft8multi::Mode::FT4 ? 9 : 5;
    const auto playback = run.await_tx(first, ft8multi::Kind::Locator);
    check(playback.frame->message.destination == "RD4AAK",
          "Call must use the first available slot opposite to the selected decode");
    check(playback.frequency_hz == (reply_on_rx_frequency ? 1105 : 1500),
          "Fresh exchange must use the configured offset policy for the selected decode");
}

void reply_on_receive_offset(ft8multi::Mode mode)
{
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 1, 1500, 4900, true);
    run.arm();
    run.set_auto(ft8multi::AutoMode::AnswerCQ);

    // The frequency estimate can lie outside the decoder's nominal search range.
    const auto outside = run.rx(0, "CQ W9XYZ EN50", {}, 596);
    check(std::lround(outside.frequency_hz) < 600, "Expected an offset below the configured range");
    ft8multi::Command start(Type::StartQso);
    start.selected = outside;
    start.request_id = 1;
    check(run.engine->command(start), "enqueue clicked decode outside the offset range");
    const auto rejected = run.await_event([](const auto& event) {
        return event.type == EventType::CommandRejected && event.request_id == 1;
    }, "out-of-range selection rejected");
    check(rejected.detail == "Selected receive offset is outside the configured TX range" &&
          rejected.state == ft8multi::State::Receiving && rejected.armed &&
          rejected.automatic == ft8multi::AutoMode::AnswerCQ,
          "An unusable RX offset must leave auto-answer ready for the next CQ");

    const auto cq = run.rx(1, "CQ W6LAA CM87", {}, 1800);
    const auto playback = run.await_tx(2, ft8multi::Kind::Locator);
    const auto offset = std::lround(cq.frequency_hz);
    check(playback.frame->message.destination == "W6LAA" && playback.frequency_hz == offset,
          "Auto-answer must transmit at the rounded CQ offset");
    run.complete_tx(playback);
    run.rx(3, "K1ABC W6LAA -12", {}, 1820);
    check(run.await_tx(4, ft8multi::Kind::RogerReport).frequency_hz == offset,
          "Later replies must keep the original QSO offset");
}

void own_cq_uses_configured_offset(ft8multi::Mode mode)
{
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 1, 1500, 4900, true);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    const auto cq = run.await_tx(0, ft8multi::Kind::CQ);
    check(cq.frequency_hz == 1500, "Our own CQ must use the configured TX offset");
    run.complete_tx(cq);
    const auto answer = run.rx(1, "K1ABC W9XYZ EN50", {}, 1800);
    check(run.await_tx(2, ft8multi::Kind::Report).frequency_hz == std::lround(answer.frequency_hz),
          "A report to a station that answered our CQ uses the RX offset");
}

void learn_hash(ft8multi::Mode mode)
{
    // An unknown hash stays unresolved until the receiver decodes a full call.
    const std::string special = mode == ft8multi::Mode::FT4 ? "HB9TEST2026" : "DL2026XYZ";
    const std::string standard = mode == ft8multi::Mode::FT4 ? "K7ZOU" : "N7QST";
    const auto start = mode == ft8multi::Mode::FT4 ? 3600 : 6000;
    const auto samples = ft8multi::sample_index(ft8multi::Time(ft8multi::slot_duration(mode)));
    const auto decode_message = [&](const ft8multi::Encoded& frame, std::string_view text) {
        std::vector<ft8multi::Sample> audio(samples);
        std::copy(frame.samples.begin(), frame.samples.end(), audio.begin() + start);
        const auto rows = ft8multi::decode(mode, audio, {600, 2600, 2});
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.message.text == text; });
        check(it != rows.end(), "Expected hash decode: " + std::string(text));
        return it->message;
    };

    const auto report = ft8multi::encode(mode, standard + " " + special + " -12");
    check(report.message.text == standard + " <" + special + "> -12", "Report must hash the special call");
    const auto unknown = decode_message(report, standard + " <...> -12");
    check(unknown.kind == ft8multi::Kind::Report && unknown.source.empty() && unknown.destination == standard,
          "Unknown hash hid the report or was treated as a callsign");
    const auto cq = ft8multi::encode(mode, "CQ " + special + " FN42");
    check(cq.message.text == "CQ " + special, "Special CQ must introduce the full call");
    decode_message(cq, cq.message.text);
    check(decode_message(report, report.message.text).source == special, "22-bit lookup did not resolve learned call");

    const auto closing = ft8multi::encode(mode, special + " " + standard + " 73");
    check(closing.message.text == special + " <" + standard + "> 73", "73 must use the 12-bit hash");
    const auto unknown_closing = decode_message(closing, special + " <...> 73");
    check(unknown_closing.source.empty() && unknown_closing.destination == special, "Guessed a 12-bit hash");
    const auto normal_cq = ft8multi::encode(mode, "CQ " + standard + " FN42");
    decode_message(normal_cq, normal_cq.message.text);
    check(decode_message(closing, closing.message.text).source == standard, "12-bit lookup did not resolve learned call");
}

void special_calling(ft8multi::Mode mode, const std::string& own)
{
    Replay run(mode, own);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8multi::State::CallingCQ; }, "special CQ");
    check(run.tx(0, ft8multi::Kind::CQ).text == "CQ " + own, "Special CQ transmitted a shortened call");
    run.rx(1, "<" + own + "> W9XYZ EN50");
    check(run.tx(2, ft8multi::Kind::Report).text.starts_with("W9XYZ <" + own + "> "), "Own special call must be hashed in a report");
    run.rx(3, "<" + own + "> W9XYZ R-12");
    check(run.tx(4, ft8multi::Kind::RR73).text == "<W9XYZ> " + own + " RR73", "Special CQ must sign with full call");
    run.rx(5, own + " <W9XYZ> 73");
    run.finished(ft8multi::Outcome::Completed);
}

void special_answering(ft8multi::Mode mode, const std::string& own)
{
    Replay run(mode, own);
    run.arm();
    ft8multi::Command automatic{Type::SetAuto};
    automatic.automatic = ft8multi::AutoMode::AnswerCQ;
    check(run.engine->command(automatic), "auto-answer queue");
    run.await_event([](const auto& e) { return e.automatic == ft8multi::AutoMode::AnswerCQ; }, "auto-answer state");
    run.rx(0, "CQ W9XYZ EN50");
    check(run.tx(1, ft8multi::Kind::Calls).text == "<W9XYZ> " + own, "Initial reply must advertise full special call");
    run.rx(2, "<" + own + "> W9XYZ -10");
    check(run.tx(3, ft8multi::Kind::RogerReport).text.starts_with("W9XYZ <" + own + "> R"), "R+report must hash the special call");
    run.rx(4, own + " <W9XYZ> RR73");
    check(run.tx(5, ft8multi::Kind::SignOff).text == "<W9XYZ> " + own + " 73", "Special 73 must use type 4");
}

void standard_calling_special_peer(ft8multi::Mode mode, const std::string& peer)
{
    Replay run(mode);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8multi::State::CallingCQ; }, "standard CQ");
    run.tx(0, ft8multi::Kind::CQ);
    run.rx(1, "<K1ABC> " + peer);
    check(run.tx(2, ft8multi::Kind::Report).text.starts_with("<" + peer + "> K1ABC "), "Call-only answer must elicit a report");
    run.rx(3, "K1ABC <" + peer + "> R-12");
    check(run.tx(4, ft8multi::Kind::RR73).text == peer + " <K1ABC> RR73", "Type-4 RR73 addressed to peer");
    run.rx(5, "<K1ABC> " + peer + " 73");
    run.finished(ft8multi::Outcome::Completed);
}

void dial_special_peer(ft8multi::Mode mode)
{
    const std::string peer = mode == ft8multi::Mode::FT4 ? "DL2026CQ" : "HB9TEST2025";
    Replay run(mode);
    run.arm();
    ft8multi::Command command{Type::StartQso};
    command.peer = peer;
    check(run.engine->command(command), "direct call queue");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::WaitingForReport; }, "direct call state");
    check(run.tx(0, ft8multi::Kind::Locator).text == "<" + peer + "> K1ABC FN42", "Direct call must preserve the special call");
    run.rx(1, "K1ABC <" + peer + "> -10");
    run.tx(2, ft8multi::Kind::RogerReport);
}

void timeout_with_replies(ft8multi::Mode mode)
{
    Replay run(mode);
    run.arm();
    run.engine->set_ignore_qso_replies(true);
    ft8multi::Command start{Type::StartQso};
    start.peer = "W9XYZ";
    check(run.engine->command(start), "timeout test start");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::WaitingForReport; }, "waiting for report");
    const auto initial = run.tx(0, ft8multi::Kind::Locator);
    for (int retry = 1; retry <= 3; ++retry) {
        run.rx(2 * retry - 1, "K1ABC W9XYZ -12");
        check(run.tx(2 * retry, ft8multi::Kind::Locator, true).text == initial.text,
              "A discarded reply changed the repeated message");
    }
    run.rx(7, "K1ABC W9XYZ -12");
    run.clock.advance(run.slot(8) + run.nominal);
    run.finished(ft8multi::Outcome::Timeout);
    check(run.engine->take_radio_actions().empty(), "Timeout test sent more than three repeats");

    // With the test switched off, a new QSO accepts reports again.
    run.engine->set_ignore_qso_replies(false);
    run.clock.advance(run.slot(8) + 1s);
    start.peer = "W6LAA";
    check(run.engine->command(start), "start after timeout test");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::WaitingForReport; }, "waiting after timeout test");
    run.tx(9, ft8multi::Kind::Locator);
    run.rx(10, "K1ABC W6LAA -12");
    run.tx(11, ft8multi::Kind::RogerReport);
    run.engine.reset();
    check(!std::filesystem::exists(run.temp.path / "qso.adi"), "Timeout and abort must not enter the ADIF log");
}

void logged_auto_reply(ft8multi::Mode mode)
{
    const auto enable = [](Replay& run) {
        run.arm();
        ft8multi::Command set{Type::SetAuto};
        set.automatic = ft8multi::AutoMode::AnswerCQ;
        check(run.engine->command(set), "enable auto-answer");
        run.await_event([](const auto& e) { return e.automatic == ft8multi::AutoMode::AnswerCQ; }, "auto-answer");
    };

    TempDirectory temp;
    const auto path = temp.path / "shared.adi";
    {
        Replay run(mode, "K1ABC", path, ft8multi::Time(12h), 120ms, true);
        ft8multi::Command dial{Type::SetDialFrequency};
        dial.dial_frequency_hz = 2400040000;
        dial.rx_dial_frequency_hz = 10489541000;
        check(run.engine->command(dial), "set QO-100 uplink and downlink");
        enable(run);
        run.rx(0, "CQ W9XYZ EN50");
        run.tx(1, ft8multi::Kind::Locator);
        run.rx(2, "K1ABC W9XYZ -10");
        run.tx(3, ft8multi::Kind::RogerReport);
        run.rx(4, "K1ABC W9XYZ RR73");
        run.tx(5, ft8multi::Kind::SignOff);
        const auto saved = run.await_event([](const auto& e) { return e.type == EventType::LogSaved; }, "ADIF save");
        check(saved.peer == "W9XYZ", "Logged the wrong station");
        std::ifstream input(path);
        const std::string adif{std::istreambuf_iterator<char>(input), {}};
        check(adif.find("<CALL:5>W9XYZ") != std::string::npos &&
              adif.find("<FREQ:11>2400.040000<BAND:4>13cm<FREQ_RX:12>10489.541000<BAND_RX:3>3cm") != std::string::npos &&
              adif.find("<PROP_MODE:3>SAT<SAT_NAME:6>QO-100") != std::string::npos &&
              adif.find("<GRIDSQUARE:4>EN50") != std::string::npos &&
              adif.find("<RST_RCVD:3>-10") != std::string::npos, "ADIF lacks actual QSO data");

        const auto recent = run.rx(6, "CQ W9XYZ EN50", "CQ W6LAA DM04");
        check(recent.message.source == "W9XYZ" && recent.worked_recently == true, "Recent CQ must be marked");
        check(run.tx(7, ft8multi::Kind::Locator).destination == "W6LAA", "Must skip the recent call within the same slot");
    }
    {
        Replay restarted(mode, "K1ABC", path, ft8multi::Time(13h));
        enable(restarted);
        check(restarted.rx(0, "CQ W9XYZ EN50", "CQ W6LAA DM04").message.source == "W9XYZ", "Expected recent call first after restart");
        check(restarted.tx(1, ft8multi::Kind::Locator).destination == "W6LAA", "Must skip logged station after restart");
    }
    {
        Replay directed(mode, "K1ABC", path, ft8multi::Time(13h));
        enable(directed);
        directed.rx(0, "K1ABC W9XYZ");
        check(directed.tx(1, ft8multi::Kind::Report).destination == "W9XYZ",
              "The CQ history filter must allow a direct call");
    }
    {
        constexpr auto automatic = ft8multi::AutoMode::AnswerCQMin0Db;
        Replay filtered(mode, "K1ABC", path, ft8multi::Time(13h));
        filtered.arm();
        filtered.set_auto(automatic);
        for (const auto& [slot, call] : {std::pair{0, "K1ABC W9XYZ EN50"}, std::pair{2, "CQ W9XYZ EN50"}}) {
            check(filtered.rx(slot, call).snr_db >= 0, "Expected a strong call from the logged station");
            check(filtered.set_auto(automatic).active_qsos.empty(),
                  "Must skip a recently logged station even at 0 dB or better");
        }
    }
    {
        Replay aged(mode, "K1ABC", path, ft8multi::Time(12h + days(4)));
        aged.arm();
        aged.set_auto(ft8multi::AutoMode::AnswerCQMin0Db);
        aged.rx(0, "CQ W9XYZ EN50");
        check(aged.tx(1, ft8multi::Kind::Locator).destination == "W9XYZ", "Station should be eligible again after 72 hours");
    }
    {
        Replay manual(mode, "K1ABC", path, ft8multi::Time(13h));
        manual.arm();
        ft8multi::Command start{Type::StartQso};
        start.peer = "W9XYZ";
        check(manual.engine->command(start), "manual call");
        manual.await_event([](const auto& e) { return e.state == ft8multi::State::WaitingForReport; }, "manually called partner");
        check(manual.tx(0, ft8multi::Kind::Locator).destination == "W9XYZ", "Log filter must apply only to auto-answer");
    }
}

ft8multi::Decode late_ft8_rx(Replay& run, int number, std::string_view message, milliseconds arrival)
{
    const auto origin = run.slot(number);
    const auto wave = ft8multi::encode(run.mode, message, 1500);
    constexpr std::size_t final_cutoff = 172800;
    std::vector<ft8multi::Sample> pcm(final_cutoff);
    std::copy(wave.samples.begin(), wave.samples.end(),
              pcm.begin() + ft8multi::sample_index(ft8multi::Time(run.nominal)));

    run.clock.advance(run.slot(number + 1) + arrival);
    const auto begin = ft8multi::sample_index(origin);
    for (std::size_t offset = 0; offset < pcm.size(); offset += ft8multi::sample_rate) {
        const auto count = std::min<std::size_t>(ft8multi::sample_rate, pcm.size() - offset);
        check(run.engine->submit_audio(begin + offset, std::span(pcm).subspan(offset, count)),
              "late PCM input rejected");
    }
    const auto row = run.await_event([&](const auto& e) {
        return e.rx && e.utc == origin && e.rx->message.text == message;
    }, std::string(message));
    check(row.rx->pass == 50, "late message should have been decoded in the final pass");
    return *row.rx;
}

ft8multi::Playback take_late_ft8_reply(Replay& run, int number, ft8multi::Kind kind, milliseconds arrival = 700ms)
{
    run.clock.advance(run.slot(number) + arrival + 20ms);
    const auto reply = run.take_tx(number, kind);
    check(reply.audio_start > run.slot(number) + run.nominal + run.late, "must move the waveform after a late decode");
    check(reply.latest_audio_start <= run.slot(number) + run.nominal + 1s && reply.ptt_deadline <= run.slot(number + 1),
          "late reply must stay in its own slot and within the allowed delay");
    check(ft8multi::playback_offset(reply, reply.audio_start) == 0 &&
          ft8multi::sample_index(ft8multi::Time(reply.audio_end - reply.audio_start)) ==
              static_cast<std::int64_t>(reply.frame->samples.size()), "late reply must preserve the full waveform");
    return reply;
}

void late_ft8_auto_answer(std::string_view message, ft8multi::Kind kind, ft8multi::State state)
{
    Replay run(ft8multi::Mode::FT8, "K1ABC", {}, ft8multi::Time(12h), 280ms);
    run.arm();
    run.set_auto(ft8multi::AutoMode::AnswerCQ);

    constexpr auto arrival = 800ms;
    late_ft8_rx(run, 0, message, arrival);
    run.await_event([&](const auto& e) {
        return e.type == EventType::StateChanged && e.state == state;
    }, "automatic reply to a late FT8 decode");
    const auto reply = take_late_ft8_reply(run, 1, kind, arrival);
    check(reply.frame->message.destination == "W9XYZ", "late automatic reply selected the wrong station");
    run.complete_tx(reply);
}

void late_ft8_report()
{
    Replay run(ft8multi::Mode::FT8);
    run.arm();
    ft8multi::Command start(Type::StartQso);
    start.peer = "W9XYZ";
    check(run.engine->command(start), "late report QSO queue");
    run.await_event([](const auto& e) { return e.state == ft8multi::State::WaitingForReport; }, "initial QSO state");
    run.tx(0, ft8multi::Kind::Locator);

    // The complete receive slot reaches the decoder after the immediate TX window.
    late_ft8_rx(run, 1, "K1ABC W9XYZ -12", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::WaitingForAcknowledgment;
    }, "late report advancing to acknowledgment");
    const auto response = take_late_ft8_reply(run, 2, ft8multi::Kind::RogerReport);
    check(response.frame->message.destination == "W9XYZ", "late response addressed to the wrong station");
    run.complete_tx(response);
}

void ft8_start_r_report(Replay& run)
{
    run.arm();
    ft8multi::Command start(Type::StartQso);
    start.peer = "RV3DBK";
    ft8multi::Decode selected;
    selected.mode = ft8multi::Mode::FT8;
    selected.slot = run.slot(0);
    selected.message = ft8multi::parse_message("DJ0ABR RV3DBK -01");
    selected.snr_db = -5;
    selected.frequency_hz = 1500;
    start.selected = selected;
    check(run.engine->command(start), "R-report QSO queue");
    check(run.tx(1, ft8multi::Kind::RogerReport).text == "RV3DBK DJ0ABR R-05", "R-report sent to wrong station");
}

void ft8_ack_replaces_retry()
{
    Replay run(ft8multi::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);

    // The first RX slot yields no decode and the immediate repeat is skipped.
    // The peer repeats RR73 in the following RX slot while a retry is pending.
    run.rx(4, "DJ0ABR RV3DBK RR73");
    check(run.tx(5, ft8multi::Kind::SignOff).text == "RV3DBK DJ0ABR 73", "77-bit sign-off after repeated RR73");
}

void ft8_late_ack_same_slot(std::string_view acknowledgment)
{
    Replay run(ft8multi::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);

    late_ft8_rx(run, 2, "DJ0ABR RV3DBK " + std::string(acknowledgment), 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::Closing;
    }, "late acknowledgment advancing to sign-off");
    run.complete_tx(take_late_ft8_reply(run, 3, ft8multi::Kind::SignOff));
}

void ft8_ack_during_retry()
{
    Replay run(ft8multi::Mode::FT8, "DJ0ABR");
    ft8_start_r_report(run);
    const auto repeat = run.await_tx(5, ft8multi::Kind::RogerReport);
    run.start_tx(repeat);

    late_ft8_rx(run, 4, "DJ0ABR RV3DBK RR73", 550ms);
    check(run.engine->take_radio_actions().empty(), "do not overlap the started R-report");
    run.finish_tx(repeat);
    check(run.tx(7, ft8multi::Kind::SignOff).text == "RV3DBK DJ0ABR 73", "late acknowledgment must survive the retry");
}

void late_ft8_cq_exchange()
{
    Replay run(ft8multi::Mode::FT8);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.tx(0, ft8multi::Kind::CQ);

    // The response to CQ appears in the next RX slot after a planned retry missed its window.
    late_ft8_rx(run, 3, "K1ABC W9XYZ EN50", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::WaitingForRogerReport;
    }, "late CQ response selecting a QSO partner");
    const auto report = take_late_ft8_reply(run, 4, ft8multi::Kind::Report);
    check(report.frame->message.destination == "W9XYZ", "late CQ response must replace CQ retry");
    run.complete_tx(report);

    late_ft8_rx(run, 5, "K1ABC W9XYZ R-12", 700ms);
    run.await_event([](const auto& e) {
        return e.type == EventType::StateChanged && e.state == ft8multi::State::Closing;
    }, "late R+report advancing to RR73");
    run.complete_tx(take_late_ft8_reply(run, 6, ft8multi::Kind::RR73));
    late_ft8_rx(run, 7, "K1ABC W9XYZ 73", 700ms);
    run.finished(ft8multi::Outcome::Completed);
}

void timeout()
{
    Replay run(ft8multi::Mode::FT4);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.await_event([](const auto& e) { return e.state == ft8multi::State::CallingCQ; }, "CQ state");
    run.tx(0, ft8multi::Kind::CQ);
    for (const auto number : {2, 4, 6}) run.tx(number, ft8multi::Kind::CQ, true);
    run.clock.advance(run.slot(8) + 300ms);
    run.finished(ft8multi::Outcome::Timeout);
    check(run.engine->take_radio_actions().empty(), "Unexpected fourth retry");
    run.tx(9, ft8multi::Kind::CQ);
    const auto idle = run.set_auto(ft8multi::AutoMode::Off);
    check(idle.state == ft8multi::State::Receiving && idle.armed,
          "Disabling automatic CQ must stop a pending retry and preserve TX authorization");
}

void cq_timing(ft8multi::Mode mode)
{
    Replay run(mode);
    const auto await_timing = [&](std::optional<ft8multi::TxTiming> expected, const char* description) {
        const auto deadline = steady_clock::now() + 2s;
        do {
            auto [pending, timing] = run.engine->take_events_with_timing();
            for (auto& event : pending) {
                check(event.type != EventType::Radio && event.type != EventType::CommandRejected,
                      event.detail);
                run.events.push_back(std::move(event));
            }
            if (timing == expected) return;
            std::this_thread::sleep_for(2ms);
        } while (steady_clock::now() < deadline);
        throw std::runtime_error(description);
    };

    run.arm();
    await_timing(std::nullopt, "No TX timing when armed and idle");
    run.set_auto(ft8multi::AutoMode::CallCQ);
    await_timing(ft8multi::TxTiming{run.slot(0) + run.nominal, true}, "Initial CQ is planned");
    const auto tx = run.await_tx(0, ft8multi::Kind::CQ);
    await_timing(ft8multi::TxTiming{tx.audio_start, true}, "Handoff preserves the planned audio start");
    run.start_tx(tx);
    await_timing(std::nullopt, "No countdown while on air");
    run.finish_tx(tx);
    await_timing(ft8multi::TxTiming{run.slot(2) + run.nominal, false}, "Earliest CQ retry while decoding");

    const bool ft8 = mode == ft8multi::Mode::FT8;
    run.clock.advance(run.slot(2) + (ft8 ? 1120ms : run.nominal + run.late - run.lead - 10ms));
    await_timing(ft8multi::TxTiming{run.slot(ft8 ? 4 : 2) + run.nominal, true},
                 "Planned CQ retry follows the scheduler after the decode deadline");
    run.cmd(Type::Abort);
    run.finished(ft8multi::Outcome::Aborted);
    await_timing(std::nullopt, "Abort clears the countdown");
}
using PeerMessage = std::pair<std::string_view, int>;

std::vector<ft8multi::Decode> receive_parallel(Replay& run, int number, std::initializer_list<PeerMessage> messages)
{
    const auto origin = run.slot(number);
    const auto start = ft8multi::sample_index(ft8multi::Time(run.nominal));
    const auto cutoff = run.mode == ft8multi::Mode::FT4 ? 6048ms : 14400ms;
    const auto count = ft8multi::sample_index(ft8multi::Time(cutoff));
    std::vector<ft8multi::Sample> pcm(count);
    std::set<std::string> pending;
    for (const auto& [message, frequency] : messages) {
        const auto wave = ft8multi::encode(run.mode, message, frequency);
        for (std::size_t sample = 0; sample < wave.samples.size(); ++sample)
            pcm[start + sample] += wave.samples[sample] / static_cast<int>(messages.size());
        pending.emplace(message);
    }

    run.clock.advance(origin + cutoff);
    const auto first = ft8multi::sample_index(origin);
    for (std::int64_t offset = 0; offset < count; offset += ft8multi::sample_rate) {
        const auto length = std::min<std::int64_t>(ft8multi::sample_rate, count - offset);
        check(run.engine->submit_audio(first + offset, std::span(pcm).subspan(offset, length)), "Parallel RX rejected");
    }
    std::vector<ft8multi::Decode> received;
    run.await_event([&](const auto& event) {
        if (event.rx && event.rx->slot == origin && pending.erase(event.rx->message.text))
            received.push_back(*event.rx);
        return pending.empty();
    }, "all input messages from slot " + std::to_string(number));
    return received;
}

ft8multi::Playback take_parallel(Replay& run, int slot, std::size_t count,
                                 std::optional<ft8multi::DecodeOptions> decode_options = {})
{
    std::optional<ft8multi::Playback> action;
    const bool ft4 = run.mode == ft8multi::Mode::FT4;
    const auto first = ft4 ? run.nominal - run.lead + 5ms : 1105ms;
    const auto last = ft4 ? run.nominal + run.late - run.lead : 1375ms;
    for (auto elapsed = first; !action && elapsed <= last; elapsed += 5ms) {
        run.clock.advance(run.slot(slot) + elapsed);
        std::this_thread::sleep_for(6ms);
        for (const auto& queued : run.engine->take_radio_actions()) {
            check(!action && queued.type == ft8multi::RadioAction::Type::Transmit,
                  "Parallel streams require exactly one radio action");
            action = queued.tx;
        }
    }
    check(action && action->slot == run.slot(slot), "No parallel transmit action for slot " + std::to_string(slot));
    const auto& tx = *action;
    check(tx.streams.size() == count, "Expected " + std::to_string(count) + " streams in slot " +
          std::to_string(slot) + ", got " + std::to_string(tx.streams.size()));
    check(run.engine->take_radio_actions().empty(), "Parallel streams require exactly one radio action");
    check(std::all_of(tx.frame->samples.begin(), tx.frame->samples.end(),
              [](ft8multi::Sample sample) { return std::abs(static_cast<int>(sample)) <= 22000; }),
          "Mixed signal exceeds the single-frame peak");
    std::vector<ft8multi::Sample> pcm(ft8multi::sample_index(ft8multi::Time(run.period)));
    const auto start = ft8multi::sample_index(ft8multi::Time(tx.audio_start - tx.slot));
    std::copy(tx.frame->samples.begin(), tx.frame->samples.end(), pcm.begin() + start);
    const auto options = decode_options.value_or(ft4 ? ft8multi::DecodeOptions{} : ft8multi::DecodeOptions{1000, 2000, 3});
    const auto decoded = ft8multi::decode(run.mode, pcm, options, tx.slot);
    std::string observed;
    for (const auto& row : decoded)
        observed += " [" + row.message.text + " at " + std::to_string(row.frequency_hz) + "]";
    for (const auto& stream : tx.streams) {
        check(std::any_of(decoded.begin(), decoded.end(), [&](const auto& row) {
            return row.message.text == stream.message.text && std::abs(row.frequency_hz - stream.frequency_hz) < 3;
        }), "Could not decode mixed stream " + stream.message.text + " at " + std::to_string(stream.frequency_hz) +
            "; decoded:" + observed);
    }
    return tx;
}

void complete_parallel(Replay& run, const ft8multi::Playback& tx)
{
    run.clock.advance(tx.audio_start);
    check(run.engine->report_radio({tx.id, ft8multi::RadioReport::Status::Started, tx.audio_start, {}}), "TX start report");
    std::set<std::string> pending;
    for (const auto& stream : tx.streams) pending.insert(stream.message.destination);
    run.await_event([&](const auto& event) {
        if (event.type == EventType::Tx && event.utc == tx.slot && event.tx) {
            check(event.peer == event.tx->destination, "TX event is associated with the wrong QSO");
            pending.erase(event.peer);
        }
        return pending.empty();
    }, "one TX event per stream");
    run.clock.advance(tx.audio_end);
    check(run.engine->report_radio({tx.id, ft8multi::RadioReport::Status::Completed, {}, {}}), "TX completion report");
}

void parallel_config()
{
    TempDirectory temp;
    const auto path = temp.path / "config.json";
    const auto load = [&](std::string_view properties) {
        {
            std::ofstream config(path);
            config << R"({"callsign":"K1ABC","locator":"FN42",)" << properties << '}';
        }
        return ft8multi::Config::load(path);
    };
    check(load(R"("tx_hz":1500)").max_parallel_qsos == 1, "Single-QSO configuration must remain the default");
    check(load(R"("tx_hz":1500,"max_parallel_qsos":3)").max_parallel_qsos == 3, "Parallel QSO limit was not loaded");
    check(load(R"("mode":"FT4","tx_hz":1500,"max_parallel_qsos":3)").max_parallel_qsos == 3,
          "FT4 must support three parallel QSOs");
    check(load(R"("mode":"FT4","tx_hz":4650,"max_parallel_qsos":2)").max_parallel_qsos == 2,
          "Parallel FT4 configuration was not loaded");
    const auto follow_rx = load(R"("max_parallel_qsos":3,"reply_on_rx_frequency":true)");
    check(follow_rx.max_parallel_qsos == 3 && follow_rx.reply_on_rx_frequency,
          "Parallel QSO configuration must allow receive offsets");
    for (const auto* invalid : {R"("max_parallel_qsos":0)", R"("max_parallel_qsos":2.5)",
                                R"("mode":"FT4","tx_hz":1500,"max_parallel_qsos":4)",
                                R"("mode":"FT8","tx_hz":1500,"max_parallel_qsos":4)",
                                R"("parallel_max_tx_hz":299)",
                                R"("mode":"FT4","tx_hz":650,"parallel_max_tx_hz":700,"max_parallel_qsos":3)"}) {
        try {
            load(invalid);
        } catch (const std::invalid_argument&) {
            continue;
        }
        throw std::runtime_error(std::string("Invalid parallel configuration accepted: ") + invalid);
    }
    const auto wrapped = load(R"("mode":"FT4","tx_hz":2800,"parallel_max_tx_hz":2830,"max_parallel_qsos":3)");
    check(wrapped.parallel_max_tx_hz == 2830, "Parallel TX ceiling was not loaded");
    check(ft8multi::parallel_tx_offsets(wrapped.mode, wrapped.tx_hz, wrapped.max_parallel_qsos,
                                      wrapped.parallel_max_tx_hz) == std::vector{2800, 300, 550},
          "Parallel offsets must wrap to 300 Hz in assignment order");
    check(ft8multi::parallel_tx_offsets(ft8multi::Mode::FT8, 2780, 3, 2830) == std::vector{2780, 2830, 300},
          "The highest offset must be usable");
    check(ft8multi::parallel_tx_offsets(ft8multi::Mode::FT4, 3000, 3, 2830) == std::vector{300, 550, 800},
          "Parallel TX must wrap even when the first offset is too high");
    check(ft8multi::parallel_tx_offsets(ft8multi::Mode::FT4, 3000, 1, 2830) == std::vector{3000},
          "Single-QSO TX must use the configured offset");
    for (auto mode : {ft8multi::Mode::FT4, ft8multi::Mode::FT8}) {
        ft8multi::Config config;
        config.mode = mode;
        config.tx_hz = 1500;
        config.max_parallel_qsos = 3;
        config.validate();
        config.max_parallel_qsos = 4;
        try {
            config.validate();
        } catch (const std::invalid_argument&) {
            continue;
        }
        throw std::runtime_error("Config::validate accepted four parallel QSOs");
    }
}

void parallel_cq(ft8multi::Mode mode)
{
    using ft8multi::Kind;
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    const auto cq = run.await_tx(0, Kind::CQ);
    check(cq.streams.size() == 1, "The initial CQ must use a single stream");
    run.complete_tx(cq);
    receive_parallel(run, 1, {{"K1ABC W9XYZ EN50", 900}, {"K1ABC N0ABC -12", 1350}, {"K1ABC K9XYZ EN52", 1950}});
    run.await_event([](const auto& event) {
        return event.type == EventType::StateChanged && event.active_qsos.size() == 3;
    }, "three active QSO states");
    const auto reports = take_parallel(run, 2, 3);
    for (std::size_t index = 0; index < reports.streams.size(); ++index) {
        const auto& stream = reports.streams[index];
        const int spacing = mode == ft8multi::Mode::FT4 ? 250 : 50;
        check(stream.frequency_hz == 1500 + spacing * index, "Wrong QSO offset grid");
        check(stream.message.kind == (stream.message.destination == "N0ABC" ? Kind::RogerReport : Kind::Report),
              "Wrong initial report for " + stream.message.destination);
    }
    complete_parallel(run, reports);

    receive_parallel(run, 3, {{"K1ABC W9XYZ R-11", 900}, {"K1ABC N0ABC RR73", 1350}});
    const auto closing = take_parallel(run, 4, 3);
    for (std::size_t index = 0; index < closing.streams.size(); ++index) {
        const auto& before = reports.streams[index];
        const auto& after = closing.streams[index];
        check(after.message.destination == before.message.destination && after.frequency_hz == before.frequency_hz,
              "Station moved to a different offset during its QSO");
        if (after.message.destination == "K9XYZ")
            check(after.message.text == before.message.text, "Missing independent retry");
        else
            check(after.message.kind == (after.message.destination == "N0ABC" ? Kind::SignOff : Kind::RR73),
                  "The other QSOs did not advance independently");
    }
    complete_parallel(run, closing);

    receive_parallel(run, 5, {{"K1ABC W9XYZ 73", 900}, {"K1ABC K9XYZ R-17", 1950}});
    const auto last = take_parallel(run, 6, 1);
    check(last.streams.front().message.text == "K9XYZ K1ABC RR73", "Only the remaining QSO should transmit");
    const auto previous = std::find_if(closing.streams.begin(), closing.streams.end(),
        [](const auto& stream) { return stream.message.destination == "K9XYZ"; });
    check(last.frequency_hz == previous->frequency_hz, "Remaining QSO moved after an offset was freed");
    complete_parallel(run, last);

    receive_parallel(run, 7, {{"K1ABC K9XYZ 73", 1950}});
    run.await_event([](const auto& event) {
        return event.type == EventType::LogSaved && event.peer == "K9XYZ";
    }, "last QSO logged");
    std::ifstream input(run.temp.path / "qso.adi");
    const std::string adif{std::istreambuf_iterator<char>(input), {}};
    for (const auto* peer : {"W9XYZ", "N0ABC", "K9XYZ"}) {
        const auto marker = std::string("<CALL:5>") + peer;
        const auto first = adif.find(marker);
        check(first != std::string::npos && adif.find(marker, first + marker.size()) == std::string::npos,
              "Expected exactly one log entry for " + std::string(peer));
    }
}

void parallel_wrap(ft8multi::Mode mode)
{
    using ft8multi::Kind;
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3, 2800, 2830);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    const auto cq = run.await_tx(0, Kind::CQ);
    check(cq.frequency_hz == 2800, "Initial CQ must use the first offset");
    run.complete_tx(cq);
    receive_parallel(run, 1, {{"K1ABC W9XYZ EN50", 900}, {"K1ABC N0ABC -12", 1350}, {"K1ABC K9XYZ EN52", 1950}});
    const auto active = run.await_event([](const auto& event) {
        return event.type == EventType::StateChanged && event.active_qsos.size() == 3;
    }, "three active QSOs across the TX passband");
    const int next = 300 + ft8multi::parallel_qso_spacing(mode);
    check(active.active_qsos[0].tx_hz == 2800 && active.active_qsos[1].tx_hz == 300 &&
          active.active_qsos[2].tx_hz == next, "Wrapped slots must keep admission order");
    const auto tx = take_parallel(run, 2, 3, ft8multi::DecodeOptions{200, 3200, 3});
    check(tx.streams[0].frequency_hz == 300 && tx.streams[1].frequency_hz == next &&
          tx.streams[2].frequency_hz == 2800, "Transmitted streams must use the wrapped offsets");
    complete_parallel(run, tx);
}

void parallel_capacity_and_abort(ft8multi::Mode mode)
{
    using ft8multi::Kind;
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 2);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    run.tx(0, Kind::CQ);
    receive_parallel(run, 1, {{"K1ABC W9XYZ EN50", 900}, {"K1ABC N0ABC EN51", 1350}, {"K1ABC K9XYZ EN52", 1950}});
    const auto tx = take_parallel(run, 2, 2);
    run.start_tx(tx);
    run.cmd(Type::Abort);
    std::set<std::string> pending;
    for (const auto& stream : tx.streams) pending.insert(stream.message.destination);
    run.await_event([&](const auto& event) {
        if (event.type == EventType::Finished && event.outcome == ft8multi::Outcome::Aborted)
            pending.erase(event.peer);
        return pending.empty();
    }, "both contacts aborted");
    const auto actions = run.engine->take_radio_actions();
    check(actions.size() == 1 && actions.front().type == ft8multi::RadioAction::Type::Cancel &&
              actions.front().tx.id == tx.id, "Abort must cancel the shared playback once");
}

void check_receive_offsets(const ft8multi::Playback& reply, const std::vector<ft8multi::Decode>& received)
{
    for (const auto& stream : reply.streams) {
        const auto row = std::find_if(received.begin(), received.end(), [&](const auto& decode) {
            return decode.message.source == stream.message.destination;
        });
        check(row != received.end() && stream.frequency_hz == std::lround(row->frequency_hz),
              "Every QSO must use its own rounded receive offset");
    }
}

void parallel_receive_offsets(ft8multi::Mode mode)
{
    using ft8multi::Kind;
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3, 1500, 2100, true);
    run.arm();
    run.set_auto(ft8multi::AutoMode::AnswerCQ);

    const auto spacing = ft8multi::parallel_qso_spacing(mode);
    const auto cqs = receive_parallel(run, 0, {
        {"CQ W9XYZ EN50", 1090}, {"CQ N0ABC EN51", 1090 + spacing - 5},
        {"CQ K9XYZ EN52", 1900}, {"CQ W6LAA CM87", 2380}});
    const auto replies = take_parallel(run, 1, 2);
    const auto& low = replies.streams[0];
    const auto& high = replies.streams[1];
    check((low.message.destination == "W9XYZ" || low.message.destination == "N0ABC") &&
          high.message.destination == "K9XYZ",
          "Auto-answer must skip the colliding CQ and the CQ above the parallel TX ceiling");
    check_receive_offsets(replies, cqs);

    complete_parallel(run, replies);
    const std::string first_report = "K1ABC " + low.message.destination + " -12";
    const std::string second_report = "K1ABC " + high.message.destination + " -08";
    receive_parallel(run, 2, {{first_report, static_cast<int>(low.frequency_hz) + 15},
                             {second_report, static_cast<int>(high.frequency_hz) - 15}});
    const auto rogers = take_parallel(run, 3, 2);
    for (std::size_t index = 0; index < rogers.streams.size(); ++index) {
        const auto& before = replies.streams[index];
        const auto& after = rogers.streams[index];
        check(after.message.kind == Kind::RogerReport && after.message.destination == before.message.destination &&
              after.frequency_hz == before.frequency_hz,
              "A station moving on receive must keep its original transmit offset during the QSO");
    }
}

void parallel_auto_refill(ft8multi::Mode mode, ft8multi::AutoMode automatic, bool reply_on_rx_frequency)
{
    using ft8multi::Kind;
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3, 1500, 2100, reply_on_rx_frequency);
    run.arm();
    run.set_auto(automatic);
    receive_parallel(run, 0, {
        {"K1ABC W9XYZ EN50", 1050}, {"CQ N0ABC EN51", 1500}, {"CQ K9XYZ EN52", 1950}});
    const auto initial = take_parallel(run, 1, 3);
    complete_parallel(run, initial);

    receive_parallel(run, 2, {{"K1ABC W9XYZ R-11", 1050}, {"K1ABC N0ABC -12", 1500}});
    const auto closing = take_parallel(run, 3, 3);
    complete_parallel(run, closing);

    const auto call = reply_on_rx_frequency ? "CQ W6LAA DM04" : "K1ABC W6LAA DM04";
    const auto decoded = receive_parallel(run, 4, {
        {call, 1200}, {"K1ABC K9XYZ -17", 1950}, {"K1ABC W9XYZ 73", 1050}});
    const auto replacement = take_parallel(run, 5, 3);
    const auto stream_for = [](const auto& playback, std::string_view peer) -> const ft8multi::TxStream& {
        const auto stream = std::find_if(playback.streams.begin(), playback.streams.end(),
            [&](const auto& stream) { return stream.message.destination == peer; });
        check(stream != playback.streams.end(), "Missing parallel TX stream for " + std::string(peer));
        return *stream;
    };
    const auto& new_contact = stream_for(replacement, "W6LAA");
    check(new_contact.message.kind == (reply_on_rx_frequency ? Kind::Locator : Kind::Report),
          "The free stream must carry the new automatic reply");
    if (reply_on_rx_frequency) {
        const auto row = std::find_if(decoded.begin(), decoded.end(),
            [](const auto& row) { return row.message.source == "W6LAA"; });
        check(row != decoded.end() && new_contact.frequency_hz == std::lround(row->frequency_hz),
              "The new contact must use its receive offset");
    } else {
        check(new_contact.frequency_hz == stream_for(initial, "W9XYZ").frequency_hz,
              "The new contact must reuse the freed fixed offset");
    }
    for (const auto* peer : {"N0ABC", "K9XYZ"}) {
        check(stream_for(replacement, peer).frequency_hz == stream_for(initial, peer).frequency_hz,
              "Existing contacts must keep their offsets while a free place is refilled");
    }
}

void own_parallel_cq_uses_receive_offsets(ft8multi::Mode mode)
{
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3, 1500, 2100, true);
    run.arm();
    run.set_auto(ft8multi::AutoMode::CallCQ);
    const auto cq = run.await_tx(0, ft8multi::Kind::CQ);
    check(cq.streams.size() == 1 && cq.frequency_hz == 1500, "Own CQ uses one stream at the configured offset");
    run.complete_tx(cq);

    const auto calls = receive_parallel(run, 1, {
        {"K1ABC W9XYZ EN50", 1100}, {"K1ABC K9XYZ EN52", 1900}, {"K1ABC W6LAA CM87", 2380}});
    const auto reply = take_parallel(run, 2, 2);
    check(reply.streams[0].message.destination == "W9XYZ" && reply.streams[1].message.destination == "K9XYZ",
          "Own CQ must only accept callers within the parallel TX range");
    check_receive_offsets(reply, calls);
}

void manual_parallel_receive_offsets(ft8multi::Mode mode)
{
    Replay run(mode, "K1ABC", {}, ft8multi::Time(12h), 120ms, false, 3, 1500, 2100, true);
    run.arm();
    run.clock.advance(run.slot(1) - 1500ms);

    const auto click = [&](std::uint64_t id, std::string_view message, float offset, std::string_view error = {}) {
        ft8multi::Decode row;
        row.mode = mode;
        row.slot = run.slot(0);
        row.message = ft8multi::parse_message(message);
        row.frequency_hz = offset;
        ft8multi::Command command{Type::StartQso};
        command.request_id = id;
        command.selected = std::move(row);
        check(run.engine->command(command), "enqueue clicked CQ");
        const auto result = run.await_event([&](const auto& event) {
            return event.request_id == id &&
                event.type == (error.empty() ? EventType::CommandApplied : EventType::CommandRejected);
        }, "result of clicked CQ " + std::string(message));
        if (!error.empty()) check(result.detail == error, "Unexpected rejection for clicked CQ");
    };

    const int spacing = ft8multi::parallel_qso_spacing(mode);
    const int occupied = 1500 + spacing / 2;
    click(1, "CQ W9XYZ EN50", occupied + 0.4f);
    click(2, "CQ N0ABC EN51", occupied + spacing - 1, "Receive offset is too close to an active QSO");
    click(3, "CQ W6LAA CM87", 2150, "Selected receive offset is outside the configured TX range");
    click(4, "CQ K9XYZ EN52", 1120.6f);

    // A caller without a decode still needs a free slot in the configured offset grid.
    ft8multi::Command unselected{Type::StartQso};
    unselected.peer = "K7ZOU";
    unselected.request_id = 5;
    check(run.engine->command(unselected), "enqueue call without a selected decode");
    run.await_event([](const auto& event) {
        return event.request_id == 5 && event.type == EventType::CommandApplied;
    }, "call without a decode joined the current batch");
    const auto playback = take_parallel(run, 1, 3);
    check(playback.streams[0].message.destination == "K9XYZ" && playback.streams[0].frequency_hz == 1121 &&
          playback.streams[1].message.destination == "W9XYZ" && playback.streams[1].frequency_hz == occupied &&
          playback.streams[2].message.destination == "K7ZOU" && playback.streams[2].frequency_hz == 1500 + 2 * spacing,
          "Manual contacts must retain selected offsets and skip occupied grid slots");
}

} // namespace

int main(int argc, char** argv)
try {
    if (argc == 2 && std::string_view(argv[1]) == "--parallel") {
        parallel_config();
        for (auto mode : {ft8multi::Mode::FT4, ft8multi::Mode::FT8}) {
            parallel_cq(mode);
            parallel_wrap(mode);
            parallel_capacity_and_abort(mode);
            parallel_receive_offsets(mode);
            parallel_auto_refill(mode, ft8multi::AutoMode::AnswerCQ, false);
            parallel_auto_refill(mode, ft8multi::AutoMode::AnswerCQMin0Db, true);
            own_parallel_cq_uses_receive_offsets(mode);
            manual_parallel_receive_offsets(mode);
        }
        std::cout << "Parallel FT4/FT8 exchanges, fixed and receive offsets, audio, ADIF, capacity and abort passed\n";
        return 0;
    }
    for (auto mode : {ft8multi::Mode::FT4, ft8multi::Mode::FT8}) {
        manual_cq(mode);
        cq_timing(mode);
        calling(mode, false);
        calling(mode, true);
        answering(mode);
        answering(mode, "RRR");
        direct_answer(mode, "DJ0ABR DL1ABC", false);
        direct_answer(mode, "DJ0ABR DL1ABC JO43", false);
        direct_answer(mode, "DJ0ABR DL1ABC -12", true);
        manual_direct_answer(mode);
        manual_selected_reply(mode, "CQ DL1ABC JO43", ft8multi::Kind::Locator, "DL1ABC DJ0ABR FN42");
        manual_selected_reply(mode, "DJ0ABR DL1ABC -12", ft8multi::Kind::RogerReport, "DL1ABC DJ0ABR R-08");
        manual_selected_reply(mode, "DJ0ABR DL1ABC RRR", ft8multi::Kind::SignOff, "DL1ABC DJ0ABR 73");
        manual_selected_reply(mode, "DJ0ABR DL1ABC RR73", ft8multi::Kind::SignOff, "DL1ABC DJ0ABR 73");
        manual_selected_reply(mode, "DJ0ABR DL1ABC R-12", ft8multi::Kind::RR73, "DL1ABC DJ0ABR RR73");
        manual_selected_reply(mode, "W9XYZ DL1ABC RRR", ft8multi::Kind::Locator, "DL1ABC DJ0ABR FN42");
        call_from_old_decode(mode, false);
        call_from_old_decode(mode, true);
        reply_on_receive_offset(mode);
        own_cq_uses_configured_offset(mode);
        free_text(mode);
        std::cout << "FT" << static_cast<int>(mode) << " one-slot free text passed\n";
        std::cout << "FT" << static_cast<int>(mode) << " directed calls passed\n";
        std::cout << "FT" << static_cast<int>(mode) << " calling and answering the first of two CQs in the next slots passed\n";
        learn_hash(mode);
        const std::string special = mode == ft8multi::Mode::FT4 ? "PJ4/K1ABC" : "YW18FIFA";
        special_calling(mode, special);
        special_answering(mode, special);
        // Offline decoding clears the active own/peer context.
        ft8multi::decode(mode, std::vector<ft8multi::Sample>(ft8multi::sample_index(ft8multi::Time(ft8multi::slot_duration(mode)))));
        standard_calling_special_peer(mode, mode == ft8multi::Mode::FT4 ? "K9XYZ/3" : "DL2026HAM");
        dial_special_peer(mode);
        std::cout << "FT" << static_cast<int>(mode) << " hash learning and nonstandard QSOs passed\n";
        timeout_with_replies(mode);
        std::cout << "FT" << static_cast<int>(mode) << " ignored replies, timed out and accepted replies after turning the test off\n";
    }
    for (auto mode : {ft8multi::Mode::FT4, ft8multi::Mode::FT8}) {
        logged_auto_reply(mode);
        snr_filtered_auto_answer(mode, false);
        snr_filtered_auto_answer(mode, true);
    }
    std::cout << "ADIF history and 0 dB auto-answer filters passed in both modes\n";
    decode_transmit_slot();
    std::cout << "Full-duplex decoding published the transmit slot without triggering an automatic reply\n";
    ft8_ack_replaces_retry();
    ft8_late_ack_same_slot("RR73");
    ft8_late_ack_same_slot("RRR");
    ft8_ack_during_retry();
    std::cout << "Late FT8 acknowledgments advanced to 73\n";
    weak_ft4_rrr();
    std::cout << "Weak FT4 RRR decoded with AP and triggered the final 73\n";
    late_ft8_auto_answer("CQ W9XYZ EN50", ft8multi::Kind::Locator, ft8multi::State::WaitingForReport);
    late_ft8_auto_answer("K1ABC W9XYZ EN50", ft8multi::Kind::Report, ft8multi::State::WaitingForRogerReport);
    late_ft8_report();
    late_ft8_cq_exchange();
    std::cout << "Late FT8 replies advanced the full exchange and preserved their waveforms\n";
    timeout();
    std::cout << "Automatic CQ retry limit, restart and return to RX passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

