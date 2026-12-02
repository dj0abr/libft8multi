// SPDX-License-Identifier: GPL-3.0-only
#include "detail.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace ft8multi {
namespace {
constexpr int parallel_qso_limit = 3;
constexpr auto parallel_qso_count_error = "max_parallel_qsos must be an integer from 1 to 3";
constexpr auto parallel_tx_limit_error = "parallel_max_tx_hz must be an integer from 300 to 4900";

bool is_report(std::string_view value)
{
    return value.size() == 3 && (value[0] == '+' || value[0] == '-') &&
           value[1] >= '0' && value[1] <= '9' && value[2] >= '0' && value[2] <= '9';
}
std::string unbracket(std::string value)
{
    if (value.size() >= 3 && value.front() == '<' && value.back() == '>')
        return value.substr(1, value.size() - 2);
    return value;
}
} // namespace

std::string detail::canonical(std::string_view text)
{
    std::string result;
    bool pending_space = false;
    for (unsigned char c : text) {
        if (std::isspace(c)) {
            pending_space = !result.empty();
        } else {
            if (pending_space) result += ' ';
            result += static_cast<char>(std::toupper(c));
            pending_space = false;
        }
    }
    return result;
}

bool detail::callsign_valid(std::string_view value)
{
    static const std::regex valid("[A-Z0-9]+(/[A-Z0-9]+){0,2}");
    return value.size() >= 3 && value.size() <= 11 &&
           std::regex_match(value.begin(), value.end(), valid) &&
           value.find_first_of("0123456789") != std::string_view::npos &&
           value.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string_view::npos;
}

bool detail::standard_callsign(std::string_view value)
{
    // The standard 77-bit format has a compact call and an optional /P or /R flag.
    static const std::regex standard("([A-Z]{1,2}|[A-Z][0-9]|[0-9][A-Z])[0-9][A-Z]{1,3}(/P|/R)?");
    return (value.starts_with("QU1RK") || !value.starts_with('Q')) &&
           std::regex_match(value.begin(), value.end(), standard);
}

bool detail::locator_valid(std::string_view value)
{
    static const std::regex valid("[A-R]{2}[0-9]{2}([A-X]{2})?");
    return std::regex_match(value.begin(), value.end(), valid);
}

Message parse_message(std::string_view text)
{
    Message message;
    message.text = detail::canonical(text);
    std::istringstream input(message.text);
    std::vector<std::string> fields;
    for (std::string field; input >> field;) fields.push_back(std::move(field));
    if (fields.size() >= 2 && fields.front() == "CQ") {
        std::size_t index = 1;
        if (fields[index] != "<...>" && !detail::callsign_valid(unbracket(fields[index])) &&
            fields.size() > 2) ++index;
        const auto source = unbracket(fields[index]);
        if (fields[index] == "<...>" || detail::callsign_valid(source)) {
            message.kind = Kind::CQ;
            message.destination = "CQ";
            if (fields[index] != "<...>") message.source = source;
            if (index + 1 < fields.size()) message.value = fields[index + 1];
        }
        return message;
    }
    if (fields.size() < 2) return message;
    auto destination = unbracket(fields[0]);
    auto source = unbracket(fields[1]);
    if ((fields[0] != "<...>" && !detail::callsign_valid(destination)) ||
        (fields[1] != "<...>" && !detail::callsign_valid(source))) return message;
    if (fields[0] != "<...>") message.destination = std::move(destination);
    if (fields[1] != "<...>") message.source = std::move(source);
    if (fields.size() == 2) {
        message.kind = Kind::Calls;
        return message;
    }
    if (fields.size() != 3) return message;
    const auto& value = fields[2];
    if (value == "RR73") message.kind = Kind::RR73;
    else if (value == "RRR") message.kind = Kind::RRR;
    else if (value == "73") message.kind = Kind::SignOff;
    else if (is_report(value)) message.kind = Kind::Report;
    else if (value.starts_with('R') && is_report(std::string_view(value).substr(1)))
        message.kind = Kind::RogerReport;
    else if (detail::locator_valid(value)) message.kind = Kind::Locator;
    else return message;
    message.value = value;
    return message;
}

std::string detail::wire_message(std::string text)
{
    if (text.find_first_of("<>") != std::string::npos) {
        std::istringstream words(text);
        for (std::string word; words >> word;) {
            if (word.find_first_of("<>") != std::string::npos &&
                !callsign_valid(unbracket(word))) throw std::invalid_argument("Invalid hashed callsign");
        }
        return text;
    }

    const auto message = parse_message(text);
    if (message.kind == Kind::CQ) {
        if (!standard_callsign(message.source) && locator_valid(message.value) &&
            text == "CQ " + message.source + " " + message.value) return "CQ " + message.source;
        return text;
    }
    if (message.kind == Kind::Text) return text;

    const bool standard_destination = standard_callsign(message.destination);
    const bool standard_source = standard_callsign(message.source);
    if (standard_destination && standard_source) return text;
    if (!standard_destination && !standard_source)
        throw std::invalid_argument("A standard FT4/FT8 QSO requires one standard callsign");

    // Numerical reports and locators need the special call in the type 1/2 hash.
    // The call-only introduction and acknowledgments use type 4 with the special call in full.
    const bool report_or_locator = message.kind == Kind::Locator || message.kind == Kind::Report ||
                                   message.kind == Kind::RogerReport;
    const bool hash_destination = report_or_locator != standard_destination;
    const auto& call = hash_destination ? message.destination : message.source;
    const auto pos = hash_destination ? 0 : message.destination.size() + 1;
    text.replace(pos, call.size(), "<" + call + ">");
    return text;
}

void detail::validate_mode(Mode mode)
{
    if (mode != Mode::FT4 && mode != Mode::FT8) throw std::invalid_argument("Invalid mode");
}

void detail::validate_decode(DecodeOptions options)
{
    if (options.min_hz < 200 || options.max_hz > 4900 ||
        options.max_hz - options.min_hz < 200 || options.depth < 1 || options.depth > 3)
        throw std::invalid_argument("RX requires 200–4900 Hz, at least 200 Hz wide, depth 1–3");
}

std::vector<int> parallel_tx_offsets(Mode mode, int base_hz, int count, int max_hz)
{
    detail::validate_mode(mode);
    if (count < 1 || count > parallel_qso_limit)
        throw std::invalid_argument(parallel_qso_count_error);
    if (base_hz < 200 || base_hz > 4900)
        throw std::invalid_argument("TX offset must be within 200–4900 Hz");
    if (max_hz < parallel_tx_wrap_hz || max_hz > 4900)
        throw std::invalid_argument(parallel_tx_limit_error);
    if (count == 1) return {base_hz};

    const int spacing = parallel_qso_spacing(mode);
    std::vector<int> offsets;
    offsets.reserve(count);
    int next = base_hz;
    for (int index = 0; index < count; ++index) {
        if (next > max_hz) next = parallel_tx_wrap_hz;
        if (std::ranges::any_of(offsets, [next, spacing](int offset) {
                return std::abs(offset - next) < spacing;
            }))
            throw std::invalid_argument("Parallel TX offsets do not fit in the configured passband");
        offsets.push_back(next);
        next += spacing;
    }
    return offsets;
}

void Config::validate() const
{
    detail::validate_mode(mode);
    detail::validate_decode(decode);
    if ((!callsign.empty() || !locator.empty()) &&
        (!detail::callsign_valid(callsign) || !detail::locator_valid(locator)))
        throw std::invalid_argument("Invalid callsign or Maidenhead locator");
    parallel_tx_offsets(mode, tx_hz, max_parallel_qsos, parallel_max_tx_hz);
    if (max_parallel_qsos > 1 && reply_on_rx_frequency)
        throw std::invalid_argument("Parallel QSOs require fixed TX offsets");
    if (ptt_lead_ms < 0 || ptt_lead_ms > 1000 ||
        ft4_late_ms < 0 || ft4_late_ms > 200 || ft8_late_ms < 0 || ft8_late_ms > 400 ||
        qso_timeout_seconds < 30 || qso_timeout_seconds > 3600)
        throw std::invalid_argument("TX offset, PTT lead or timeout out of range");
    if (dial_frequency_hz < 0 || rx_dial_frequency_hz < 0)
        throw std::invalid_argument("Dial frequencies must be non-negative");
    const auto valid_adif_text = [](const std::string& text) {
        return text.size() <= 32 && std::all_of(text.begin(), text.end(), [](unsigned char c) {
            return c >= 32 && c <= 126 && c != '<' && c != '>';
        });
    };
    if (!valid_adif_text(prop_mode) || !valid_adif_text(sat_name) || (!sat_name.empty() && prop_mode != "SAT"))
        throw std::invalid_argument("Invalid ADIF propagation mode or satellite name");
}

Config Config::load(const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot read configuration: " + path.string());
    const auto json = nlohmann::json::parse(file);
    Config value;
    value.callsign = detail::canonical(json.at("callsign").get<std::string>());
    value.locator = detail::canonical(json.at("locator").get<std::string>());
    const auto mode = json.value("mode", std::string("FT8"));
    if (mode == "FT4") value.mode = Mode::FT4;
    else if (mode != "FT8") throw std::invalid_argument("mode must be FT4 or FT8");
    value.decode.min_hz = json.value("rx_min_hz", value.decode.min_hz);
    value.decode.max_hz = json.value("rx_max_hz", value.decode.max_hz);
    value.decode.depth = json.value("decode_depth", value.decode.depth);
    value.tx_hz = json.value("tx_hz", value.tx_hz);
    if (const auto count = json.find("max_parallel_qsos"); count != json.end()) {
        if (!count->is_number_integer() || *count < 1 || *count > parallel_qso_limit)
            throw std::invalid_argument(parallel_qso_count_error);
        value.max_parallel_qsos = count->get<int>();
    }
    if (const auto ceiling = json.find("parallel_max_tx_hz"); ceiling != json.end()) {
        if (!ceiling->is_number_integer() || *ceiling < parallel_tx_wrap_hz || *ceiling > 4900)
            throw std::invalid_argument(parallel_tx_limit_error);
        value.parallel_max_tx_hz = ceiling->get<int>();
    }
    value.reply_on_rx_frequency = json.value("reply_on_rx_frequency", value.reply_on_rx_frequency);
    value.ptt_lead_ms = json.value("ptt_lead_ms", value.ptt_lead_ms);
    value.ft8_late_ms = json.value("ft8_late_ms", value.ft8_late_ms);
    value.ft4_late_ms = json.value("ft4_late_ms", value.ft4_late_ms);
    value.qso_timeout_seconds = json.value("qso_timeout_seconds", value.qso_timeout_seconds);
    value.use_ap = json.value("use_ap", value.use_ap);
    value.adif_log_path = json.value("adif_log_path", value.adif_log_path.string());
    value.dial_frequency_hz = json.value("dial_frequency_hz", value.dial_frequency_hz);
    value.rx_dial_frequency_hz = json.value("rx_dial_frequency_hz", value.rx_dial_frequency_hz);
    value.prop_mode = detail::canonical(json.value("prop_mode", std::string{}));
    value.sat_name = detail::canonical(json.value("sat_name", std::string{}));
    value.qrz_api_key = json.value("qrz_api_key", std::string{});
    if (const auto first = value.qrz_api_key.find_first_not_of(" \r\n\t"); first != std::string::npos)
        value.qrz_api_key = value.qrz_api_key.substr(first, value.qrz_api_key.find_last_not_of(" \r\n\t") - first + 1);
    else value.qrz_api_key.clear();
    value.validate();
    if (!value.adif_log_path.empty() && value.adif_log_path.is_relative())
        value.adif_log_path = std::filesystem::absolute(path).parent_path() / value.adif_log_path;
    return value;
}
} // namespace ft8multi

