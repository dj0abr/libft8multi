// SPDX-License-Identifier: GPL-3.0-only
#include <libft8multi/libft8multi.hpp>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;

void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

int main()
try {
    const auto boundary = ft8multi::Time(15s);
    check(ft8multi::slot_start(ft8multi::Mode::FT4, boundary + 9s) == boundary + 7500ms, "FT4 slot");
    check(ft8multi::sample_index(ft8multi::sample_time(12345678911)) == 12345678911, "sample time roundtrip");
    const auto distant = ft8multi::Time(std::chrono::seconds(5'000'000'000LL) + 100ms);
    check(ft8multi::sample_time(ft8multi::sample_index(distant)) == distant, "sample time with large UTC value");
    check(ft8multi::parse_message("CQ DX <K1ABC> FN42").source == "K1ABC", "CQ modifier");
    check(ft8multi::parse_message("K1ABC W9XYZ R-15").kind == ft8multi::Kind::RogerReport, "R+report");
    check(ft8multi::parse_message("K1ABC W9XYZ RR73").kind == ft8multi::Kind::RR73, "RR73 vs locator");
    auto signal = ft8multi::encode(ft8multi::Mode::FT4, "CQ K1ABC FN42");
    auto frame = std::make_shared<const ft8multi::Encoded>(std::move(signal));
    ft8multi::Playback plan{1, boundary, boundary + 300ms, boundary + 400ms, boundary + 5340ms,
                       boundary + 5600ms, ft8multi::Mode::FT4, 1500, frame};
    check(ft8multi::playback_offset(plan, boundary + 350ms) == 600, "late phase offset");
    check(!ft8multi::playback_offset(plan, boundary + 401ms), "expired late start");
    ft8multi::Config config;
    config.callsign = "K1ABC";
    config.locator = "FN42";
    config.mode = ft8multi::Mode::FT4;
    ft8multi::Transceiver engine(config);
    using Type = ft8multi::Command::Type;
    check(engine.command(ft8multi::Command{Type::CallCQ}), "submit unarmed CQ");
    auto await = [&](auto condition, auto timeout) {
        const auto end = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < end) {
            if (condition()) return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    check(await([&] {
        for (auto event : engine.take_events())
            if (event.type == ft8multi::Event::Type::CommandRejected) return true;
        return false;
    }, 1s), "unarmed CQ must be rejected");
    {
        ft8multi::Config receive_config;
        receive_config.adif_log_path.clear();
        ft8multi::Transceiver receiver(receive_config);
        ft8multi::Command arm(Type::ArmTx);
        arm.request_id = 18;
        check(receiver.command(arm), "receive-only arm queue");
        check(await([&] {
            for (const auto& event : receiver.take_events())
                if (event.type == ft8multi::Event::Type::CommandRejected && event.request_id == 18)
                    return !event.armed;
            return false;
        }, 1s), "receive-only mode must reject TX arming");
    }
    check(engine.reset_receive(12), "RX reset enqueue");
    check(await([&] {
        for (const auto& event : engine.take_events())
            if (event.type == ft8multi::Event::Type::ReceiveReset && event.request_id == 12) return true;
        return false;
    }, 1s), "RX reset event");
    check(engine.command(ft8multi::Command{Type::ArmTx}) && engine.command(ft8multi::Command{Type::CallCQ}), "armed CQ");
    std::optional<ft8multi::Playback> tx;
    check(await([&] {
        for (auto action : engine.take_radio_actions()) {
            if (action.type == ft8multi::RadioAction::Type::Transmit) tx = action.tx;
        }
        return tx.has_value();
    }, 9s), "scheduler missed its CQ slot");
    check(tx->frame->message.text == "CQ K1ABC FN42", "scheduled CQ waveform");
    ft8multi::Command abort{Type::Abort};
    abort.request_id = 43;
    check(engine.command(abort), "abort submission");
    check(await([&] {
        for (const auto& event : engine.take_events())
            if (event.type == ft8multi::Event::Type::CommandApplied && event.request_id == 43) return true;
        return false;
    }, 1s), "abort acknowledgement");
    check(await([&] {
        for (auto action : engine.take_radio_actions())
            if (action.type == ft8multi::RadioAction::Type::Cancel && action.tx.id == tx->id) return true;
        return false;
    }, 1s), "abort must cancel the correct PTT/audio transaction");
    check(engine.command(ft8multi::Command{Type::CallCQ}), "schedule again");
    tx.reset();
    check(await([&] {
        for (auto action : engine.take_radio_actions())
            if (action.type == ft8multi::RadioAction::Type::Transmit) tx = action.tx;
        return tx.has_value();
    }, 9s), "schedule after abort");
    engine.stop();
    auto actions = engine.take_radio_actions();
    check(actions.size() == 1 && actions.front().type == ft8multi::RadioAction::Type::Cancel &&
          actions.front().tx.id == tx->id, "shutdown must release outstanding transaction");
    check(!engine.command(ft8multi::Command{Type::ArmTx}), "stopped engine rejects commands");
    std::cout << "UTC timing, late start, command serialization, CQ, abort and stop passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

