// SPDX-License-Identifier: GPL-3.0-only
#include "logbook.hpp"
#include "detail.hpp"

#include <charconv>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ft8multi::detail {
namespace {
using namespace std::chrono;
constexpr auto recent_window = hours(72);

std::optional<Time> adif_utc(std::string_view date, std::string_view time)
{
    if (date.size() != 8 || (time.size() != 4 && time.size() != 6)) return std::nullopt;
    const auto number = [](std::string_view value) {
        if (value.find_first_not_of("0123456789") != std::string_view::npos) return -1;
        int result = 0;
        std::from_chars(value.data(), value.data() + value.size(), result);
        return result;
    };
    const auto y = number(date.substr(0, 4));
    const auto m = number(date.substr(4, 2));
    const auto d = number(date.substr(6, 2));
    const auto h = number(time.substr(0, 2));
    const auto min = number(time.substr(2, 2));
    const auto sec = time.size() == 6 ? number(time.substr(4, 2)) : 0;
    const auto day = year(y) / month(m) / std::chrono::day(d);
    // system_clock uses a signed 64-bit nanosecond count on the target platform.
    if (y < 1900 || y > 2200 || !day.ok() || h < 0 || h > 23 ||
        min < 0 || min > 59 || sec < 0 || sec > 59) return std::nullopt;
    return sys_days(day) + hours(h) + minutes(min) + seconds(sec);
}

struct ImportedQso {
    std::string call, date, time_on, date_off, time_off;

    std::optional<Time> end() const
    {
        const auto start = adif_utc(date, time_on);
        auto off = adif_utc(date_off.empty() ? date : date_off, time_off);
        if (off && start && *off < *start && date_off.empty()) *off += days(1);
        return off ? off : start;
    }

    std::string* field(std::string_view name)
    {
        if (name == "CALL") return &call;
        if (name == "QSO_DATE") return &date;
        if (name == "TIME_ON") return &time_on;
        if (name == "QSO_DATE_OFF") return &date_off;
        if (name == "TIME_OFF") return &time_off;
        return nullptr;
    }
};

void field(std::string& target, std::string_view tag, std::string_view value)
{
    if (value.empty()) return;
    target += '<';
    target += tag;
    target += ':';
    target += std::to_string(value.size());
    target += '>';
    target += value;
}

void add_time(std::string& record, Time utc, std::string_view date_field, std::string_view time_field)
{
    const auto day = floor<days>(utc);
    const year_month_day ymd(day);
    const hh_mm_ss hms(floor<seconds>(utc - day));
    char date[24], time[24];
    std::snprintf(date, sizeof(date), "%04d%02u%02u", int(ymd.year()), unsigned(ymd.month()), unsigned(ymd.day()));
    std::snprintf(time, sizeof(time), "%02d%02d%02d", int(hms.hours().count()),
                  int(hms.minutes().count()), int(hms.seconds().count()));
    field(record, date_field, date);
    field(record, time_field, time);
}

void add_frequency(std::string& row, std::int64_t hz, std::string_view freq_tag, std::string_view band_tag)
{
    if (hz <= 0) return;
    char mhz[32];
    std::snprintf(mhz, sizeof(mhz), "%lld.%06lld", static_cast<long long>(hz / 1000000),
                  static_cast<long long>(hz % 1000000));
    field(row, freq_tag, mhz);
    field(row, band_tag, adif_band(hz));
}

std::string adif_record(const Contact& qso, std::string_view own, std::string_view my_grid,
                        std::string_view prop_mode, std::string_view sat_name)
{
    std::string row;
    field(row, "CALL", qso.call);
    field(row, "STATION_CALLSIGN", own);
    add_time(row, qso.start.value_or(qso.end), "QSO_DATE", "TIME_ON");
    add_time(row, qso.end, "QSO_DATE_OFF", "TIME_OFF");
    field(row, "MODE", qso.mode == Mode::FT4 ? "MFSK" : "FT8");
    if (qso.mode == Mode::FT4) field(row, "SUBMODE", "FT4");
    add_frequency(row, qso.dial_frequency_hz, "FREQ", "BAND");
    add_frequency(row, qso.rx_dial_frequency_hz, "FREQ_RX", "BAND_RX");
    field(row, "PROP_MODE", prop_mode);
    field(row, "SAT_NAME", sat_name);
    field(row, "MY_GRIDSQUARE", my_grid);
    field(row, "GRIDSQUARE", qso.locator);
    field(row, "RST_SENT", qso.sent);
    field(row, "RST_RCVD", qso.received);
    return row + "<EOR>";
}

struct LogFile {
    int fd;
    ~LogFile() { if (fd >= 0) ::close(fd); }
};

void append_record(const std::filesystem::path& path, const std::string& row)
{
    LogFile file{::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666)};
    if (file.fd < 0) throw std::system_error(errno, std::generic_category(), "Opening ADIF log");
    int locked;
    do { locked = ::flock(file.fd, LOCK_EX); } while (locked < 0 && errno == EINTR);
    if (locked < 0) throw std::system_error(errno, std::generic_category(), "Locking ADIF log");

    struct stat info{};
    if (::fstat(file.fd, &info) < 0) throw std::system_error(errno, std::generic_category(), "Checking ADIF log");
    std::string data;
    if (info.st_size == 0) {
        data = "libft8multi QSO log\n<ADIF_VER:5>3.1.8<PROGRAMID:6>libft8multi";
        field(data, "PROGRAMVERSION", LIBFT8MULTI_VERSION);
        data += "<EOH>\n";
    } else {
        data += '\n';
    }
    data += row + '\n';
    const auto rollback = [&](int error, const char* operation) {
        int truncated;
        do { truncated = ::ftruncate(file.fd, info.st_size); } while (truncated < 0 && errno == EINTR);
        if (truncated < 0) throw std::system_error(errno, std::generic_category(), "Restoring ADIF log after write failure");
        throw std::system_error(error, std::generic_category(), operation);
    };
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto count = ::write(file.fd, data.data() + offset, data.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) rollback(count == 0 ? EIO : errno, "Writing ADIF log");
        offset += static_cast<std::size_t>(count);
    }
    int synced;
    do { synced = ::fdatasync(file.fd); } while (synced < 0 && errno == EINTR);
    if (synced < 0) rollback(errno, "Syncing ADIF log");
}
} // namespace

std::string_view adif_band(std::int64_t hz)
{
    struct Band { std::string_view name; double low_mhz, high_mhz; };
    // ADIF 3.1.8 Band enumeration.
    static constexpr Band bands[]{
        {"2190m", .1357, .1378}, {"630m", .472, .479}, {"560m", .501, .504},
        {"160m", 1.8, 2}, {"80m", 3.5, 4}, {"60m", 5.06, 5.45}, {"40m", 7, 7.3},
        {"30m", 10.1, 10.15}, {"20m", 14, 14.35}, {"17m", 18.068, 18.168},
        {"15m", 21, 21.45}, {"12m", 24.890, 24.99}, {"10m", 28, 29.7},
        {"8m", 40, 45}, {"6m", 50, 54}, {"5m", 54.000001, 69.9}, {"4m", 70, 71},
        {"2m", 144, 148}, {"1.25m", 222, 225}, {"70cm", 420, 450}, {"33cm", 902, 928},
        {"23cm", 1240, 1300}, {"13cm", 2300, 2450}, {"9cm", 3300, 3500},
        {"6cm", 5650, 5925}, {"3cm", 10000, 10500}, {"1.25cm", 24000, 24250},
        {"6mm", 47000, 47200}, {"4mm", 75500, 81000}, {"2.5mm", 119980, 123000},
        {"2mm", 134000, 149000}, {"1mm", 241000, 250000}, {"submm", 300000, 7500000}
    };
    const auto mhz = hz / 1000000.0;
    for (const auto& band : bands) {
        if (mhz >= band.low_mhz && mhz <= band.high_mhz) return band.name;
    }
    return {};
}

Logbook::Logbook(const Config& config, Time now, Notify notify_event, Upload upload)
    : path_(config.adif_log_path.empty() ? config.adif_log_path : std::filesystem::absolute(config.adif_log_path)),
      own_(config.callsign), locator_(config.locator), qrz_key_(config.qrz_api_key),
      prop_mode_(config.prop_mode), sat_name_(config.sat_name), notify_(std::move(notify_event)),
      upload_(std::move(upload))
{
    if (path_.empty()) return;
    try {
        load(now);
    } catch (const std::exception& e) {
        notify(Event::Type::LogError, {}, e.what());
    }
    worker_ = std::jthread([this] { run(); });
}

Logbook::~Logbook() { stop(); }

void Logbook::load(Time now)
{
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        if (std::filesystem::exists(path_)) throw std::runtime_error("Cannot read ADIF log");
        return;
    }
    ImportedQso qso;
    for (std::string text, tag; std::getline(input, text, '<') && std::getline(input, tag, '>');) {
        const auto colon = tag.find(':');
        const auto name = canonical(std::string_view(tag).substr(0, colon));
        if (name == "EOH") qso = {};
        if (name == "EOR") {
            const auto call = canonical(qso.call);
            if (auto end = qso.end(); end && *end <= now && now - *end < recent_window && callsign_valid(call)) {
                auto [entry, inserted] = worked_.try_emplace(call, *end);
                if (!inserted) entry->second = std::max(entry->second, *end);
            }
            qso = {};
        }
        if (colon == std::string::npos) continue;

        const auto type = tag.find(':', colon + 1);
        const auto first = tag.data() + colon + 1;
        const auto last = tag.data() + (type == std::string::npos ? tag.size() : type);
        std::streamsize size = 0;
        const auto parsed = std::from_chars(first, last, size);
        if (parsed.ec != std::errc{} || parsed.ptr != last || size < 0 ||
            size == std::numeric_limits<std::streamsize>::max()) continue;
        auto* value = qso.field(name);
        if (value && size <= 32) {
            value->resize(size);
            input.read(value->data(), size);
        } else {
            input.ignore(size);
        }
    }
    if (input.bad()) throw std::runtime_error("Reading ADIF log failed");
}

bool Logbook::worked_recently(const std::string& call, Time now) const
{
    const auto found = worked_.find(call);
    return found != worked_.end() && now >= found->second && now - found->second < recent_window;
}

void Logbook::record(Contact contact)
{
    worked_[contact.call] = contact.end;
    if (path_.empty()) return;
    {
        std::lock_guard lock(mutex_);
        pending_.push_back(std::move(contact));
    }
    ready_.notify_one();
}

void Logbook::notify(Event::Type type, const Contact& contact, std::string detail) const
{
    Event event(type);
    event.utc = contact.end;
    event.mode = contact.mode;
    event.peer = contact.call;
    event.detail = std::move(detail);
    notify_(std::move(event));
}

void Logbook::run()
{
    for (;;) {
        Contact contact;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (pending_.empty()) return;
            contact = std::move(pending_.front());
            pending_.pop_front();
        }
        std::string row;
        try {
            row = adif_record(contact, own_, locator_, prop_mode_, sat_name_);
            append_record(path_, row);
            notify(Event::Type::LogSaved, contact, "ADIF: " + contact.call + " logged");
        } catch (const std::exception& e) {
            notify(Event::Type::LogError, contact, e.what());
            continue;
        }
        if (qrz_key_.empty()) continue;
        try {
            if (adif_band(contact.dial_frequency_hz).empty())
                throw std::runtime_error("QRZ upload requires a dial frequency in an ADIF band");
            upload_(qrz_key_, row);
            notify(Event::Type::QrzUploaded, contact, "QRZ: " + contact.call + " logged");
        } catch (const std::exception& e) {
            notify(Event::Type::QrzError, contact, e.what());
        }
    }
}

void Logbook::stop()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    if (worker_.joinable()) worker_.join();
}
} // namespace ft8multi::detail
