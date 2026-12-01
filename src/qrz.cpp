// SPDX-License-Identifier: GPL-3.0-only
#include "logbook.hpp"

#include <curl/curl.h>

#include <stdexcept>

namespace ft8multi::detail {
namespace {
std::string escape_form(std::string_view value)
{
    constexpr std::string_view plain = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~";
    constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    for (unsigned char c : value) {
        if (plain.find(c) != std::string_view::npos) {
            output += static_cast<char>(c);
        } else {
            output += '%';
            output += hex[c >> 4];
            output += hex[c & 15];
        }
    }
    return output;
}

std::size_t read_reply(char* data, std::size_t size, std::size_t count, void* context) noexcept
{
    auto& reply = *static_cast<std::string*>(context);
    const auto length = size * count;
    if (length > 16384 - reply.size()) return 0;
    try {
        reply.append(data, length);
        return length;
    } catch (...) {
        return 0;
    }
}
} // namespace

std::string qrz_form(std::string_view key, std::string_view record)
{
    return "KEY=" + escape_form(key) + "&ACTION=INSERT&ADIF=" + escape_form(record);
}

void check_qrz_reply(std::string_view body)
{
    while (!body.empty()) {
        const auto separator = body.find('&');
        auto part = body.substr(0, separator);
        if (const auto last = part.find_last_not_of(" \r\n\t"); last != std::string_view::npos)
            part = part.substr(0, last + 1);
        if (part == "RESULT=OK") return;
        if (part == "RESULT=AUTH") throw std::runtime_error("QRZ rejected authentication. Check the logbook API key and subscription");
        if (part == "RESULT=FAIL") throw std::runtime_error("QRZ rejected the QSO. Check the logbook for a duplicate or invalid data");
        if (separator == std::string_view::npos) break;
        body.remove_prefix(separator + 1);
    }
    throw std::runtime_error("Unrecognized QRZ response");
}

void upload_qrz(std::string_view key, std::string_view record)
{
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) throw std::runtime_error("Cannot initialize QRZ HTTPS client");
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> request(curl_easy_init(), curl_easy_cleanup);
    if (!request) throw std::runtime_error("Cannot initialize QRZ request");

    const auto form = qrz_form(key, record);
    std::string reply;
    curl_easy_setopt(request.get(), CURLOPT_URL, "https://logbook.qrz.com/api");
    curl_easy_setopt(request.get(), CURLOPT_USERAGENT, "libft8multi/" LIBFT8MULTI_VERSION);
    curl_easy_setopt(request.get(), CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(request.get(), CURLOPT_TIMEOUT_MS, 8000L);
    curl_easy_setopt(request.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(request.get(), CURLOPT_POSTFIELDS, form.c_str());
    curl_easy_setopt(request.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(form.size()));
    curl_easy_setopt(request.get(), CURLOPT_WRITEDATA, &reply);
    curl_easy_setopt(request.get(), CURLOPT_WRITEFUNCTION, read_reply);
    const auto result = curl_easy_perform(request.get());
    if (result != CURLE_OK) throw std::runtime_error(std::string("QRZ connection failed: ") + curl_easy_strerror(result));
    long status = 0;
    curl_easy_getinfo(request.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status != 200) throw std::runtime_error("QRZ returned HTTP " + std::to_string(status));
    check_qrz_reply(reply);
}
} // namespace ft8multi::detail
