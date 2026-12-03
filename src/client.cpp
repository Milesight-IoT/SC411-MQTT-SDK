#include "sc411_mqtt_sdk/client.h"
#include "storage.h"

#include <cJSON.h>
#include <mosquitto.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <iomanip>
#include <limits>
#include <map>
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

enum class Message { alarm, status, snapshot, record };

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
            const auto wake_topic = camera.wake_prefix + "/wake/" + mac;
            validate_topic(wake_topic);
            wake_topics.emplace(id, wake_topic);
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

    void start() {
        std::lock_guard lifecycle(lifecycle_mutex);
        std::unique_lock lock(mutex);
        if (mqtt) return;
        auto disk = std::make_unique<detail::Storage>(config.storage);
        disk->maintain(now_ms());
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
        disconnect_requested = false;
        queue_stats = {};
        writer_stopping = false;
        try {
            writer = std::thread([this] { write_media(); });
            worker = std::jthread([this](std::stop_token stop) { run(stop); });
        } catch (...) {
            writer_stopping = true;
            media_changed.notify_one();
            lock.unlock();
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
            worker.request_stop();
        }
        worker.join();
        {
            std::lock_guard lock(mutex);
            writer_stopping = true;
            media_changed.notify_one();
        }
        writer.join();
        std::lock_guard lock(mutex);
        mqtt.reset();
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
            for (const auto& item : batch) {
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
                }
            }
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
        std::lock_guard lock(mutex);
        ready = false;
        pending_subscriptions.clear();
        for (const auto& item : outbound_publishes) {
            if (item.is_wake) {
                update_wake(item.request_id, WakeState::delivery_unknown, "MQTT connection ended before PUBACK");
            }
        }
        outbound_publishes.clear();
        for (const auto& [mid, item] : publishing) {
            update_wake(item.id, WakeState::delivery_unknown, "MQTT connection ended before PUBACK");
        }
        publishing.clear();
        emit({EventKind::disconnected, {}, {}, std::move(disconnect_reason)});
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
        if (!config.discovery_wake_prefix.empty()) {
            wake_topics.emplace(normalized, config.discovery_wake_prefix + "/wake/" + normalized);
        }
        devices.push_back({normalized, std::string(serial), normalized, received_at});
        emit({EventKind::device_discovered, normalized, {}, {}});
        return &devices.back();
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
            if (route != routes.end()) {
                kind = route->second.kind;
                selected = &identify(route->second, json.get());
            } else {
                bool matches = false;
                if (config.discovery_topic.empty() || topic == application_result ||
                    topic == "/api/v1/uplink" || topic == "/api/v1/downlink" ||
                    mosquitto_topic_matches_sub(config.discovery_topic.c_str(), message.topic, &matches)
                        != MOSQ_ERR_SUCCESS || !matches) return;
                const auto slash = topic.rfind('/');
                const auto suffix = slash == topic.npos ? std::string_view{} : topic.substr(slash + 1);
                if (suffix == "result" || suffix == "message") return;
                if (suffix == "status") kind = Message::status;
                if (suffix == "snapshot") kind = Message::snapshot;
                if (suffix == "record") kind = Message::record;
                const auto root = kind == Message::alarm ? topic : topic.substr(0, slash);
                if (root.empty()) return;
                selected = discovered_device(kind, root, json.get(), received_at);
                if (!selected) return;
            }
            auto& device = *selected;
            device_id = device.id;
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
            Alarm alarm{device.id, std::string(id), std::string(field(json.get(), "event_type")),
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
    };

    Config config;
    const std::string alarm_epoch = alarm_feed_epoch();
    std::vector<Device> devices;
    std::map<std::string, Route, std::less<>> routes;
    std::map<std::string, std::size_t, std::less<>> discovered_routes;
    std::set<std::string, std::less<>> conflicting_routes;
    std::string application_request;
    std::string application_result;
    std::set<std::string> application_pending;
    std::map<std::string, std::string, std::less<>> wake_topics;
    std::map<std::string, WakeRequest, std::less<>> requests;
    std::deque<std::string> request_order;
    std::map<int, PendingWake> publishing;
    std::deque<OutboundPublish> outbound_publishes;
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

