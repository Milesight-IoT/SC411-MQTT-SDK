#include "http_server.h"

#include <cJSON.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <chrono>
#include <climits>
#include <fstream>
#include <map>
#include <memory>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

Json object() { return Json(cJSON_CreateObject(), cJSON_Delete); }
Json array() { return Json(cJSON_CreateArray(), cJSON_Delete); }

void add_string(cJSON* value, const char* name, std::string_view text) {
    cJSON_AddStringToObject(value, name, std::string(text).c_str());
}

void add_number(cJSON* value, const char* name, double number) {
    cJSON_AddNumberToObject(value, name, number);
}

sc411::MediaQuota read_quota(const cJSON* value) {
    const auto read_integer = [value](const char* name, double maximum) {
        const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
        if (!cJSON_IsNumber(field) || field->valuedouble < 1 || field->valuedouble > maximum ||
            std::floor(field->valuedouble) != field->valuedouble) {
            throw std::invalid_argument(std::string(name) + " must be a positive integer within range");
        }
        return field->valuedouble;
    };
    if (!cJSON_IsObject(value) || cJSON_GetArraySize(value) != 2) {
        throw std::invalid_argument("Quota must contain retention_days and max_bytes");
    }
    return {static_cast<std::uint32_t>(read_integer("retention_days", 4294967295.0)),
            static_cast<std::uint64_t>(read_integer("max_bytes", 9007199254740991.0))};
}

std::string wake_state(sc411::WakeState state) {
    switch (state) {
    case sc411::WakeState::accepted: return "accepted";
    case sc411::WakeState::broker_acknowledged: return "broker_acknowledged";
    case sc411::WakeState::failed: return "failed";
    case sc411::WakeState::expired: return "expired";
    case sc411::WakeState::delivery_unknown: return "delivery_unknown";
    }
    return "unknown";
}

std::string media_kind(sc411::MediaKind kind) {
    return kind == sc411::MediaKind::snapshot ? "snapshot" : "record";
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

int hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

bool constant_time_equals(std::string_view a, std::string_view b) {
    const std::size_t max_len = std::max(a.size(), b.size());
    volatile unsigned char diff = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i < max_len; ++i) {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff = static_cast<unsigned char>(diff | (ca ^ cb));
    }
    return diff == 0;
}

std::string url_decode_impl(std::string_view text, bool plus_as_space) {
    std::string result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int hi = hex_digit(text[i + 1]);
            const int lo = hex_digit(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                result.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        result.push_back((plus_as_space && text[i] == '+') ? ' ' : text[i]);
    }
    return result;
}

std::string url_decode(std::string_view text) {
    return url_decode_impl(text, true);
}

std::string url_decode_path(std::string_view text) {
    return url_decode_impl(text, false);
}

struct Request {
    std::string method;
    std::string target;
    std::map<std::string, std::string> headers;
    std::string body;
};

bool receive_request(SOCKET socket, Request& request) {
    constexpr std::size_t max_request_bytes = 1024 * 1024;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string bytes;
    std::array<char, 8192> buffer{};
    std::size_t header_end = std::string::npos;
    std::size_t content_length = 0;

    while (header_end == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        const int received = recv(socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (received <= 0) return false;
        bytes.append(buffer.data(), static_cast<std::size_t>(received));
        if (bytes.size() > max_request_bytes) return false;
        header_end = bytes.find("\r\n\r\n");
    }

    std::istringstream header(bytes.substr(0, header_end));
    std::string line;
    if (!std::getline(header, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream request_line(line);
    std::string version;
    if (!(request_line >> request.method >> request.target >> version)) return false;

    while (std::getline(header, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto separator = line.find(':');
        if (separator == std::string::npos) continue;
        const auto key = lower(line.substr(0, separator));
        const auto value_start = line.find_first_not_of(" \t", separator + 1);
        const auto value = value_start == std::string::npos ? std::string{} : line.substr(value_start);
        request.headers.insert_or_assign(key, value);
    }

    if (const auto length = request.headers.find("content-length"); length != request.headers.end()) {
        const auto [end, error] = std::from_chars(length->second.data(),
            length->second.data() + length->second.size(), content_length);
        if (error != std::errc{} || end != length->second.data() + length->second.size()) return false;
    }
    if (content_length > max_request_bytes || header_end + 4 > max_request_bytes - content_length) {
        return false;
    }
    const auto body_start = header_end + 4;
    while (bytes.size() < body_start + content_length) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        const int received = recv(socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (received <= 0) return false;
        bytes.append(buffer.data(), static_cast<std::size_t>(received));
        if (bytes.size() > max_request_bytes) return false;
    }
    request.body = bytes.substr(body_start, content_length);
    return true;
}

bool send_all(SOCKET socket, const char* data, std::size_t size) {
    while (size > 0) {
        const int sent = send(socket, data, static_cast<int>(std::min<std::size_t>(size, INT_MAX)), 0);
        if (sent <= 0) return false;
        data += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return true;
}

std::string reason_phrase(int status) {
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

void send_header(SOCKET socket, int status, std::string_view content_type, std::uint64_t size,
                 std::string_view extra_headers = {}) {
    const auto header = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) +
        "\r\nContent-Type: " + std::string(content_type) +
        "\r\nContent-Length: " + std::to_string(size) +
        std::string(extra_headers) +
        "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n";
    send_all(socket, header.data(), header.size());
}

void send_json(SOCKET socket, int status, const cJSON* value) {
    std::unique_ptr<char, decltype(&cJSON_free)> printed(cJSON_PrintUnformatted(value), cJSON_free);
    const std::string_view body = printed
        ? printed.get() : R"({"error":"Could not serialize HTTP response"})";
    if (!printed) status = 500;
    send_header(socket, status, "application/json; charset=utf-8", body.size());
    send_all(socket, body.data(), body.size());
}

void send_error(SOCKET socket, int status, std::string_view message) {
    auto body = object();
    add_string(body.get(), "error", message);
    send_json(socket, status, body.get());
}

std::map<std::string, std::string> parse_query(std::string_view query, bool* has_duplicates = nullptr) {
    std::map<std::string, std::string> result;
    while (!query.empty()) {
        const auto ampersand = query.find('&');
        const auto item = query.substr(0, ampersand);
        const auto equals = item.find('=');
        auto [entry, inserted] = result.insert_or_assign(url_decode(item.substr(0, equals)),
            equals == item.npos ? std::string{} : url_decode(item.substr(equals + 1)));
        (void)entry;
        if (!inserted && has_duplicates) *has_duplicates = true;
        if (ampersand == query.npos) break;
        query.remove_prefix(ampersand + 1);
    }
    return result;
}

void add_device(cJSON* array_value, const sc411::Device& device) {
    auto item = object();
    add_string(item.get(), "id", device.id);
    add_string(item.get(), "serial_number", device.serial_number);
    add_string(item.get(), "mac", device.mac);
    add_number(item.get(), "last_seen_at_ms", static_cast<double>(device.last_seen_at_ms));
    cJSON_AddItemToArray(array_value, item.release());
}

void add_status(cJSON* value, const sc411::DeviceStatus& status) {
    add_string(value, "device_id", status.device_id);
    add_number(value, "received_at_ms", static_cast<double>(status.received_at_ms));
    add_string(value, "json", status.json);
}

void add_alarm(cJSON* array_value, const sc411::Alarm& alarm) {
    auto item = object();
    add_string(item.get(), "device_id", alarm.device_id);
    add_string(item.get(), "event_id", alarm.event_id);
    add_string(item.get(), "event_type", alarm.event_type);
    add_number(item.get(), "received_at_ms", static_cast<double>(alarm.received_at_ms));
    add_string(item.get(), "json", alarm.json);
    cJSON_AddItemToArray(array_value, item.release());
}

void add_wake(cJSON* value, const sc411::WakeRequest& wake) {
    add_string(value, "request_id", wake.request_id);
    add_string(value, "device_id", wake.device_id);
    add_string(value, "state", wake_state(wake.state));
    add_number(value, "updated_at_ms", static_cast<double>(wake.updated_at_ms));
    add_string(value, "error", wake.error);
}

void add_media(cJSON* array_value, const sc411::Media& media) {
    auto item = object();
    add_string(item.get(), "id", media.id);
    add_string(item.get(), "device_id", media.device_id);
    add_string(item.get(), "event_id", media.event_id);
    add_string(item.get(), "kind", media_kind(media.kind));
    add_string(item.get(), "relative_path", media.relative_path.generic_string());
    add_string(item.get(), "source_name", media.source_name);
    add_number(item.get(), "size_bytes", static_cast<double>(media.size_bytes));
    add_number(item.get(), "received_at_ms", static_cast<double>(media.received_at_ms));
    cJSON_AddItemToArray(array_value, item.release());
}

std::wstring widen(std::string_view value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                          static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), count);
    return result;
}

} // namespace

class DemoHttpServer::Impl {
public:
    Impl(sc411::Client& input_client, std::filesystem::path root, std::uint16_t input_port,
         std::string input_token)
        : client(input_client), media_root(std::move(root)), configured_port(input_port),
          token(std::move(input_token)) {
        long_poll_workers.reserve(8);
    }

    ~Impl() { stop(); }

    void start() {
        stopping.store(false);
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("WSAStartup failed");
        winsock_started = true;
        SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket == INVALID_SOCKET) throw std::runtime_error("Could not create HTTP listener");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(configured_port);
        if (bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
            listen(socket, SOMAXCONN) == SOCKET_ERROR) {
            closesocket(socket);
            WSACleanup();
            winsock_started = false;
            throw std::runtime_error("Could not bind the local HTTP API port");
        }
        int address_size = sizeof(address);
        getsockname(socket, reinterpret_cast<sockaddr*>(&address), &address_size);
        actual_port = ntohs(address.sin_port);
        listener.store(socket);
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    void stop() {
        if (!winsock_started) return;
        stopping.store(true);
        const auto socket = listener.exchange(INVALID_SOCKET);
        if (socket != INVALID_SOCKET) closesocket(socket);
        worker.request_stop();
        if (worker.joinable()) worker.join();
        reap_long_poll_workers();
        for (auto& item : long_poll_workers) {
            if (item.worker.joinable()) item.worker.join();
        }
        long_poll_workers.clear();
        WSACleanup();
        winsock_started = false;
    }

    struct LongPollWorker {
        SOCKET socket;
        std::shared_ptr<std::atomic_bool> finished;
        std::thread worker;
    };

    void reap_long_poll_workers() {
        for (auto item = long_poll_workers.begin(); item != long_poll_workers.end();) {
            if (!item->finished->load()) {
                ++item;
                continue;
            }
            if (item->worker.joinable()) item->worker.join();
            item = long_poll_workers.erase(item);
        }
    }

    void handle_peer(SOCKET peer, const Request& request) {
        try {
            route(peer, request);
        } catch (const std::out_of_range& error) {
            send_error(peer, 410, error.what());
        } catch (const std::invalid_argument& error) {
            send_error(peer, 400, error.what());
        } catch (const std::exception& error) {
            send_error(peer, 500, error.what());
        }
        shutdown(peer, SD_BOTH);
        closesocket(peer);
    }

    bool is_positive_alarm_wait(const Request& request) const {
        const auto auth = request.headers.find("authorization");
        if (request.method != "GET" || auth == request.headers.end() ||
            !constant_time_equals(auth->second, "Bearer " + token)) return false;
        const auto question = request.target.find('?');
        if (request.target.substr(0, question) != "/v1/alarms") return false;
        bool duplicate_query_parameter = false;
        const auto query = parse_query(question == std::string::npos
            ? std::string_view{} : std::string_view(request.target).substr(question + 1),
            &duplicate_query_parameter);
        const auto wait = query.find("wait_ms");
        if (wait == query.end()) return false;
        std::int64_t value = 0;
        const auto [end, error] = std::from_chars(wait->second.data(),
            wait->second.data() + wait->second.size(), value);
        return error == std::errc{} && end == wait->second.data() + wait->second.size() &&
               value > 0 && value <= 20000;
    }

    void dispatch_long_poll(SOCKET peer, Request request) {
        reap_long_poll_workers();
        DWORD timeout_ms = 3000;
        setsockopt(peer, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        if (long_poll_workers.size() >= 8) {
            send_error(peer, 429, "Too many alarm long polls");
            shutdown(peer, SD_BOTH);
            closesocket(peer);
            return;
        }
        auto finished = std::make_shared<std::atomic_bool>(false);
        try {
            LongPollWorker item{peer, finished, {}};
            item.worker = std::thread([this, peer, request = std::move(request), finished] {
                handle_peer(peer, request);
                finished->store(true);
            });
            long_poll_workers.push_back(std::move(item));
        } catch (...) {
            send_error(peer, 503, "Could not start alarm long poll");
            shutdown(peer, SD_BOTH);
            closesocket(peer);
        }
    }

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            reap_long_poll_workers();
            const auto socket = listener.load();
            if (socket == INVALID_SOCKET) return;
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(socket, &read_set);
            timeval wait{0, 250000};
            const int ready = select(0, &read_set, nullptr, nullptr, &wait);
            if (ready == SOCKET_ERROR) return;
            if (ready == 0) continue;
            SOCKET peer = accept(socket, nullptr, nullptr);
            if (peer == INVALID_SOCKET) {
                if (stop.stop_requested()) return;
                continue;
            }
            DWORD timeout_ms = 3000;
            setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
            DWORD send_timeout_ms = 5000;
            setsockopt(peer, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms));
            Request request;
            if (receive_request(peer, request)) {
                if (is_positive_alarm_wait(request)) dispatch_long_poll(peer, std::move(request));
                else handle_peer(peer, request);
            } else {
                send_error(peer, 400, "Malformed HTTP request");
                shutdown(peer, SD_BOTH);
                closesocket(peer);
            }
        }
    }

    void route(SOCKET socket, const Request& request) {
        const auto question = request.target.find('?');
        const std::string path = request.target.substr(0, question);
        bool duplicate_query_parameter = false;
        const auto query = parse_query(question == std::string::npos
            ? std::string_view{} : std::string_view(request.target).substr(question + 1),
            &duplicate_query_parameter);
        if (request.method == "GET" && path == "/healthz") {
            auto value = object();
            cJSON_AddBoolToObject(value.get(), "connected", client.connected());
            const auto stats = client.get_media_queue_stats();
            auto* queue = cJSON_AddObjectToObject(value.get(), "media_queue");
            add_number(queue, "pending", static_cast<double>(stats.pending));
            add_number(queue, "peak_pending", static_cast<double>(stats.peak_pending));
            add_number(queue, "dropped", static_cast<double>(stats.dropped));
            send_json(socket, 200, value.get());
            return;
        }
        const auto auth = request.headers.find("authorization");
        if (auth == request.headers.end() || !constant_time_equals(auth->second, "Bearer " + token)) {
            send_error(socket, 401, "Bearer token required");
            return;
        }

        if (path == "/v1/storage/quotas" && (request.method == "GET" || request.method == "PUT")) {
            sc411::StorageQuotas quotas;
            if (request.method == "PUT") {
                Json body(cJSON_ParseWithLengthOpts(request.body.c_str(), request.body.size() + 1,
                                                   nullptr, true), cJSON_Delete);
                if (!cJSON_IsObject(body.get()) || cJSON_GetArraySize(body.get()) != 2) {
                    throw std::invalid_argument("Expected snapshot and record quotas");
                }
                quotas = {read_quota(cJSON_GetObjectItemCaseSensitive(body.get(), "snapshot")),
                          read_quota(cJSON_GetObjectItemCaseSensitive(body.get(), "record"))};
                client.set_storage_quotas(quotas);
            } else {
                quotas = client.get_storage_quotas();
            }
            auto result = object();
            const auto add_quota = [&](const char* name, const sc411::MediaQuota& quota) {
                auto* value = cJSON_AddObjectToObject(result.get(), name);
                add_number(value, "retention_days", quota.retention_days);
                add_number(value, "max_bytes", static_cast<double>(quota.max_bytes));
            };
            add_quota("snapshot", quotas.snapshot);
            add_quota("record", quotas.record);
            send_json(socket, 200, result.get());
            return;
        }

        if (request.method == "GET" && path == "/v1/devices") {
            auto values = array();
            for (const auto& device : client.list_devices()) add_device(values.get(), device);
            send_json(socket, 200, values.get());
            return;
        }
        if (request.method == "GET" && path == "/v1/alarms") {
            if (duplicate_query_parameter) {
                send_error(socket, 400, "Duplicate alarm feed query parameter");
                return;
            }
            for (const auto& [name, value] : query) {
                if (name != "cursor" && name != "device_id" && name != "limit" && name != "wait_ms") {
                    send_error(socket, 400, "Unknown alarm feed query parameter");
                    return;
                }
                (void)value;
            }
            const auto cursor = query.contains("cursor") ? query.at("cursor") : std::string{};
            const auto device_id = query.contains("device_id") ? query.at("device_id") : std::string{};
            std::size_t limit = 100;
            if (const auto it = query.find("limit"); it != query.end()) {
                const auto [end, error] = std::from_chars(it->second.data(),
                    it->second.data() + it->second.size(), limit);
                if (error != std::errc{} || end != it->second.data() + it->second.size() ||
                    limit == 0 || limit > 500) {
                    send_error(socket, 400, "limit must be an integer from 1 through 500");
                    return;
                }
            }
            std::int64_t wait_ms = 0;
            if (const auto it = query.find("wait_ms"); it != query.end()) {
                const auto [end, error] = std::from_chars(it->second.data(),
                    it->second.data() + it->second.size(), wait_ms);
                if (error != std::errc{} || end != it->second.data() + it->second.size() ||
                    wait_ms < 0 || wait_ms > 20000) {
                    send_error(socket, 400, "wait_ms must be an integer from 0 through 20000");
                    return;
                }
            }
            sc411::AlarmPage page;
            if (wait_ms == 0) {
                page = client.get_alarm_feed(cursor, device_id, limit);
            } else {
                const auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(wait_ms);
                std::string effective_cursor = cursor;
                do {
                    if (stopping.load()) return;
                    const auto now = std::chrono::steady_clock::now();
                    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - now).count();
                    const auto slice = std::max<std::int64_t>(1, std::min<std::int64_t>(250, remaining));
                    page = client.get_alarm_feed(effective_cursor, device_id, limit, slice);
                    if (!page.events.empty()) break;
                    effective_cursor = page.next_cursor;
                } while (std::chrono::steady_clock::now() < deadline);
            }

            auto value = object();
            auto events = array();
            for (const auto& alarm : page.events) add_alarm(events.get(), alarm);
            cJSON_AddItemToObject(value.get(), "events", events.release());
            add_string(value.get(), "next_cursor", page.next_cursor);
            send_json(socket, 200, value.get());
            return;
        }
        if (request.method == "GET" && path == "/v1/media") {
            sc411::MediaFilter filter;
            if (const auto it = query.find("device_id"); it != query.end()) filter.device_id = it->second;
            if (const auto it = query.find("limit"); it != query.end()) {
                const auto [end, error] = std::from_chars(it->second.data(),
                    it->second.data() + it->second.size(), filter.limit);
                if (error != std::errc{} || end != it->second.data() + it->second.size() ||
                    filter.limit > 10000) {
                    send_error(socket, 400, "limit must be an integer from 0 to 10000");
                    return;
                }
            }
            if (const auto it = query.find("offset"); it != query.end()) {
                const auto [end, error] = std::from_chars(it->second.data(),
                    it->second.data() + it->second.size(), filter.offset);
                if (error != std::errc{} || end != it->second.data() + it->second.size() ||
                    filter.offset > 9007199254740991ULL) {
                    send_error(socket, 400, "offset must be an integer from 0 to 9007199254740991");
                    return;
                }
            }
            if (const auto it = query.find("kind"); it != query.end()) {
                if (it->second == "snapshot") filter.kind = sc411::MediaKind::snapshot;
                else if (it->second == "record") filter.kind = sc411::MediaKind::record;
                else {
                    send_error(socket, 400, "kind must be snapshot or record");
                    return;
                }
            }
            auto values = array();
            for (const auto& media : client.list_media(filter)) add_media(values.get(), media);
            send_json(socket, 200, values.get());
            return;
        }
        if (request.method == "POST" && path.size() > 17 &&
            path.starts_with("/v1/devices/") && path.ends_with("/wake")) {
            const auto raw_device_id = std::string_view(path).substr(12, path.size() - 17);
            if (raw_device_id.find('/') != raw_device_id.npos) {
                send_error(socket, 404, "Route not found");
                return;
            }
            const auto device_id = url_decode_path(raw_device_id);
            const auto devices = client.list_devices();
            if (std::ranges::none_of(devices, [&](const auto& device) { return device.id == device_id; })) {
                send_error(socket, 404, "Device not found");
                return;
            }
            Json body(cJSON_ParseWithLength(request.body.data(), request.body.size()), cJSON_Delete);
            const auto* request_id_json = cJSON_GetObjectItemCaseSensitive(body.get(), "request_id");
            if (!cJSON_IsObject(body.get()) || !cJSON_IsString(request_id_json) ||
                !request_id_json->valuestring || !*request_id_json->valuestring) {
                send_error(socket, 400, "request_id is required");
                return;
            }
            std::int64_t expires_at = 0;
            if (const auto* expiry = cJSON_GetObjectItemCaseSensitive(body.get(), "expires_at_ms")) {
                if (!cJSON_IsNumber(expiry)) {
                    send_error(socket, 400, "expires_at_ms must be a number");
                    return;
                }
                if (!std::isfinite(expiry->valuedouble) ||
                    std::floor(expiry->valuedouble) != expiry->valuedouble ||
                    expiry->valuedouble < 0 || expiry->valuedouble > 9007199254740991.0) {
                    send_error(socket, 400, "expires_at_ms must be a non-negative safe integer");
                    return;
                }
                expires_at = static_cast<std::int64_t>(expiry->valuedouble);
            }
            try {
                if (const auto previous = client.get_wake_request(request_id_json->valuestring);
                    previous && previous->device_id != device_id) {
                    send_error(socket, 409, "Request ID belongs to another device");
                    return;
                }
                const auto result = client.wake(device_id, request_id_json->valuestring, expires_at);
                auto value = object();
                add_wake(value.get(), result);
                const int status = result.state == sc411::WakeState::expired ? 410 :
                    (result.state == sc411::WakeState::failed ||
                     result.state == sc411::WakeState::delivery_unknown) ? 503 : 202;
                send_json(socket, status, value.get());
            } catch (const std::invalid_argument& error) {
                send_error(socket, 409, error.what());
            }
            return;
        }
        if (request.method == "GET" && path.size() > 10 && path.starts_with("/v1/wakes/")) {
            const auto raw_request_id = std::string_view(path).substr(10);
            if (raw_request_id.find('/') != raw_request_id.npos) {
                send_error(socket, 404, "Route not found");
                return;
            }
            const auto request_id = url_decode_path(raw_request_id);
            if (const auto wake = client.get_wake_request(request_id)) {
                auto value = object();
                add_wake(value.get(), *wake);
                send_json(socket, 200, value.get());
            } else {
                send_error(socket, 404, "Wake request not found");
            }
            return;
        }
        if (request.method == "GET" && path.size() > 19 &&
            path.starts_with("/v1/media/") && path.ends_with("/download")) {
            const auto raw_media_id = std::string_view(path).substr(10, path.size() - 19);
            if (raw_media_id.find('/') != raw_media_id.npos) {
                send_error(socket, 404, "Route not found");
                return;
            }
            const auto media_id = url_decode_path(raw_media_id);
            const auto media = client.get_media(media_id);
            if (!media) {
                send_error(socket, 404, "Media not found");
                return;
            }
            std::error_code path_error;
            const auto root = std::filesystem::canonical(media_root, path_error);
            if (path_error) {
                send_error(socket, 404, "Media file not found");
                return;
            }
            const auto file = std::filesystem::canonical(media_root / media->relative_path, path_error);
            if (path_error) {
                send_error(socket, 404, "Media file not found");
                return;
            }
            const auto relative = file.lexically_relative(root);
            if (relative.empty() || *relative.begin() == ".." || !std::filesystem::is_regular_file(file)) {
                send_error(socket, 404, "Media file not found");
                return;
            }
            std::ifstream input(file, std::ios::binary | std::ios::ate);
            if (!input) {
                send_error(socket, 404, "Media file not found");
                return;
            }
            const auto length = input.tellg();
            if (length < 0) {
                send_error(socket, 500, "Could not read media file");
                return;
            }
            input.seekg(0);
            auto filename = file.filename().string();
            std::erase_if(filename, [](char c) { return c == '"' || c == '\r' || c == '\n'; });
            const std::string disposition = "\r\nContent-Disposition: attachment; filename=\"" + filename + "\"";
            send_header(socket, 200, "application/octet-stream", static_cast<std::uint64_t>(length), disposition);
            std::array<char, 64 * 1024> buffer{};
            while (input) {
                input.read(buffer.data(), buffer.size());
                const auto count = input.gcount();
                if (count > 0 && !send_all(socket, buffer.data(), static_cast<std::size_t>(count))) break;
            }
            return;
        }
        if (request.method == "GET" && path.starts_with("/v1/devices/")) {
            const auto rest = std::string_view(path).substr(12);
            const auto slash = rest.find('/');
            if (slash == rest.npos || slash == 0) {
                send_error(socket, 404, "Route not found");
                return;
            }
            const auto device_id = url_decode_path(rest.substr(0, slash));
            const auto resource = rest.substr(slash + 1);
            const auto devices = client.list_devices();
            if (std::ranges::none_of(devices, [&](const auto& device) { return device.id == device_id; })) {
                send_error(socket, 404, "Device not found");
                return;
            }
            if (resource == "status") {
                if (const auto status = client.get_device_status(device_id)) {
                    auto value = object();
                    add_status(value.get(), *status);
                    send_json(socket, 200, value.get());
                } else {
                    send_error(socket, 404, "Device status not found");
                }
                return;
            }
            if (resource == "alarms") {
                auto values = array();
                for (const auto& alarm : client.list_alarm_events(device_id)) add_alarm(values.get(), alarm);
                send_json(socket, 200, values.get());
                return;
            }
        }
        send_error(socket, 404, "Route not found");
    }

    sc411::Client& client;
    std::filesystem::path media_root;
    std::uint16_t configured_port;
    std::uint16_t actual_port = 0;
    std::string token;
    std::atomic<SOCKET> listener{INVALID_SOCKET};
    std::atomic_bool stopping{false};
    std::jthread worker;
    std::vector<LongPollWorker> long_poll_workers;
    bool winsock_started = false;
};

DemoHttpServer::DemoHttpServer(sc411::Client& client, std::filesystem::path media_root,
                               std::uint16_t port, std::string token)
    : impl_(std::make_unique<Impl>(client, std::move(media_root), port, std::move(token))) {}
DemoHttpServer::~DemoHttpServer() = default;
void DemoHttpServer::start() { impl_->start(); }
void DemoHttpServer::stop() { impl_->stop(); }
std::uint16_t DemoHttpServer::port() const { return impl_->actual_port; }
