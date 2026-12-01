// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libft8multi/libft8multi.hpp>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace ft8multi::detail {
struct Contact {
    std::string call;
    std::string locator;
    std::string sent;
    std::string received;
    std::optional<Time> start;
    Time end{};
    Mode mode = Mode::FT8;
    std::int64_t dial_frequency_hz = 0;
    std::int64_t rx_dial_frequency_hz = 0;
};

std::string_view adif_band(std::int64_t hz);
std::string qrz_form(std::string_view key, std::string_view record);
void check_qrz_reply(std::string_view body);
void upload_qrz(std::string_view key, std::string_view record);

class Logbook {
public:
    using Notify = std::function<void(Event)>;
    using Upload = std::function<void(std::string_view, std::string_view)>;
    Logbook(const Config& config, Time now, Notify notify, Upload upload = upload_qrz);
    ~Logbook();

    // The scheduler owns the index. The worker handles only queued records.
    bool worked_recently(const std::string& call, Time now) const;
    void record(Contact contact);
    void stop();

private:
    void load(Time now);
    void run();
    void notify(Event::Type type, const Contact& contact, std::string detail) const;

    const std::filesystem::path path_;
    const std::string own_;
    const std::string locator_;
    const std::string qrz_key_;
    const std::string prop_mode_;
    const std::string sat_name_;
    const Notify notify_;
    const Upload upload_;
    std::unordered_map<std::string, Time> worked_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Contact> pending_;
    bool stopping_ = false;
    std::jthread worker_;
};
} // namespace ft8multi::detail
