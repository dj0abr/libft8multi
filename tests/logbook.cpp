// SPDX-License-Identifier: GPL-3.0-only
#include "logbook.hpp"
#include "temp_directory.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace std::chrono;
using namespace std::chrono_literals;

namespace {
using ft8multi::detail::Contact;
using ft8multi::detail::Logbook;
using Type = ft8multi::Event::Type;

void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

std::string read(const std::filesystem::path& path)
{
    std::ifstream stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}

void check_adif_and_qrz(const std::filesystem::path& directory)
{
    ft8multi::Config config;
    config.callsign = "K1ABC";
    config.locator = "FN42";
    config.adif_log_path = directory / "qso.adi";
    config.qrz_api_key = "mock&key";
    const ft8multi::Time end = sys_days(2026y / November / 26d) + 12h + 1min;
    const Contact one{"W9XYZ", "EN50", "-09", "-12", end - 1min, end, ft8multi::Mode::FT4, 14080000};
    std::vector<ft8multi::Event> events;
    unsigned uploads = 0;

    auto notify = [&](ft8multi::Event event) { events.push_back(std::move(event)); };
    Logbook book(config, end, notify, [&](std::string_view key, std::string_view adif) {
        check(key == "mock&key", "Wrong QRZ key");
        check(read(config.adif_log_path).find(adif) != std::string::npos, "Upload must follow ADIF save");
        ++uploads;
        if (uploads == 1) ft8multi::detail::check_qrz_reply("COUNT=1&RESULT=OK&LOGID=10\n");
        else ft8multi::detail::check_qrz_reply("RESULT=FAIL&REASON=mock&key");
    });
    book.record(one);
    check(book.worked_recently(one.call, end), "Completed QSO must enter the index immediately");
    check(book.worked_recently(one.call, end + 72h - 1s), "Recent QSO was not found");
    check(!book.worked_recently(one.call, end + 72h), "QSO must expire at 72 hours");

    auto second = one;
    second.call = "PJ4/K1ABC";
    second.mode = ft8multi::Mode::FT8;
    second.dial_frequency_hz = 7074000;
    book.record(second);
    auto unknown_band = one;
    unknown_band.call = "W6LAA";
    unknown_band.dial_frequency_hz = 0;
    book.record(unknown_band);
    book.stop();

    check(uploads == 2, "Expected QRZ uploads only with band information");
    const auto log = read(config.adif_log_path);
    check(log.find("<EOH>") != std::string::npos && log.find("<EOH>") == log.rfind("<EOH>"), "ADIF header must appear once");
    check(log.find("<CALL:5>W9XYZ<STATION_CALLSIGN:5>K1ABC") != std::string::npos, "Missing callsigns");
    check(log.find("<QSO_DATE:8>20261126<TIME_ON:6>120000") != std::string::npos, "Wrong UTC start");
    check(log.find("<QSO_DATE_OFF:8>20261126<TIME_OFF:6>120100") != std::string::npos, "Wrong UTC end");
    check(log.find("<MODE:4>MFSK<SUBMODE:3>FT4<FREQ:9>14.080000<BAND:3>20m") != std::string::npos, "Wrong FT4 fields");
    check(log.find("<MODE:3>FT8<FREQ:8>7.074000<BAND:3>40m") != std::string::npos, "Wrong FT8 fields");
    check(log.find("<MY_GRIDSQUARE:4>FN42<GRIDSQUARE:4>EN50<RST_SENT:3>-09<RST_RCVD:3>-12<EOR>") != std::string::npos,
          "Missing locator or report");
    check(log.find("mock&key") == std::string::npos && std::all_of(events.begin(), events.end(), [](const auto& e) {
        return e.detail.find("mock") == std::string::npos;
    }), "Credentials were exposed");
    check(events.size() == 6 && events[0].type == Type::LogSaved && events[1].type == Type::QrzUploaded &&
          events[2].type == Type::LogSaved && events[3].type == Type::QrzError &&
          events[4].type == Type::LogSaved && events[5].type == Type::QrzError, "Unexpected log or QRZ events");

    config.qrz_api_key.clear();
    Logbook reopened(config, end + 1s, notify, [&](auto, auto) { ++uploads; });
    check(reopened.worked_recently("W9XYZ", end + 1s) && reopened.worked_recently("PJ4/K1ABC", end + 1s),
          "Completed QSOs must survive restart");
    reopened.record(one);
    reopened.stop();
    check(uploads == 2, "QRZ attempted without a key");

    config.adif_log_path = directory / "missing" / "qso.adi";
    config.qrz_api_key = "mock&key";
    Logbook failure(config, end, notify, [&](auto, auto) { ++uploads; });
    failure.record(one);
    failure.stop();
    check(uploads == 2 && events.back().type == Type::LogError, "ADIF failure must be shown before any network request");
}

void check_import(const std::filesystem::path& directory)
{
    ft8multi::Config config;
    config.adif_log_path = directory / "imported.adi";
    const ft8multi::Time now = sys_days(2026y / November / 26d) + 1h;
    std::ofstream(config.adif_log_path)
        << "Imported ADI\n<adif_ver:5>3.1.8<eoh>\n"
        << "<comment:9>has <eor><call:5:S>w9xyz<qso_date:8>20261123<time_on:4>2300<time_off:4>0030<eor>\n"
        << "<call:5>w6laa<qso_date:8>20261123<time_on:4>0000<eor>\n"
        << "<call:5>k1abc<qso_date:8>20261126<time_on:4>0000"; // incomplete record
    Logbook book(config, now, [](auto) {});
    check(book.worked_recently("W9XYZ", now), "Must read case-insensitive ADI, optional types and midnight rollover");
    check(!book.worked_recently("W6LAA", now), "Expired imported QSO was still eligible for the filter");
    check(!book.worked_recently("K1ABC", now), "Incomplete ADIF record was imported");
}
} // namespace

int main()
try {
    TempDirectory directory;
    const auto json = directory.path / "example.json";
    std::ofstream(json) << R"({"callsign":"K1ABC","locator":"FN42","qrz_api_key":"  "})";
    const auto config = ft8multi::Config::load(json);
    check(config.adif_log_path == directory.path / "libft8multi.adi" && config.qrz_api_key.empty(),
          "Default ADIF path or blank key handling is wrong");
    check_adif_and_qrz(directory.path);
    check_import(directory.path);
    check(ft8multi::detail::qrz_form("mock&key", "<CALL:5>W9XYZ<EOR>") ==
          "KEY=mock%26key&ACTION=INSERT&ADIF=%3CCALL%3A5%3EW9XYZ%3CEOR%3E", "Wrong QRZ form data");
    std::cout << "ADIF fields, import, 72-hour window and simulated QRZ uploads passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
