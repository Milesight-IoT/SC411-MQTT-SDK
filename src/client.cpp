#include "sc411_mqtt_sdk/client.h"
#include "put_listener.h"
#include "storage.h"

#include <cJSON.h>
#include <mosquitto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace sc411 {
namespace {

using namespace std::chrono;

std::int64_t now_ms() {
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string alarm_feed_epoch() {
    std::random_device random;
    std::ostringstream value;
    value << std::hex << std::setfill('0');
    for (int i = 0; i < 4; ++i) value << std::setw(8) << random();
    return value.str();
}

std::string alarm_cursor(std::string_view epoch, std::uint64_t sequence) {
    return std::string(epoch) + "-" + std::to_string(sequence);
}

std::string normalize_mac(std::string_view raw) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string mac;
    for (auto ch : raw) {
        if (ch == ':' || ch == '-') continue;
        if (ch >= 'a' && ch <= 'f') ch -= 'a' - 'A';
        if (hex.find(ch) == hex.npos) return {};
        mac += ch;
    }
    return mac.size() == 12 ? mac : std::string{};
}

std::string unique_path_key(std::string_view id) {
    if (id.empty() || id.ends_with('.') || id.ends_with(' ') ||
        id.find_first_of("<>:\"/\\|?*") != id.npos ||
        std::ranges::any_of(id, [](unsigned char c) { return c < 32 || c > 126; })) {
        throw std::invalid_argument("Invalid device ID path segment");
    }
    std::string key(id);
    for (auto& ch : key) {
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    }
    const auto stem = key.substr(0, key.find('.'));
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
        (stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) &&
         stem.back() >= '0' && stem.back() <= '9')) {
        throw std::invalid_argument("Device ID uses a reserved Windows name");
    }
    return key;
}

void check_mqtt(int status) {
    if (status != MOSQ_ERR_SUCCESS) throw std::runtime_error(mosquitto_strerror(status));
}

void validate_topic(const std::string& topic) {
    if (topic.find('\0') != topic.npos || mosquitto_pub_topic_check(topic.c_str()) != MOSQ_ERR_SUCCESS) {
        throw std::invalid_argument("Invalid MQTT topic");
    }
}

std::string_view field(const cJSON* json, const char* name) {
    const auto* value = cJSON_GetObjectItemCaseSensitive(json, name);
    return cJSON_IsString(value) && value->valuestring ? value->valuestring : "";
}

std::string lowercase_ascii(std::string_view value) {
    std::string out(value);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::optional<long long> json_int(const cJSON* json, const char* name) {
    const auto* value = cJSON_GetObjectItemCaseSensitive(json, name);
    if (!cJSON_IsNumber(value) || std::floor(value->valuedouble) != value->valuedouble) {
        return std::nullopt;
    }
    return static_cast<long long>(value->valuedouble);
}

bool valid_ipv4(std::string_view ip) {
    return detail::PutListener::is_valid_ipv4(ip);
}

bool valid_advertise_host(std::string_view host) {
    if (host.empty() || host.size() > 253) return false;
    if (valid_ipv4(host)) return true;
    if (host.front() == '.' || host.back() == '.') return false;
    std::size_t pos = 0;
    while (pos < host.size()) {
        const auto dot = host.find('.', pos);
        const auto label = host.substr(pos, dot == std::string_view::npos ? dot : dot - pos);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
            return false;
        }
        for (unsigned char ch : label) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                            (ch >= '0' && ch <= '9') || ch == '-';
            if (!ok) return false;
        }
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    return true;
}

int action_number(std::string_view type) {
    if (type == "Motion Detection") return 53;
    if (type == "Scheduled Task") return 55;
    if (type == "Noise Detection") return 54;
    if (type == "Tamper Detection") return 56;
    if (type == "PIR Overtrigger Alert") return 58;
    if (type == "Data Usage Alert") return 50;
    if (type == "Low Power" || type == "Low Battery Health" || type == "Battery Malfunction") return 49;
    if (type == "No SD Card" || type.starts_with("SD Card ")) return 57;
    return 0;
}

std::string sanitize_token_extension(std::string_view source_name, MediaKind kind) {
    const auto dot = source_name.rfind('.');
    if (dot != std::string_view::npos) {
        const auto ext = lowercase_ascii(source_name.substr(dot));
        if (kind == MediaKind::snapshot && (ext == ".jpg" || ext == ".jpeg" || ext == ".png")) return ext;
        if (kind == MediaKind::record &&
            (ext == ".mp4" || ext == ".mkv" || ext == ".avi" || ext == ".ts" || ext == ".mov")) {
            return ext;
        }
    }
    return kind == MediaKind::snapshot ? ".jpg" : ".mp4";
}

std::string random_hex_token(std::size_t byte_count) {
    std::vector<unsigned char> bytes(byte_count);
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("Could not generate random upload token");
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(byte_count * 2);
    for (unsigned char b : bytes) {
        token.push_back(hex[b >> 4]);
        token.push_back(hex[b & 0x0f]);
    }
    return token;
}

std::string extract_camera_ip(std::string_view status_json) {
    if (status_json.empty()) return {};
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLength(status_json.data(), status_json.size()), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) return {};
    const auto* wifi = cJSON_GetObjectItemCaseSensitive(root.get(), "wifiSta");
    const auto* item = cJSON_IsObject(wifi) ? cJSON_GetObjectItemCaseSensitive(wifi, "connectItem") : nullptr;
    if (cJSON_IsObject(item)) {
        const auto* connected = cJSON_GetObjectItemCaseSensitive(item, "connected");
        const bool disconnected = (cJSON_IsBool(connected) && cJSON_IsFalse(connected)) ||
                                  (cJSON_IsNumber(connected) && connected->valuedouble == 0);
        const auto ip = field(item, "ipAddress");
        if (!disconnected && valid_ipv4(ip)) return std::string(ip);
    }
    const auto* cellular = cJSON_GetObjectItemCaseSensitive(root.get(), "cellularStatus");
    if (cJSON_IsObject(cellular)) {
        const auto ip = field(cellular, "ipaddr");
        if (valid_ipv4(ip)) return std::string(ip);
    }
    return {};
}

struct AlarmMediaItem {
    MediaKind kind;
    int index = 0;
    std::string source_name;
};

std::string resolve_item_filename(const cJSON* item) {
    auto name = field(item, "filename");
    if (name.empty()) name = field(item, "file_name");
    return std::string(name);
}

std::vector<AlarmMediaItem> extract_alarm_media(const cJSON* json, std::string_view event_id) {
    constexpr std::size_t kMaxSnapshotsPerAlarm = 32;
    std::vector<AlarmMediaItem> items;
    if (!cJSON_IsObject(json)) return items;
    const auto* snapshots = cJSON_GetObjectItemCaseSensitive(json, "snapshot");
    if (cJSON_IsArray(snapshots)) {
        int pos = 0;
        for (const cJSON* item = snapshots->child; item != nullptr; item = item->next, ++pos) {
            if (items.size() >= kMaxSnapshotsPerAlarm) break;
            if (cJSON_IsString(item) && item->valuestring && *item->valuestring) {
                items.push_back({MediaKind::snapshot, pos, item->valuestring});
            } else if (cJSON_IsObject(item)) {
                const auto idx = json_int(item, "index");
                auto name = resolve_item_filename(item);
                if (!idx && name.empty()) continue;
                const int resolved_index = idx && *idx >= 0 ? static_cast<int>(*idx) : pos;
                if (name.empty()) {
                    name = std::string(event_id) + "_" + std::to_string(resolved_index) + ".jpg";
                }
                items.push_back({MediaKind::snapshot, resolved_index, std::move(name)});
            }
        }
    }
    const auto* video = cJSON_GetObjectItemCaseSensitive(json, "video_clip");
    if (cJSON_IsObject(video)) {
        const auto idx = json_int(video, "index");
        auto name = resolve_item_filename(video);
        if (idx || !name.empty()) {
            const int resolved_index = idx && *idx >= 0 ? static_cast<int>(*idx) : 0;
            if (name.empty()) {
                name = std::string(event_id) + "_" + std::to_string(resolved_index) + ".mp4";
            }
            items.push_back({MediaKind::record, resolved_index, std::move(name)});
        }
    }
    return items;
}

enum class Message { alarm, status, snapshot, record, upload_result, cgi_downlink };

std::string_view state_name(WakeState state) {
    switch (state) {
        case WakeState::accepted: return "accepted";
        case WakeState::broker_acknowledged: return "broker_acknowledged";
        case WakeState::failed: return "failed";
        case WakeState::expired: return "expired";
        case WakeState::delivery_unknown: return "delivery_unknown";
    }
    return {};
}

struct Route {
    Message kind;
    std::vector<std::size_t> devices;
};

struct MosquittoRuntime {
    MosquittoRuntime() { check_mqtt(mosquitto_lib_init()); }
    ~MosquittoRuntime() { mosquitto_lib_cleanup(); }
};

} // namespace

class Client::Impl {
public:
    static constexpr std::size_t kUploadWorkers = 16;
    static constexpr std::size_t kMaxUploadQueue = 1024;
    static constexpr std::size_t kMaxUploadTargets = 4096;

    struct PendingWake {
        std::string id;
        std::int64_t deadline;
    };

    struct OutboundPublish {
        std::string request_id;
        std::string device_id;
        std::string topic;
        std::string payload;
        std::int64_t expires_at_ms = 0;
        bool is_wake = false;
        std::function<void()> on_failure;
    };

    struct PendingCgi {
        std::string expected_topic;
        bool completed = false;
        bool finished = false;
        std::string response;
    };

    using UploadKey = std::tuple<std::string, std::string, MediaKind, int>;

    struct UploadTarget {
        std::string url;
        detail::PutListener::Clock::time_point expires;
        std::string token;
        bool committed = false;
    };

    struct UploadTask {
        std::string device_id;
        std::string device_mac;
        std::string raw_mac;
        std::string alarm_prefix;
        std::string event_id;
        std::string event_type;
        std::vector<AlarmMediaItem> items;
    };

    explicit Impl(Config input) : config(std::move(input)) {
        static const MosquittoRuntime runtime;
        if (config.broker.host.empty() || config.broker.client_id.empty() ||
            config.broker.port == 0 || (config.devices.empty() && config.discovery_topic.empty())) {
            throw std::invalid_argument("Broker host, client ID, port and device routes or discovery are required");
        }
        if (!config.discovery_topic.empty()) {
            if (config.discovery_topic.find('\0') != std::string::npos ||
                mosquitto_sub_topic_check(config.discovery_topic.c_str()) != MOSQ_ERR_SUCCESS) {
                throw std::invalid_argument("Invalid SC411 discovery topic filter");
            }
            if (!config.discovery_wake_prefix.empty()) {
                validate_topic(config.discovery_wake_prefix + "/wake/001122AABBCC");
            }
        }
        if (config.http_upload.enabled) {
            config.http_upload.advertise_scheme = lowercase_ascii(config.http_upload.advertise_scheme);
            if (config.http_upload.advertise_scheme != "http" &&
                config.http_upload.advertise_scheme != "https") {
                throw std::invalid_argument("HTTP upload advertise_scheme must be http or https");
            }
            if (config.http_upload.request_ttl_ms <= 0 || config.http_upload.cgi_timeout_ms <= 0) {
                throw std::invalid_argument("HTTP upload timeouts must be positive");
            }
            if (!config.http_upload.bind_host.empty() &&
                config.http_upload.bind_host != "0.0.0.0" &&
                !valid_ipv4(config.http_upload.bind_host)) {
                throw std::invalid_argument("Invalid HTTP upload bind_host IPv4 address");
            }
            if (!config.http_upload.advertise_host.empty() &&
                !valid_advertise_host(config.http_upload.advertise_host)) {
                throw std::invalid_argument("Invalid HTTP upload advertise_host");
            }
            if (config.http_upload.tls_cert_file.empty() != config.http_upload.tls_key_file.empty()) {
                throw std::invalid_argument("Both tls_cert_file and tls_key_file are required for HTTPS upload TLS");
            }
            if (!config.http_upload.tls_cert_file.empty() && config.http_upload.advertise_scheme != "https") {
                throw std::invalid_argument("tls_cert_file and tls_key_file require advertise_scheme='https'");
            }
            if (config.http_upload.advertise_scheme == "https" &&
                config.http_upload.tls_cert_file.empty() &&
                config.http_upload.advertise_host.empty()) {
                throw std::invalid_argument(
                    "advertise_scheme='https' without TLS certificate requires explicit advertise_host");
            }
        }
        std::set<std::string> ids;
        std::set<std::string> macs;
        std::set<std::string> serials;
        for (const auto& camera : config.devices) {
            const auto mac = normalize_mac(camera.mac);
            auto id = camera.id_source == DeviceIdSource::mac ? mac : camera.serial_number;
            if (mac.empty() || camera.alarm_prefix.empty() || camera.wake_prefix.empty()) {
                throw std::invalid_argument("Each device requires its MAC, alarm prefix and wake prefix");
            }
            if (!ids.insert(unique_path_key(id)).second || !macs.insert(mac).second ||
                (!camera.serial_number.empty() && !serials.insert(camera.serial_number).second)) {
                throw std::invalid_argument("Duplicate SC411 identity");
            }
            add_route(camera.alarm_prefix, Message::alarm);
            add_route(camera.alarm_prefix + "/status", Message::status);
            add_route(camera.alarm_prefix + "/snapshot", Message::snapshot);
            add_route(camera.alarm_prefix + "/record", Message::record);
            if (http_upload_active()) {
                add_route(camera.alarm_prefix + "/result", Message::upload_result);
                if (config.http_upload.mode == MediaPushMode::adaptive) {
                    add_route(camera.alarm_prefix + "/api/v1/downlink", Message::cgi_downlink);
                }
            }
            const auto wake_topic = camera.wake_prefix + "/wake/" + mac;
            validate_topic(wake_topic);
            wake_topics.emplace(id, wake_topic);
            device_alarm_prefixes.emplace(id, camera.alarm_prefix);
            devices.push_back({std::move(id), camera.serial_number, mac});
        }
        if (!config.application_topic.empty()) {
            application_request = config.application_topic + "/wake/request";
            application_result = config.application_topic + "/wake/result";
            validate_topic(application_request);
            validate_topic(application_result);
            if (routes.contains(application_request) || routes.contains(application_result)) {
                throw std::invalid_argument("Application and device topics overlap");
            }
        }
    }

    void add_route(const std::string& topic, Message kind) {
        validate_topic(topic);
        auto [it, inserted] = routes.try_emplace(topic, Route{kind, {}});
        if (!inserted && it->second.kind != kind) {
            throw std::invalid_argument("Ambiguous MQTT topic roles");
        }
        it->second.devices.push_back(devices.size());
    }

    bool http_upload_active() const {
        return config.http_upload.enabled && config.http_upload.mode != MediaPushMode::general;
    }

    void start() {
        std::lock_guard lifecycle(lifecycle_mutex);
        std::unique_lock lock(mutex);
        if (mqtt) return;
        auto disk = std::make_unique<detail::Storage>(config.storage);
        disk->maintain(now_ms());
        if (http_upload_active()) {
            put_listener.start(config.http_upload.bind_host, config.http_upload.port,
                               config.http_upload.tls_cert_file, config.http_upload.tls_key_file);
        }
        try {
            std::unique_ptr<mosquitto, decltype(&mosquitto_destroy)> transport(
                mosquitto_new(config.broker.client_id.c_str(), true, this), mosquitto_destroy);
            if (!transport) throw std::runtime_error("Could not create MQTT client");
            if (!config.broker.username.empty()) {
                check_mqtt(mosquitto_username_pw_set(transport.get(), config.broker.username.c_str(),
                                                     config.broker.password.c_str()));
            }
            if (!config.broker.ca_file.empty()) {
                const auto ca = config.broker.ca_file.string();
                check_mqtt(mosquitto_tls_set(transport.get(), ca.c_str(), nullptr, nullptr, nullptr, nullptr));
            }
            mosquitto_connect_callback_set(transport.get(), [](mosquitto*, void* self, int rc) {
                static_cast<Impl*>(self)->on_connect(rc);
            });
            mosquitto_subscribe_callback_set(transport.get(), [](mosquitto*, void* self,
                    int mid, int count, const int* granted) {
                static_cast<Impl*>(self)->on_subscription(mid, count, granted);
            });
            mosquitto_publish_callback_set(transport.get(), [](mosquitto*, void* self, int mid) {
                static_cast<Impl*>(self)->on_publish(mid);
            });
            mosquitto_message_callback_set(transport.get(), [](mosquitto*, void* self,
                    const mosquitto_message* message) {
                static_cast<Impl*>(self)->on_message(*message);
            });
            check_mqtt(mosquitto_connect(transport.get(), config.broker.host.c_str(),
                                         config.broker.port, 30));
            {
                std::lock_guard disk_lock(storage_mutex);
                storage = std::move(disk);
            }
            mqtt = std::move(transport);
            events.clear();
            outbound_publishes.clear();
            pending_cgi.clear();
            cgi_inflight.clear();
            cgi_timeout_until.clear();
            upload_targets.clear();
            upload_queue.clear();
            upload_queue_dropped = 0;
            disconnect_requested = false;
            queue_stats = {};
            writer_stopping = false;
            upload_stopping = false;
            writer = std::thread([this] { write_media(); });
            if (http_upload_active()) {
                for (std::size_t i = 0; i < kUploadWorkers; ++i) {
                    upload_workers.emplace_back([this] { run_uploads(); });
                }
            }
            worker = std::jthread([this](std::stop_token stop) { run(stop); });
        } catch (...) {
            upload_stopping = true;
            upload_cv.notify_all();
            cgi_cv.notify_all();
            writer_stopping = true;
            media_changed.notify_one();
            lock.unlock();
            for (auto& t : upload_workers) {
                if (t.joinable()) t.join();
            }
            upload_workers.clear();
            put_listener.stop();
            if (writer.joinable()) writer.join();
            lock.lock();
            mqtt.reset();
            std::lock_guard disk_lock(storage_mutex);
            storage.reset();
            throw;
        }
    }

    void stop() {
        std::lock_guard lifecycle(lifecycle_mutex);
        {
            std::lock_guard lock(mutex);
            if (!mqtt) return;
            disconnect_requested = true;
            upload_stopping = true;
            worker.request_stop();
        }
        cgi_cv.notify_all();
        upload_cv.notify_all();
        worker.join();
        for (auto& t : upload_workers) {
            if (t.joinable()) t.join();
        }
        upload_workers.clear();
        put_listener.stop();
        {
            std::lock_guard lock(mutex);
            writer_stopping = true;
            media_changed.notify_one();
        }
        writer.join();
        std::lock_guard lock(mutex);
        mqtt.reset();
        pending_cgi.clear();
        cgi_inflight.clear();
        cgi_timeout_until.clear();
        upload_targets.clear();
        upload_queue.clear();
        std::lock_guard disk_lock(storage_mutex);
        storage.reset();
        changed.notify_all();
    }

    void run(std::stop_token stop) {
        auto maintenance = steady_clock::now() + seconds(1);
        std::string disconnect_reason;
        const auto drain_outbound = [&] {
            std::deque<OutboundPublish> batch;
            {
                std::lock_guard lock(mutex);
                if (outbound_publishes.empty()) return;
                batch.swap(outbound_publishes);
            }
            std::vector<std::function<void()>> failure_cleanups;
            for (auto& item : batch) {
                int mid = 0;
                const int rc = mosquitto_publish(
                    mqtt.get(), item.is_wake ? &mid : nullptr, item.topic.c_str(),
                    static_cast<int>(item.payload.size()), item.payload.data(), 1, false);
                std::lock_guard lock(mutex);
                if (item.is_wake) {
                    if (rc == MOSQ_ERR_SUCCESS) {
                        publishing.emplace(mid, PendingWake{item.request_id, item.expires_at_ms});
                    } else {
                        update_wake(item.request_id, WakeState::failed, mosquitto_strerror(rc));
                    }
                } else if (rc != MOSQ_ERR_SUCCESS) {
                    emit({EventKind::error, item.device_id, item.request_id, mosquitto_strerror(rc)});
                    if (item.on_failure) failure_cleanups.push_back(std::move(item.on_failure));
                }
            }
            for (auto& cleanup : failure_cleanups) cleanup();
        };
        while (!stop.stop_requested()) {
            {
                std::lock_guard lock(mutex);
                if (disconnect_requested) break;
            }
            drain_outbound();
            const int status = mosquitto_loop(mqtt.get(), 20, 1);
            drain_outbound();
            if (status != MOSQ_ERR_SUCCESS) {
                std::lock_guard lock(mutex);
                if (!stop.stop_requested() && !disconnect_requested) {
                    disconnect_reason = mosquitto_strerror(status);
                }
                break;
            }
            if (steady_clock::now() < maintenance) continue;
            maintenance = steady_clock::now() + seconds(1);
            std::lock_guard lock(mutex);
            const auto now = now_ms();
            for (auto it = publishing.begin(); it != publishing.end();) {
                if (it->second.deadline != 0 && it->second.deadline <= now) {
                    update_wake(it->second.id, WakeState::delivery_unknown, "PUBACK deadline elapsed");
                    it = publishing.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = outbound_publishes.begin(); it != outbound_publishes.end();) {
                if (it->is_wake && it->expires_at_ms != 0 && it->expires_at_ms <= now) {
                    update_wake(it->request_id, WakeState::expired, "Wake request expired");
                    it = outbound_publishes.erase(it);
                } else {
                    ++it;
                }
            }
        }
        bool should_disconnect = false;
        {
            std::lock_guard lock(mutex);
            should_disconnect = stop.stop_requested() || disconnect_requested;
        }
        if (should_disconnect) {
            mosquitto_disconnect(mqtt.get());
            mosquitto_loop(mqtt.get(), 10, 1);
        }
        std::vector<std::function<void()>> failure_cleanups;
        {
            std::lock_guard lock(mutex);
            ready = false;
            pending_subscriptions.clear();
            for (auto& item : outbound_publishes) {
                if (item.is_wake) {
                    update_wake(item.request_id, WakeState::delivery_unknown, "MQTT connection ended before PUBACK");
                } else if (item.on_failure) {
                    failure_cleanups.push_back(std::move(item.on_failure));
                }
            }
            outbound_publishes.clear();
            for (const auto& [mid, item] : publishing) {
                update_wake(item.id, WakeState::delivery_unknown, "MQTT connection ended before PUBACK");
            }
            publishing.clear();
            emit({EventKind::disconnected, {}, {}, std::move(disconnect_reason)});
            cgi_cv.notify_all();
        }
        for (auto& cleanup : failure_cleanups) cleanup();
    }

    void write_media() {
        auto maintenance = steady_clock::now() + seconds(1);
        for (;;) {
            std::unique_lock lock(mutex);
            media_changed.wait_until(lock, maintenance, [this] {
                return writer_stopping || !media_queue.empty();
            });
            if (writer_stopping && media_queue.empty()) return;
            const bool maintain = steady_clock::now() >= maintenance;
            std::optional<PendingMedia> item;
            std::int64_t maintenance_time = 0;
            if (maintain) {
                maintenance = steady_clock::now() + seconds(1);
                maintenance_time = media_queue.empty() ? now_ms() : media_queue.front().received_at;
            } else if (!media_queue.empty()) {
                item.emplace(std::move(media_queue.front()));
                media_bytes -= item->payload.size();
                media_queue.pop_front();
            } else {
                continue;
            }
            lock.unlock();

            try {
                std::optional<Media> media;
                {
                    std::lock_guard disk_lock(storage_mutex);
                    if (item) media = storage->ingest(item->device_id, item->kind,
                                                     item->payload, item->received_at);
                    else storage->maintain(maintenance_time);
                }
                if (media) {
                    std::lock_guard event_lock(mutex);
                    emit({EventKind::media_ready, media->device_id, media->id,
                          media->kind == MediaKind::snapshot ? "snapshot" : "record"});
                }
            } catch (const std::exception& error) {
                std::lock_guard event_lock(mutex);
                emit({EventKind::error, item ? item->device_id : std::string{}, {}, error.what()});
            }
        }
    }

    void on_connect(int status) {
        std::lock_guard lock(mutex);
        if (status != 0) {
            emit({EventKind::error, {}, {}, mosquitto_connack_string(status)});
            return;
        }
        subscription_failed = false;
        std::set<std::string> subscriptions;
        for (const auto& [topic, route] : routes) subscriptions.insert(topic);
        if (!config.discovery_topic.empty()) subscriptions.insert(config.discovery_topic);
        if (!application_request.empty()) subscriptions.insert(application_request);
        for (const auto& topic : subscriptions) {
            int mid = 0;
            const int rc = mosquitto_subscribe(mqtt.get(), &mid, topic.c_str(), 1);
            if (rc != MOSQ_ERR_SUCCESS) {
                subscription_failed = true;
                emit({EventKind::error, {}, topic, mosquitto_strerror(rc)});
            } else {
                pending_subscriptions.insert(mid);
            }
        }
    }

    void on_subscription(int mid, int count, const int* granted) {
        std::lock_guard lock(mutex);
        if (pending_subscriptions.erase(mid) == 0) return;
        if (count != 1 || granted[0] >= 128) {
            subscription_failed = true;
            emit({EventKind::error, {}, {}, "MQTT subscription rejected"});
        }
        if (pending_subscriptions.empty() && !subscription_failed) {
            ready = true;
            emit({EventKind::connected, {}, {}, {}});
        }
    }

    Device& identify(const Route& route, const cJSON* json) {
        auto mac = field(json, "mac");
        if (mac.empty()) mac = field(json, "mac_address");
        auto serial = field(json, "sn");
        if (serial.empty()) serial = field(json, "serial_number");
        const auto normalized = normalize_mac(mac);
        Device* match = nullptr;
        for (const auto index : route.devices) {
            auto& device = devices[index];
            if ((!mac.empty() && normalized != device.mac) ||
                (!serial.empty() && !device.serial_number.empty() && serial != device.serial_number)) {
                continue;
            }
            if (match) throw std::runtime_error("Ambiguous SC411 identity on shared topic");
            match = &device;
        }
        if (!match) throw std::runtime_error("SC411 identity does not match configured topic");
        return *match;
    }

    Device* discovered_device(Message kind, std::string_view root, const cJSON* json,
                              std::int64_t received_at) {
        auto mac = field(json, kind == Message::status ? "mac" : "mac_address");
        if (mac.empty()) mac = field(json, kind == Message::status ? "mac_address" : "mac");
        const auto normalized = normalize_mac(mac);
        auto serial = field(json, "sn");
        if (serial.empty()) serial = field(json, "serial_number");
        const bool identity_message = kind == Message::status || kind == Message::alarm;
        auto mapped = discovered_routes.find(root);
        if (mapped != discovered_routes.end()) {
            auto& device = devices[mapped->second];
            if ((!mac.empty() && normalized != device.mac) ||
                (!serial.empty() && !device.serial_number.empty() && serial != device.serial_number)) {
                if (!normalized.empty() && normalized != device.mac) {
                    conflicting_routes.emplace(root);
                }
                throw std::runtime_error("Conflicting SC411 identity on discovered topic");
            }
            if (!identity_message && normalized.empty() && conflicting_routes.contains(root)) {
                throw std::runtime_error("Cannot attribute SC411 media on a shared topic");
            }
            if (identity_message && normalized.empty()) return nullptr;
            if (device.serial_number.empty() && !serial.empty()) {
                if (std::ranges::any_of(devices, [&](const Device& existing) {
                    return existing.mac != device.mac && existing.serial_number == serial;
                })) {
                    throw std::runtime_error("Conflicting SC411 serial number");
                }
                device.serial_number = serial;
            }
            return &device;
        }
        if (!identity_message || normalized.empty() ||
            (kind == Message::alarm &&
             (field(json, "event_id").empty() || field(json, "event_type").empty()))) return nullptr;
        if (std::ranges::any_of(devices, [&](const Device& existing) {
            return existing.mac == normalized || unique_path_key(existing.id) == normalized ||
                   (!serial.empty() && existing.serial_number == serial);
        })) {
            throw std::runtime_error("SC411 identity is already bound to another topic");
        }
        if (devices.size() >= 512) {
            throw std::runtime_error("Discovered device limit reached");
        }
        discovered_routes.emplace(root, devices.size());
        device_alarm_prefixes.emplace(normalized, std::string(root));
        if (!config.discovery_wake_prefix.empty()) {
            wake_topics.emplace(normalized, config.discovery_wake_prefix + "/wake/" + normalized);
        }
        devices.push_back({normalized, std::string(serial), normalized, received_at});
        emit({EventKind::device_discovered, normalized, {}, {}});
        return &devices.back();
    }

    std::string resolve_advertise_host(const std::string& device_id) {
        if (!config.http_upload.advertise_host.empty()) {
            return config.http_upload.advertise_host;
        }
        if (!config.http_upload.bind_host.empty() && config.http_upload.bind_host != "0.0.0.0") {
            return config.http_upload.bind_host;
        }
        std::string status_json;
        {
            std::lock_guard lock(mutex);
            if (const auto it = statuses.find(device_id); it != statuses.end()) {
                status_json = it->second.json;
            }
        }
        if (const auto camera_ip = extract_camera_ip(status_json); !camera_ip.empty()) {
            if (const auto probed = detail::PutListener::probe_local_ipv4(camera_ip, 80); !probed.empty()) {
                return probed;
            }
        }
        return detail::PutListener::probe_local_ipv4(config.broker.host, config.broker.port);
    }

    void on_cgi_downlink(std::string_view topic, const cJSON* json) {
        if (!cJSON_IsObject(json)) return;
        const auto msg_id = field(json, "msgId");
        if (msg_id.empty()) return;
        const auto it = pending_cgi.find(msg_id);
        if (it == pending_cgi.end() || it->second->expected_topic != topic || it->second->completed) return;
        std::unique_ptr<char, decltype(&cJSON_free)> printed(cJSON_PrintUnformatted(json), cJSON_free);
        if (printed) it->second->response = printed.get();
        it->second->completed = true;
        cgi_cv.notify_all();
    }

    void on_upload_result(const Device& device, const cJSON* json) {
        if (!http_upload_active() || !cJSON_IsObject(json)) return;
        if (field(json, "type") != "alarmUploadResult") return;
        const auto event_id = field(json, "event_id");
        if (event_id.empty()) return;
        const auto raw_mac = field(json, "mac_address");
        if (!raw_mac.empty() && normalize_mac(raw_mac) != device.mac) return;

        const auto handle_item = [&](const cJSON* item, MediaKind kind) {
            if (!cJSON_IsObject(item)) return;
            const auto idx = json_int(item, "index");
            if (!idx || *idx < 0) return;
            const auto filename = field(item, "filename");
            const auto result = field(item, "result");
            const auto reason = field(item, "reason");
            const UploadKey key{device.id, std::string(event_id), kind, static_cast<int>(*idx)};
            std::string cancel_token;
            const auto now = steady_clock::now();
            const auto it = upload_targets.find(key);
            if (it == upload_targets.end() || it->second.expires <= now ||
                (!filename.empty() && it->second.url != filename)) {
                return;
            }
            const bool ok = result == "success";
            if (!ok && !it->second.committed) {
                cancel_token = std::move(it->second.token);
                upload_targets.erase(it);
            }
            if (!cancel_token.empty()) put_listener.cancel(cancel_token);
            if (!ok) {
                const std::string kind_str = kind == MediaKind::snapshot ? "snapshot" : "record";
                std::string detail = "SC411 S3 upload failed (" + kind_str + "[" +
                                     std::to_string(*idx) + "]): ";
                detail += reason.empty() ? std::string(result) : std::string(reason);
                emit({EventKind::error, device.id, std::string(event_id), std::move(detail)});
            }
        };

        const auto* snapshots = cJSON_GetObjectItemCaseSensitive(json, "snapshot");
        if (cJSON_IsArray(snapshots)) {
            for (const cJSON* item = snapshots->child; item != nullptr; item = item->next) {
                handle_item(item, MediaKind::snapshot);
            }
        }
        const auto* video = cJSON_GetObjectItemCaseSensitive(json, "video_clip");
        if (cJSON_IsObject(video)) handle_item(video, MediaKind::record);
    }

    void run_uploads() {
        for (;;) {
            UploadTask task;
            {
                std::unique_lock lock(mutex);
                upload_cv.wait(lock, [this] { return upload_stopping || !upload_queue.empty(); });
                if (upload_stopping && upload_queue.empty()) return;
                task = std::move(upload_queue.front());
                upload_queue.pop_front();
            }
            try {
                process_upload_task(task);
            } catch (const std::exception& error) {
                std::lock_guard lock(mutex);
                emit({EventKind::error, task.device_id, task.event_id, error.what()});
            }
        }
    }

    std::vector<AlarmMediaItem> filter_needed_media(const UploadTask& task) {
        std::vector<AlarmMediaItem> candidates;
        {
            std::lock_guard disk_lock(storage_mutex);
            if (!storage) return candidates;
            for (const auto& item : task.items) {
                if (!storage->has_media(task.device_id, item.kind, task.event_id, item.source_name)) {
                    candidates.push_back(item);
                }
            }
        }
        if (candidates.empty()) return candidates;
        const auto now = steady_clock::now();
        std::vector<AlarmMediaItem> needed;
        std::lock_guard lock(mutex);
        std::erase_if(upload_targets, [now](const auto& entry) { return entry.second.expires <= now; });
        for (const auto& item : candidates) {
            const UploadKey key{task.device_id, task.event_id, item.kind, item.index};
            if (!upload_targets.contains(key)) needed.push_back(item);
        }
        return needed;
    }

    bool probe_adaptive_upload_enabled(const UploadTask& task) {
        const int event_num = action_number(task.event_type);
        if (event_num == 0) return false;

        const auto expected_downlink = task.alarm_prefix + "/api/v1/downlink";
        const auto inflight_key = std::make_pair(task.device_id, event_num);
        std::shared_ptr<PendingCgi> cgi_state;
        std::string msg_id;
        bool is_initiator = false;
        std::string cgi_response;
        {
            std::unique_lock lock(mutex);
            if (upload_stopping || disconnect_requested || !ready || !mqtt) return false;
            const auto now = steady_clock::now();
            if (const auto inflight = cgi_inflight.find(inflight_key); inflight != cgi_inflight.end()) {
                cgi_state = inflight->second;
            } else {
                if (const auto cd = cgi_timeout_until.find(task.device_id);
                    cd != cgi_timeout_until.end() && cd->second > now) {
                    return false;
                }
                msg_id = "sc411-" + random_hex_token(12);
                cgi_state = std::make_shared<PendingCgi>();
                cgi_state->expected_topic = expected_downlink;

                std::unique_ptr<cJSON, decltype(&cJSON_Delete)> req(cJSON_CreateObject(), cJSON_Delete);
                cJSON_AddStringToObject(req.get(), "msgId", msg_id.c_str());
                const std::string& req_mac = task.raw_mac.empty() ? task.device_mac : task.raw_mac;
                cJSON_AddStringToObject(req.get(), "mac", req_mac.c_str());
                cJSON_AddStringToObject(req.get(), "method", "POST");
                cJSON_AddStringToObject(req.get(), "uri",
                    "/cgi-bin/operator/operator.cgi?action=get.event.alarm.action&format=json");
                auto* data = cJSON_AddObjectToObject(req.get(), "data");
                cJSON_AddNumberToObject(data, "eventType", event_num);
                std::unique_ptr<char, decltype(&cJSON_free)> req_str(
                    cJSON_PrintUnformatted(req.get()), cJSON_free);
                if (!req_str) return false;

                pending_cgi.emplace(msg_id, cgi_state);
                cgi_inflight.emplace(inflight_key, cgi_state);
                outbound_publishes.push_back({{}, task.device_id, task.alarm_prefix + "/api/v1/uplink",
                                              req_str.get(), 0, false, {}});
                is_initiator = true;
            }
            cgi_cv.wait_for(lock, milliseconds(config.http_upload.cgi_timeout_ms), [&] {
                return cgi_state->completed || cgi_state->finished ||
                       upload_stopping || disconnect_requested || !ready;
            });
            if (is_initiator) {
                cgi_state->finished = true;
                pending_cgi.erase(msg_id);
                if (const auto it = cgi_inflight.find(inflight_key);
                    it != cgi_inflight.end() && it->second == cgi_state) {
                    cgi_inflight.erase(it);
                }
                if (cgi_state->completed) {
                    cgi_timeout_until.erase(task.device_id);
                } else if (!upload_stopping && !disconnect_requested && ready) {
                    const auto expiry = steady_clock::now();
                    std::erase_if(cgi_timeout_until,
                                  [expiry](const auto& entry) { return entry.second <= expiry; });
                    cgi_timeout_until.insert_or_assign(task.device_id, expiry + seconds(5));
                }
                cgi_cv.notify_all();
            }
            if (!cgi_state->completed || upload_stopping || disconnect_requested || !ready) return false;
            cgi_response = cgi_state->response;
        }

        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> reply(
            cJSON_ParseWithLength(cgi_response.data(), cgi_response.size()), cJSON_Delete);
        if (!cJSON_IsObject(reply.get())) return false;
        const auto status = json_int(reply.get(), "status");
        const auto reply_mac = normalize_mac(field(reply.get(), "mac"));
        const auto* reply_data = cJSON_GetObjectItemCaseSensitive(reply.get(), "data");
        const auto reply_event = json_int(reply_data, "eventType");
        const auto* push = cJSON_IsObject(reply_data)
                               ? cJSON_GetObjectItemCaseSensitive(reply_data, "pushAction")
                               : nullptr;
        const auto push_method = json_int(push, "filePushMethod");
        const auto push_enable = json_int(push, "enable");
        return status && *status == 200 && reply_mac == task.device_mac &&
               reply_event && *reply_event == event_num &&
               push_method && *push_method == 1 && push_enable && *push_enable == 1;
    }

    void cancel_reserved_targets(const std::vector<std::pair<UploadKey, std::string>>& items) {
        for (const auto& [key, token] : items) {
            put_listener.cancel(token);
        }
        std::lock_guard lock(mutex);
        for (const auto& [key, token] : items) {
            (void)token;
            if (const auto it = upload_targets.find(key); it != upload_targets.end() && !it->second.committed) {
                upload_targets.erase(it);
            }
        }
    }

    void reserve_and_publish_upload(const UploadTask& task, const std::vector<AlarmMediaItem>& needed) {
        const auto host = resolve_advertise_host(task.device_id);
        const std::uint16_t port = config.http_upload.advertise_port != 0
                                       ? config.http_upload.advertise_port
                                       : put_listener.port();
        if (host.empty() || port == 0) {
            std::lock_guard lock(mutex);
            emit({EventKind::error, task.device_id, task.event_id,
                  "HTTP upload advertise address is unavailable"});
            return;
        }

        std::filesystem::path incoming;
        {
            std::lock_guard disk_lock(storage_mutex);
            if (!storage) return;
            incoming = storage->incoming_dir();
        }

        const auto expires = steady_clock::now() + milliseconds(config.http_upload.request_ttl_ms);
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> msg(cJSON_CreateObject(), cJSON_Delete);
        cJSON_AddStringToObject(msg.get(), "type", "alarmUpload");
        cJSON_AddStringToObject(msg.get(), "event_id", task.event_id.c_str());
        cJSON_AddStringToObject(msg.get(), "event_type", task.event_type.c_str());
        const std::string& mac_out = task.raw_mac.empty() ? task.device_mac : task.raw_mac;
        cJSON_AddStringToObject(msg.get(), "mac_address", mac_out.c_str());
        cJSON* snapshots = nullptr;
        std::vector<std::pair<UploadKey, std::string>> reserved;

        try {
            for (const auto& item : needed) {
                const auto token = random_hex_token(16) + sanitize_token_extension(item.source_name, item.kind);
                const auto url = config.http_upload.advertise_scheme + "://" + host + ":" +
                                 std::to_string(port) + "/sc411-put/" + token;
                const UploadKey key{task.device_id, task.event_id, item.kind, item.index};
                auto commit = [this, key, dev = task.device_id, kind = item.kind,
                               ev = task.event_id, name = item.source_name](
                                  const std::filesystem::path& part_path, std::size_t size_bytes,
                                  const std::string& digest_hex) -> bool {
                    try {
                        std::optional<Media> saved;
                        {
                            std::lock_guard disk_lock(storage_mutex);
                            if (!storage) return false;
                            saved = storage->ingest_file(
                                dev, kind, ev, name, part_path, size_bytes, now_ms(), digest_hex);
                        }
                        std::lock_guard lock(mutex);
                        if (const auto it = upload_targets.find(key); it != upload_targets.end()) {
                            it->second.committed = true;
                        }
                        if (saved) {
                            emit({EventKind::media_ready, saved->device_id, saved->id,
                                  saved->kind == MediaKind::snapshot ? "snapshot" : "record"});
                        }
                        return true;
                    } catch (const std::exception& error) {
                        std::lock_guard lock(mutex);
                        emit({EventKind::error, dev, ev, error.what()});
                        return false;
                    }
                };

                if (!put_listener.reserve(token, incoming, config.storage.max_media_bytes, expires, std::move(commit))) {
                    continue;
                }
                bool abort_all = false;
                bool duplicate_key = false;
                {
                    std::lock_guard lock(mutex);
                    if (upload_stopping || disconnect_requested) {
                        abort_all = true;
                    } else {
                        const auto check_now = steady_clock::now();
                        std::erase_if(upload_targets, [check_now](const auto& entry) {
                            return entry.second.expires <= check_now;
                        });
                        if (upload_targets.size() >= kMaxUploadTargets) {
                            abort_all = true;
                            emit({EventKind::error, task.device_id, task.event_id,
                                  "HTTP upload target limit reached; alarm upload skipped"});
                        } else if (!upload_targets.emplace(key, UploadTarget{url, expires, token, false}).second) {
                            duplicate_key = true;
                        }
                    }
                }
                if (abort_all) {
                    put_listener.cancel(token);
                    cancel_reserved_targets(reserved);
                    return;
                }
                if (duplicate_key) {
                    put_listener.cancel(token);
                    continue;
                }
                reserved.emplace_back(key, token);
                auto* file = cJSON_CreateObject();
                cJSON_AddNumberToObject(file, "index", item.index);
                cJSON_AddStringToObject(file, "method", "PUT");
                cJSON_AddStringToObject(file, "filename", url.c_str());
                if (item.kind == MediaKind::record) {
                    cJSON_AddItemToObject(msg.get(), "video_clip", file);
                } else {
                    if (!snapshots) snapshots = cJSON_AddArrayToObject(msg.get(), "snapshot");
                    cJSON_AddItemToArray(snapshots, file);
                }
            }
            if (reserved.empty()) return;

            std::unique_ptr<char, decltype(&cJSON_free)> payload(cJSON_PrintUnformatted(msg.get()), cJSON_free);
            if (!payload) {
                cancel_reserved_targets(reserved);
                return;
            }
            auto cleanup = [this, reserved_copy = reserved]() { cancel_reserved_targets(reserved_copy); };
            {
                std::lock_guard lock(mutex);
                if (!upload_stopping && !disconnect_requested && ready && mqtt) {
                    outbound_publishes.push_back({task.event_id, task.device_id,
                                                  task.alarm_prefix + "/message",
                                                  payload.get(), 0, false, std::move(cleanup)});
                    return;
                }
            }
            cleanup();
        } catch (...) {
            cancel_reserved_targets(reserved);
            throw;
        }
    }

    void process_upload_task(const UploadTask& task) {
        if (task.items.empty() || task.alarm_prefix.empty()) return;
        if (filter_needed_media(task).empty()) return;
        if (config.http_upload.mode == MediaPushMode::adaptive && !probe_adaptive_upload_enabled(task)) {
            return;
        }
        const auto needed = filter_needed_media(task);
        if (!needed.empty()) reserve_and_publish_upload(task, needed);
    }

    void on_message(const mosquitto_message& message) {
        std::lock_guard lock(mutex);
        if (message.payloadlen <= 0) return;
        const std::string_view topic(message.topic);
        const std::string_view payload(static_cast<const char*>(message.payload), message.payloadlen);
        const auto route = routes.find(topic);
        const auto received_at = now_ms();
        std::string device_id;
        try {
            const auto first = payload.find_first_not_of(" \r\n\t");
            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> json(
                first != payload.npos && payload[first] == '{'
                    ? cJSON_ParseWithLength(payload.data(), payload.size()) : nullptr,
                cJSON_Delete);
            if (topic == application_request) {
                if (!message.retain) on_application_request(json.get());
                return;
            }
            auto kind = Message::alarm;
            Device* selected = nullptr;
            std::string alarm_prefix;
            if (route != routes.end()) {
                kind = route->second.kind;
                if (kind == Message::cgi_downlink) {
                    if (http_upload_active() && config.http_upload.mode == MediaPushMode::adaptive) {
                        on_cgi_downlink(topic, json.get());
                    }
                    return;
                }
                selected = &identify(route->second, json.get());
                if (const auto pfx = device_alarm_prefixes.find(selected->id); pfx != device_alarm_prefixes.end()) {
                    alarm_prefix = pfx->second;
                }
            } else {
                bool matches = false;
                if (config.discovery_topic.empty() || topic == application_result ||
                    topic == "/api/v1/uplink" || topic == "/api/v1/downlink" ||
                    mosquitto_topic_matches_sub(config.discovery_topic.c_str(), message.topic, &matches)
                        != MOSQ_ERR_SUCCESS || !matches) return;
                if (topic.ends_with("/api/v1/downlink")) {
                    if (http_upload_active() && config.http_upload.mode == MediaPushMode::adaptive) {
                        on_cgi_downlink(topic, json.get());
                    }
                    return;
                }
                if (topic.ends_with("/api/v1/uplink")) return;
                const auto slash = topic.rfind('/');
                const auto suffix = slash == topic.npos ? std::string_view{} : topic.substr(slash + 1);
                if (suffix == "message") return;
                if (suffix == "result") {
                    if (slash == topic.npos || slash == 0 || !http_upload_active()) return;
                    const auto root = topic.substr(0, slash);
                    const auto mapped = discovered_routes.find(root);
                    if (mapped == discovered_routes.end()) return;
                    auto& dev = devices[mapped->second];
                    on_upload_result(dev, json.get());
                    return;
                }
                if (suffix == "status") kind = Message::status;
                if (suffix == "snapshot") kind = Message::snapshot;
                if (suffix == "record") kind = Message::record;
                const auto root = kind == Message::alarm ? topic : topic.substr(0, slash);
                if (root.empty()) return;
                selected = discovered_device(kind, root, json.get(), received_at);
                if (!selected) return;
                alarm_prefix = std::string(root);
            }
            auto& device = *selected;
            device_id = device.id;
            if (kind == Message::upload_result) {
                on_upload_result(device, json.get());
                return;
            }
            if (kind == Message::snapshot || kind == Message::record) {
                if (media_queue.size() >= 4096 || payload.size() > (256u << 20) - media_bytes) {
                    if (++queue_stats.dropped == 1)
                        emit({EventKind::error, device.id, {}, "Media queue full; incoming chunk dropped"});
                    return;
                }
                media_queue.push_back({device.id,
                    kind == Message::snapshot ? MediaKind::snapshot : MediaKind::record,
                    std::string(payload), received_at});
                media_bytes += payload.size();
                queue_stats.peak_pending = std::max(queue_stats.peak_pending, media_queue.size());
                device.last_seen_at_ms = received_at;
                media_changed.notify_one();
                return;
            }
            if (!cJSON_IsObject(json.get())) throw std::runtime_error("Invalid SC411 JSON message");
            if (kind == Message::status) {
                device.last_seen_at_ms = received_at;
                statuses.insert_or_assign(device.id, DeviceStatus{device.id, received_at, std::string(payload)});
                emit({EventKind::status, device.id, {}, {}});
                return;
            }
            const auto id = field(json.get(), "event_id");
            if (id.empty()) throw std::runtime_error("SC411 alarm has no event_id");
            device.last_seen_at_ms = received_at;
            const auto event_type = field(json.get(), "event_type");
            Alarm alarm{device.id, std::string(id), std::string(event_type),
                        received_at, std::string(payload)};
            if (alarms.try_emplace({device.id, alarm.event_id}, alarm).second) {
                alarm_order.emplace_back(device.id, alarm.event_id);
                while (alarm_order.size() > 4096) {
                    alarms.erase(alarm_order.front());
                    alarm_order.pop_front();
                }
                if (alarm_sequence == std::numeric_limits<std::uint64_t>::max()) {
                    throw std::overflow_error("Alarm feed sequence exhausted");
                }
                alarm_feed.emplace_back(++alarm_sequence, alarm);
                if (alarm_feed.size() > 1024) alarm_feed.pop_front();
                emit({EventKind::alarm, device.id, alarm.event_id, {}});
            }
            if (http_upload_active() && !alarm_prefix.empty()) {
                auto media_items = extract_alarm_media(json.get(), id);
                if (!media_items.empty()) {
                    if (upload_queue.size() >= kMaxUploadQueue) {
                        if (++upload_queue_dropped == 1) {
                            emit({EventKind::error, device.id, alarm.event_id,
                                  "HTTP upload queue full; alarm upload dropped"});
                        }
                    } else {
                        auto raw_mac = field(json.get(), "mac_address");
                        if (raw_mac.empty()) raw_mac = field(json.get(), "mac");
                        upload_queue.push_back({device.id, device.mac, std::string(raw_mac),
                                                std::move(alarm_prefix), std::string(id),
                                                std::string(event_type), std::move(media_items)});
                        upload_cv.notify_one();
                    }
                }
            }
        } catch (const std::exception& error) {
            emit({EventKind::error, std::move(device_id), {}, error.what()});
        }
    }

    AlarmPage get_alarm_feed(std::string_view cursor, std::string_view device_id,
                             std::size_t limit, std::int64_t wait_ms) const {
        if (limit == 0 || limit > 500) throw std::invalid_argument("Alarm feed limit must be 1 through 500");
        if (wait_ms < 0 || wait_ms > 20000) throw std::invalid_argument("Alarm feed wait_ms must be 0 through 20000");

        std::unique_lock lock(mutex);
        std::uint64_t sequence = cursor.empty() ? oldest_alarm_cursor() : parse_alarm_cursor(cursor);
        validate_alarm_cursor(sequence);
        if (wait_ms > 0 && !has_alarm_after(sequence, device_id)) {
            if (alarm_waiters >= 8) {
                throw std::runtime_error("Too many alarm long-poll requests");
            }
            struct WaiterGuard {
                std::size_t& count;
                ~WaiterGuard() { --count; }
            };
            ++alarm_waiters;
            WaiterGuard guard{alarm_waiters};
            changed.wait_for(lock, milliseconds(wait_ms), [&] {
                return has_alarm_after(sequence, device_id) ||
                       sequence < oldest_alarm_cursor() || !mqtt;
            });
            validate_alarm_cursor(sequence);
        }

        AlarmPage page;
        page.next_cursor = alarm_cursor(alarm_epoch, sequence);
        for (const auto& [alarm_sequence, alarm] : alarm_feed) {
            if (alarm_sequence <= sequence || (!device_id.empty() && alarm.device_id != device_id)) continue;
            page.events.push_back(alarm);
            sequence = alarm_sequence;
            page.next_cursor = alarm_cursor(alarm_epoch, sequence);
            if (page.events.size() == limit) break;
        }
        return page;
    }

    std::uint64_t oldest_alarm_cursor() const {
        return alarm_feed.empty() ? alarm_sequence : alarm_feed.front().first - 1;
    }

    std::uint64_t parse_alarm_cursor(std::string_view cursor) const {
        if (cursor.size() < 34 || cursor[32] != '-') {
            throw std::invalid_argument("Malformed alarm cursor");
        }
        for (const auto ch : cursor.substr(0, 32)) {
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
                throw std::invalid_argument("Malformed alarm cursor");
            }
        }
        const auto value = cursor.substr(33);
        std::uint64_t sequence = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), sequence);
        if (value.empty() || error != std::errc{} || end != value.data() + value.size()) {
            throw std::invalid_argument("Malformed alarm cursor");
        }
        if (cursor.substr(0, 32) != alarm_epoch) throw std::out_of_range("Alarm cursor expired");
        if (sequence > alarm_sequence) throw std::invalid_argument("Alarm cursor is in the future");
        return sequence;
    }

    void validate_alarm_cursor(std::uint64_t sequence) const {
        if (sequence < oldest_alarm_cursor()) throw std::out_of_range("Alarm cursor expired");
    }

    bool has_alarm_after(std::uint64_t sequence, std::string_view device_id) const {
        return std::ranges::any_of(alarm_feed, [&](const auto& item) {
            return item.first > sequence && (device_id.empty() || item.second.device_id == device_id);
        });
    }

    WakeRequest wake(std::string_view device, std::string_view id, std::int64_t expires) {
        std::lock_guard lock(mutex);
        return submit_wake(device, id, expires);
    }

    WakeRequest submit_wake(std::string_view device, std::string_view id, std::int64_t expires) {
        const auto topic = wake_topics.find(device);
        if (id.empty() || !std::ranges::any_of(devices, [&](const Device& item) { return item.id == device; })) {
            throw std::invalid_argument("Invalid request or device ID");
        }
        const auto [it, inserted] = requests.try_emplace(std::string(id),
            WakeRequest{std::string(id), std::string(device), WakeState::accepted, now_ms(), {}});
        if (!inserted) {
            if (it->second.device_id != device) throw std::invalid_argument("Request ID belongs to another device");
            return it->second;
        }
        request_order.push_back(it->first);
        if (requests.size() > 4096) {
            const auto in_flight = [&](const std::string& req_id) {
                if (application_pending.contains(req_id)) return true;
                for (const auto& [mid, pw] : publishing) {
                    (void)mid;
                    if (pw.id == req_id) return true;
                }
                for (const auto& op : outbound_publishes) {
                    if (op.is_wake && op.request_id == req_id) return true;
                }
                return false;
            };
            std::size_t attempts = request_order.size();
            while (requests.size() > 4096 && attempts-- > 0) {
                auto front = std::move(request_order.front());
                request_order.pop_front();
                if (in_flight(front)) {
                    request_order.push_back(std::move(front));
                } else {
                    requests.erase(front);
                }
            }
        }
        if (expires != 0 && expires <= it->second.updated_at_ms) {
            update_wake(it->first, WakeState::expired, "Wake request expired");
        } else if (topic == wake_topics.end()) {
            update_wake(it->first, WakeState::failed, "Native wake route is not configured");
        } else if (!ready) {
            update_wake(it->first, WakeState::failed, "MQTT connection is not ready");
        } else {
            outbound_publishes.push_back({it->first, it->second.device_id, topic->second,
                                          "wake", expires, true});
            emit({EventKind::wake, it->second.device_id, it->first, {}});
        }
        return it->second;
    }

    void publish_application_result(const WakeRequest& request) {
        if (!mqtt || application_result.empty()) return;
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> json(cJSON_CreateObject(), cJSON_Delete);
        cJSON_AddStringToObject(json.get(), "device_id", request.device_id.c_str());
        cJSON_AddStringToObject(json.get(), "request_id", request.request_id.c_str());
        cJSON_AddStringToObject(json.get(), "state", state_name(request.state).data());
        cJSON_AddNumberToObject(json.get(), "updated_at_ms", static_cast<double>(request.updated_at_ms));
        cJSON_AddStringToObject(json.get(), "error", request.error.c_str());
        std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(json.get()), cJSON_free);
        if (!data) throw std::runtime_error("Could not encode application wake result");
        outbound_publishes.push_back({request.request_id, request.device_id, application_result,
                                      std::string(data.get()), 0, false});
    }

    void on_application_request(const cJSON* json) {
        const auto id = field(json, "request_id");
        const auto device = field(json, "device_id");
        const auto* deadline = cJSON_GetObjectItemCaseSensitive(json, "expires_at_ms");
        try {
            if (deadline && (!cJSON_IsNumber(deadline) || deadline->valuedouble < 0 ||
                deadline->valuedouble > 9007199254740991.0 ||
                std::trunc(deadline->valuedouble) != deadline->valuedouble)) {
                throw std::invalid_argument("Invalid application wake deadline");
            }
            const auto result = submit_wake(device, id,
                deadline ? static_cast<std::int64_t>(deadline->valuedouble) : 0);
            if (result.state == WakeState::accepted) application_pending.insert(result.request_id);
            publish_application_result(result);
        } catch (const std::invalid_argument& error) {
            publish_application_result({std::string(id), std::string(device), WakeState::failed, now_ms(),
                                        error.what()});
        }
    }

    void on_publish(int mid) {
        std::lock_guard lock(mutex);
        const auto item = publishing.find(mid);
        if (item == publishing.end()) return;
        update_wake(item->second.id, WakeState::broker_acknowledged, {});
        publishing.erase(item);
    }

    void update_wake(const std::string& id, WakeState state, std::string error) {
        auto& request = requests.at(id);
        request.state = state;
        request.updated_at_ms = now_ms();
        request.error = std::move(error);
        emit({EventKind::wake, request.device_id, id, request.error});
        if (application_pending.erase(id) != 0 && ready) publish_application_result(request);
    }

    void emit(Event event) {
        constexpr std::size_t event_limit = 1024;
        if (events.size() == event_limit) {
            events.pop_front();
            dropped_events = true;
        }
        events.push_back(std::move(event));
        changed.notify_all();
    }

    detail::Storage& disk() const {
        if (!storage) throw std::logic_error("Start the SDK before querying media");
        return *storage;
    }

    Config config;
    const std::string alarm_epoch = alarm_feed_epoch();
    std::vector<Device> devices;
    std::map<std::string, Route, std::less<>> routes;
    std::map<std::string, std::size_t, std::less<>> discovered_routes;
    std::set<std::string, std::less<>> conflicting_routes;
    std::map<std::string, std::string, std::less<>> device_alarm_prefixes;
    std::string application_request;
    std::string application_result;
    std::set<std::string> application_pending;
    std::map<std::string, std::string, std::less<>> wake_topics;
    std::map<std::string, WakeRequest, std::less<>> requests;
    std::deque<std::string> request_order;
    std::map<int, PendingWake> publishing;
    std::deque<OutboundPublish> outbound_publishes;
    std::map<std::string, std::shared_ptr<PendingCgi>, std::less<>> pending_cgi;
    std::map<std::pair<std::string, int>, std::shared_ptr<PendingCgi>> cgi_inflight;
    std::map<std::string, steady_clock::time_point, std::less<>> cgi_timeout_until;
    std::condition_variable cgi_cv;
    std::map<UploadKey, UploadTarget> upload_targets;
    std::deque<UploadTask> upload_queue;
    std::uint64_t upload_queue_dropped = 0;
    std::condition_variable upload_cv;
    std::vector<std::thread> upload_workers;
    bool upload_stopping = false;
    detail::PutListener put_listener;
    std::map<std::string, DeviceStatus, std::less<>> statuses;
    std::map<std::pair<std::string, std::string>, Alarm> alarms;
    std::deque<std::pair<std::string, std::string>> alarm_order;
    std::deque<std::pair<std::uint64_t, Alarm>> alarm_feed;
    std::uint64_t alarm_sequence = 0;
    mutable std::size_t alarm_waiters = 0;
    std::set<int> pending_subscriptions;
    std::deque<Event> events;
    mutable std::condition_variable changed;
    std::mutex lifecycle_mutex;
    mutable std::mutex mutex;
    mutable std::mutex storage_mutex;
    struct PendingMedia {
        std::string device_id;
        MediaKind kind;
        std::string payload;
        std::int64_t received_at;
    };
    std::deque<PendingMedia> media_queue;
    std::size_t media_bytes = 0;
    MediaQueueStats queue_stats;
    std::condition_variable media_changed;
    bool writer_stopping = false;
    std::unique_ptr<detail::Storage> storage;
    std::unique_ptr<mosquitto, decltype(&mosquitto_destroy)> mqtt{nullptr, mosquitto_destroy};
    std::jthread worker;
    std::thread writer;
    bool subscription_failed = false;
    bool dropped_events = false;
    bool ready = false;
    bool disconnect_requested = false;
};

Client::Client(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Client::~Client() { impl_->stop(); }

void Client::start() { impl_->start(); }
void Client::stop() { impl_->stop(); }

bool Client::connected() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->ready;
}

std::uint16_t Client::http_upload_port() const {
    return impl_->put_listener.port();
}

std::vector<Device> Client::list_devices() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->devices;
}

WakeRequest Client::wake(std::string_view device_id, std::string_view request_id,
                         std::int64_t expires_at_ms) {
    return impl_->wake(device_id, request_id, expires_at_ms);
}

std::optional<WakeRequest> Client::get_wake_request(std::string_view request_id) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->requests.find(request_id);
    return it == impl_->requests.end() ? std::nullopt : std::optional(it->second);
}

std::optional<DeviceStatus> Client::get_device_status(std::string_view device_id) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->statuses.find(device_id);
    return it == impl_->statuses.end() ? std::nullopt : std::optional(it->second);
}

std::vector<Alarm> Client::list_alarm_events(std::string_view device_id) const {
    std::lock_guard lock(impl_->mutex);
    std::vector<Alarm> results;
    for (const auto& [key, alarm] : impl_->alarms) {
        if (device_id.empty() || alarm.device_id == device_id) results.push_back(alarm);
    }
    std::ranges::sort(results, {}, &Alarm::received_at_ms);
    return results;
}

AlarmPage Client::get_alarm_feed(std::string_view cursor, std::string_view device_id,
                                std::size_t limit, std::int64_t wait_ms) const {
    return impl_->get_alarm_feed(cursor, device_id, limit, wait_ms);
}

std::vector<Media> Client::list_media(const MediaFilter& filter) const {
    std::lock_guard lock(impl_->storage_mutex);
    return impl_->disk().list(filter);
}

StorageQuotas Client::get_storage_quotas() const {
    std::lock_guard lock(impl_->storage_mutex);
    return impl_->disk().quotas();
}

MediaQueueStats Client::get_media_queue_stats() const {
    std::lock_guard lock(impl_->mutex);
    auto stats = impl_->queue_stats;
    stats.pending = impl_->media_queue.size();
    return stats;
}

void Client::set_storage_quotas(const StorageQuotas& quotas) {
    std::lock_guard lock(impl_->mutex);
    std::lock_guard disk_lock(impl_->storage_mutex);
    impl_->disk().set_quotas(quotas);
    impl_->config.storage.snapshot = quotas.snapshot;
    impl_->config.storage.record = quotas.record;
}

std::optional<Media> Client::get_media(std::string_view media_id) const {
    std::lock_guard lock(impl_->storage_mutex);
    return impl_->disk().get(media_id);
}

std::vector<Event> Client::poll_events(std::int64_t timeout_ms) {
    if (timeout_ms < 0) throw std::invalid_argument("Negative event timeout");
    std::unique_lock lock(impl_->mutex);
    if (timeout_ms != 0) {
        impl_->changed.wait_for(lock, milliseconds(timeout_ms), [this] {
            return !impl_->mqtt || !impl_->events.empty();
        });
    }
    std::vector<Event> results;
    if (impl_->dropped_events) {
        results.push_back({EventKind::error, {}, {}, "Event buffer overflow"});
        impl_->dropped_events = false;
    }
    results.insert(results.end(), std::make_move_iterator(impl_->events.begin()),
                   std::make_move_iterator(impl_->events.end()));
    impl_->events.clear();
    return results;
}

} // namespace sc411

