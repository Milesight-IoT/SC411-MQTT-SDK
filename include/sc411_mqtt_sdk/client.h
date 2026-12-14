#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sc411 {

enum class DeviceIdSource { serial_number, mac };
enum class MediaKind { snapshot, record };
enum class MediaPushMode { adaptive, general, aws_s3 };
enum class WakeState { accepted, broker_acknowledged, failed, expired, delivery_unknown };
enum class EventKind { connected, disconnected, status, alarm, wake, media_ready, error, device_discovered };

struct BrokerConfig {
    std::string host;
    std::uint16_t port = 1883;
    std::string client_id;
    std::string username;
    std::string password;
    std::filesystem::path ca_file;
};

struct DeviceConfig {
    std::string serial_number;
    std::string mac;
    DeviceIdSource id_source = DeviceIdSource::mac;
    std::string alarm_prefix;
    std::string wake_prefix;
};

struct MediaQuota {
    std::uint32_t retention_days = 0;
    std::uint64_t max_bytes = 0;
};

struct StorageQuotas {
    MediaQuota snapshot;
    MediaQuota record;
};

struct MediaQueueStats {
    std::size_t pending = 0;
    std::size_t peak_pending = 0;
    std::uint64_t dropped = 0;
};

struct StorageConfig {
    std::filesystem::path root_dir;
    MediaQuota snapshot;
    MediaQuota record;
    std::uint64_t min_free_bytes = 0;
    std::uint64_t max_media_bytes = 0;
    std::int64_t assembly_timeout_ms = 0;
};

struct HttpUploadConfig {
    bool enabled = true;
    MediaPushMode mode = MediaPushMode::adaptive;
    std::string bind_host = "0.0.0.0";
    std::uint16_t port = 0;
    std::string advertise_host;
    std::uint16_t advertise_port = 0;
    std::string advertise_scheme = "http";
    std::int64_t request_ttl_ms = 300000;
    std::int64_t cgi_timeout_ms = 2500;
    std::filesystem::path tls_cert_file;
    std::filesystem::path tls_key_file;
};

struct Config {
    BrokerConfig broker;
    std::vector<DeviceConfig> devices;
    StorageConfig storage;
    std::string discovery_topic;
    std::string discovery_wake_prefix = "SC411SensingCam";
    std::string application_topic;
    HttpUploadConfig http_upload;
};

struct Device {
    std::string id;
    std::string serial_number;
    std::string mac;
    std::int64_t last_seen_at_ms = 0;
};

struct DeviceStatus {
    std::string device_id;
    std::int64_t received_at_ms = 0;
    std::string json;
};

struct Alarm {
    std::string device_id;
    std::string event_id;
    std::string event_type;
    std::int64_t received_at_ms = 0;
    std::string json;
};

struct AlarmPage {
    std::vector<Alarm> events;
    std::string next_cursor;
};

struct WakeRequest {
    std::string request_id;
    std::string device_id;
    WakeState state = WakeState::accepted;
    std::int64_t updated_at_ms = 0;
    std::string error;
};

struct Media {
    std::string id;
    std::string device_id;
    std::string event_id;
    MediaKind kind = MediaKind::snapshot;
    std::filesystem::path relative_path;
    std::string source_name;
    std::uint64_t size_bytes = 0;
    std::int64_t received_at_ms = 0;
};

struct MediaFilter {
    std::string device_id;
    std::optional<MediaKind> kind;
    std::optional<std::int64_t> from_ms;
    std::optional<std::int64_t> until_ms;
    std::size_t limit = 100;
    std::size_t offset = 0;
};

struct Event {
    EventKind kind;
    std::string device_id;
    std::string id;
    std::string detail;
};

class Client {
public:
    explicit Client(Config config);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void start();
    void stop();
    bool connected() const;
    std::uint16_t http_upload_port() const;
    std::vector<Device> list_devices() const;
    WakeRequest wake(std::string_view device_id, std::string_view request_id,
                     std::int64_t expires_at_ms = 0);
    std::optional<WakeRequest> get_wake_request(std::string_view request_id) const;
    std::optional<DeviceStatus> get_device_status(std::string_view device_id) const;
    std::vector<Alarm> list_alarm_events(std::string_view device_id = {}) const;
    AlarmPage get_alarm_feed(std::string_view cursor = {}, std::string_view device_id = {},
                             std::size_t limit = 100, std::int64_t wait_ms = 0) const;
    StorageQuotas get_storage_quotas() const;
    MediaQueueStats get_media_queue_stats() const;
    void set_storage_quotas(const StorageQuotas& quotas);
    std::vector<Media> list_media(const MediaFilter& filter = {}) const;
    std::optional<Media> get_media(std::string_view media_id) const;
    std::vector<Event> poll_events(std::int64_t timeout_ms = 0);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sc411

