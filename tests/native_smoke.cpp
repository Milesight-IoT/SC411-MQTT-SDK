#include "sc411_mqtt_sdk/client.h"
#include "../src/storage.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>

namespace {
std::string env_or(const char* name, const char* fallback) {
  if (const char* value = std::getenv(name); value && *value) return value;
  return fallback;
}

template <class Predicate>
bool wait_for(Predicate predicate, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return predicate();
}

bool has_kind(const std::vector<sc411::Media>& media, sc411::MediaKind kind) {
  for (const auto& item : media) if (item.kind == kind) return true;
  return false;
}
std::string fragment(int first, int last) {
  std::string header = "{\"X-Event-ID\":\"split\",\"X-File-Name\":\"split.mp4\","
                       "\"X-File-MD5\":\"e80b5017098950fc58aad83c8c14978e\","
                       "\"Content-Range\":\"" + std::to_string(first) + "-" +
                       std::to_string(last) + "/6\"}";
  header.push_back('\0');
  std::string result(4, '\0');
  result.back() = static_cast<char>(header.size());
  return result + header + std::string("abcdef").substr(first, last - first + 1);
}

std::string photo(std::string_view id, std::string_view base64) {
  return "{\"event_id\":\"" + std::string(id) + "\",\"filename\":\"capture.jpg\",\"base64\":\"" +
         std::string(base64) + "\"}";
}

bool storage_contract(const std::filesystem::path& parent) {
  using namespace sc411;
  constexpr std::int64_t first_seen = 1796169599000; // 2026-12-01 23:59:59 UTC
  StorageConfig config;
  config.root_dir = parent / L"SC411-\u5B58\u50A8";
  config.snapshot = {1, 6};
  config.record = {2, 12};
  config.max_media_bytes = 20;
  config.assembly_timeout_ms = 5000;
  {
    detail::Storage store(config);
    if (store.ingest("AABBCCDDEE02", MediaKind::record, fragment(3, 5), first_seen)) return false;
  }

  detail::Storage store(config);
  if (store.ingest("AABBCCDDEE02", MediaKind::record, fragment(3, 5), first_seen + 1000)) return false;
  const auto record = store.ingest("AABBCCDDEE02", MediaKind::record, fragment(0, 2), first_seen + 2000);
  if (!record || record->received_at_ms != first_seen ||
      record->relative_path.generic_string().find("AABBCCDDEE02/2026/12/01/23/record/") != 0) return false;

  const auto first = store.ingest("CameraSerial", MediaKind::snapshot, photo("old", "YWJjZGVm"), first_seen);
  const auto second = store.ingest("CameraSerial", MediaKind::snapshot, photo("new", "YWJjZGVm"), first_seen + 1);
  if (!first || !second || store.get(first->id) || !store.get(record->id)) return false;
  bool refused = false;
  try {
    (void)store.ingest("CameraSerial", MediaKind::snapshot, photo("oversize", "YWJjZGVmZw=="), first_seen + 2);
  } catch (const std::runtime_error&) {
    refused = true;
  }
  if (!refused || !store.get(second->id)) return false;
  store.maintain(first_seen + 86400002);
  if (store.get(second->id) || !store.get(record->id)) return false;

  auto other = config;
  other.root_dir = parent / "other-root";
  detail::Storage empty_store(other);
  return empty_store.list({}).empty() && store.get(record->id).has_value();
}

bool storage_negative_contract(const std::filesystem::path& parent) {
  using namespace sc411;
  StorageConfig config;
  config.root_dir = parent / L"negative-storage";
  config.snapshot = {1, 64};
  config.record = {1, 64};
  config.max_media_bytes = 64;
  config.assembly_timeout_ms = 1;
  const std::int64_t now = 1796169599000;

  detail::Storage store(config);
  bool malformed = false;
  try {
    (void)store.ingest("negative", MediaKind::snapshot, "{not-json", now);
  } catch (const std::runtime_error&) {
    malformed = true;
  }
  if (!malformed) return false;

  auto checksum = fragment(0, 5);
  const auto digest = checksum.find("e80b5017098950fc58aad83c8c14978e");
  if (digest == std::string::npos) return false;
  checksum.replace(digest, 32, "00000000000000000000000000000000");
  bool bad_checksum = false;
  try {
    (void)store.ingest("negative", MediaKind::record, checksum, now);
  } catch (const std::runtime_error&) {
    bad_checksum = true;
  }
  if (!bad_checksum) return false;

  if (store.ingest("negative", MediaKind::record, fragment(0, 2), now)) return false;
  if (store.ingest("negative", MediaKind::record, fragment(0, 2), now + 1)) return false;
  if (store.ingest("negative", MediaKind::record, fragment(1, 2), now + 1)) return false;
  auto conflict = fragment(0, 2);
  conflict.back() = static_cast<char>(conflict.back() ^ 1);
  bool conflicting_range = false;
  try {
    (void)store.ingest("negative", MediaKind::record, conflict, now + 1);
  } catch (const std::runtime_error&) {
    conflicting_range = true;
  }
  if (!conflicting_range) return false;

  store.maintain(now + 2);
  if (!store.list({}).empty() || !std::filesystem::is_empty(config.root_dir / ".incoming")) return false;

  const auto ready = store.ingest("negative", MediaKind::snapshot, fragment(0, 5), now + 3);
  if (!ready || store.ingest("negative", MediaKind::snapshot, fragment(0, 5), now + 4) ||
      store.list({"negative"}).size() != 1) return false;

  std::string upper_header = "{\"X-Event-ID\":\"upper-md5\",\"X-File-Name\":\"evil.bat\","
                             "\"X-File-MD5\":\"E80B5017098950FC58AAD83C8C14978E\","
                             "\"Content-Range\":\"0-5/6\"}";
  upper_header.push_back('\0');
  std::string upper_chunk(4, '\0');
  upper_chunk.back() = static_cast<char>(upper_header.size());
  upper_chunk += upper_header + "abcdef";
  const auto sanitized = store.ingest("negative", MediaKind::record, upper_chunk, now + 5);
  if (!sanitized || sanitized->relative_path.extension() != ".mp4") return false;
  const auto evil_snap = store.ingest(
      "negative", MediaKind::snapshot,
      "{\"event_id\":\"evil-snap\",\"filename\":\"evil.bat\",\"base64\":\"YWJj\"}", now + 6);
  if (!evil_snap || evil_snap->relative_path.extension() != ".jpg") return false;

  bool locked = false;
  try {
    detail::Storage duplicate(config);
  } catch (const std::runtime_error&) {
    locked = true;
  }
  if (!locked) return false;

  auto relative = config;
  relative.root_dir = "relative-storage";
  bool bad_root = false;
  try {
    detail::Storage invalid(relative);
  } catch (const std::runtime_error&) {
    bad_root = true;
  }
  return bad_root;
}

bool storage_publication_recovery(const std::filesystem::path& parent) {
  using namespace sc411;
  StorageConfig config;
  config.root_dir = parent / "publication-recovery";
  config.snapshot = {1, 64};
  config.record = {1, 64};
  config.max_media_bytes = 64;
  config.assembly_timeout_ms = 5000;
  constexpr std::int64_t now = 1796169599000;
  {
    detail::Storage store(config);
    if (store.ingest("CameraSerial", MediaKind::record, fragment(0, 2), now)) return false;
  }
  const auto incoming = config.root_dir / ".incoming";
  const auto first = std::filesystem::directory_iterator(incoming);
  if (first == std::filesystem::directory_iterator()) return false;
  const auto temp = first->path();
  const auto id = "record-" + temp.stem().string();
  const auto relative = std::filesystem::path("CameraSerial/2026/12/01/23/record") / (id + ".mp4");
  const auto published = config.root_dir / relative;
  {
    // Recreate the interruption window between final rename and index insertion.
    std::ofstream tail(temp, std::ios::binary | std::ios::in | std::ios::out);
    tail.seekp(3);
    tail.write("def", 3);
    tail.close();
    if (!tail) return false;
  }
  std::filesystem::create_directories(published.parent_path());
  std::filesystem::rename(temp, published);
  {
    detail::Storage recovered(config);
    const auto media = recovered.get(id);
    if (!media || media->relative_path != relative || media->size_bytes != 6) return false;
  }
  if (!std::filesystem::remove(published)) return false;
  detail::Storage refreshed(config);
  return !refreshed.get(id) && refreshed.list({}).empty();
}

bool storage_disk_reserve(const std::filesystem::path& parent) {
  using namespace sc411;
  StorageConfig config;
  config.root_dir = parent / "reserve";
  config.snapshot = {1, 64};
  config.record = {1, 64};
  config.max_media_bytes = 64;
  config.assembly_timeout_ms = 5000;
  config.min_free_bytes = std::filesystem::space(parent).capacity;
  detail::Storage store(config);
  try {
    (void)store.ingest("CameraSerial", MediaKind::snapshot, photo("disk", "YWJjZA=="),
                       1796169599000);
  } catch (const std::runtime_error& error) {
    return std::string_view(error.what()).find("storage space") != std::string_view::npos &&
           store.list({}).empty();
  }
  return false;
}

int run_tls_fault(sc411::Config config) {
  sc411::Client client(std::move(config));
  bool observed = false;
  bool ever_connected = false;
  try {
    client.start();
    observed = wait_for([&] {
      ever_connected = ever_connected || client.connected();
      for (const auto& event : client.poll_events(100)) {
        ever_connected = ever_connected || event.kind == sc411::EventKind::connected;
        if (event.kind == sc411::EventKind::error || event.kind == sc411::EventKind::disconnected) {
          observed = true;
        }
      }
      return observed && !client.connected();
    }, 5000);
  } catch (const std::runtime_error&) {
    observed = true;
  }
  client.stop();
  return observed && !ever_connected ? 0 : 20;
}

}

int main() {
  const auto root = std::filesystem::path(env_or("SC411_TEST_ROOT", "native-smoke-media"));
  sc411::Config config;
  config.broker.host = env_or("SC411_TEST_HOST", "127.0.0.1");
  config.broker.port = static_cast<std::uint16_t>(std::stoul(env_or("SC411_TEST_PORT", "1883")));
  config.broker.client_id = "sc411-native-smoke";
  config.broker.ca_file = env_or("SC411_TEST_CA_FILE", "");
  config.storage.root_dir = root;
  config.storage.snapshot.retention_days = 1;
  config.storage.snapshot.max_bytes = 1024 * 1024;
  config.storage.record.retention_days = 1;
  config.storage.record.max_bytes = 1024 * 1024;
  config.storage.max_media_bytes = 2 * 1024 * 1024;
  config.storage.assembly_timeout_ms = 3000;
  config.devices.push_back({"SC411-SN-001", "AA:BB:CC:DD:EE:01",
                            sc411::DeviceIdSource::serial_number, "/message",
                            "SC411SensingCam"});
  config.devices.push_back({"", "AA:BB:CC:DD:EE:02", sc411::DeviceIdSource::mac,
                            "/message-two", "SC411SensingCam"});

  const auto scenario = env_or("SC411_TEST_SCENARIO", "success");
  if (scenario == "bad-ca" || scenario == "bad-hostname") return run_tls_fault(config);

  {
    auto bad = config;
    bad.http_upload.tls_cert_file = "only-cert.pem";
    try { sc411::Client check(bad); return 34; } catch (const std::invalid_argument&) {}

    bad = config;
    bad.http_upload.advertise_scheme = "http";
    bad.http_upload.tls_cert_file = "cert.pem";
    bad.http_upload.tls_key_file = "key.pem";
    try { sc411::Client check(bad); return 35; } catch (const std::invalid_argument&) {}

    bad = config;
    bad.http_upload.advertise_scheme = "https";
    bad.http_upload.advertise_host.clear();
    try { sc411::Client check(bad); return 36; } catch (const std::invalid_argument&) {}

    bad = config;
    bad.http_upload.advertise_host = "127.0.0.1/evil";
    try { sc411::Client check(bad); return 37; } catch (const std::invalid_argument&) {}
  }

  if (scenario == "general") {
    config.http_upload.mode = sc411::MediaPushMode::general;
  } else if (scenario == "aws-s3") {
    config.http_upload.mode = sc411::MediaPushMode::aws_s3;
  } else if (scenario == "https-s3") {
    config.http_upload.mode = sc411::MediaPushMode::aws_s3;
    config.http_upload.advertise_scheme = "https";
    config.http_upload.advertise_host = "127.0.0.1";
    config.http_upload.tls_cert_file = env_or("SC411_TEST_UPLOAD_CERT", "");
    config.http_upload.tls_key_file = env_or("SC411_TEST_UPLOAD_KEY", "");
  }

  sc411::Client client(std::move(config));
  client.start();
  if (scenario == "general" && client.http_upload_port() != 0) {
    std::cerr << "general mode should not start HTTP upload listener\n";
    return 30;
  }
  if (scenario != "general" && client.http_upload_port() == 0) {
    std::cerr << "HTTP upload listener port was not assigned\n";
    return 31;
  }
  if (!wait_for([&] { return client.connected(); }, 5000)) {
    std::cerr << "client did not connect\n";
    return 1;
  }
  const auto devices = client.list_devices();
  if (devices.size() != 2 || devices.front().id != "SC411-SN-001") {
    std::cerr << "configured device is not exposed by the public API\n";
    return 2;
  }

  const auto wake = client.wake("SC411-SN-001", "smoke-wake-1");
  if (wake.request_id != "smoke-wake-1" ||
      (wake.state != sc411::WakeState::accepted &&
       wake.state != sc411::WakeState::broker_acknowledged)) {
    std::cerr << "wake was not accepted\n";
    return 3;
  }
  if (!wait_for([&] {
        const auto saved = client.get_wake_request("smoke-wake-1");
        return saved && saved->state == sc411::WakeState::broker_acknowledged;
      }, 3000)) {
    std::cerr << "wake did not receive a PUBACK-backed state\n";
    return 8;
  }
  const auto duplicate = client.wake("SC411-SN-001", "smoke-wake-1");
  if (duplicate.request_id != "smoke-wake-1" || duplicate.state != sc411::WakeState::broker_acknowledged) {
    std::cerr << "duplicate wake was not idempotent\n";
    return 9;
  }
  const auto expired = client.wake("SC411-SN-001", "smoke-wake-expired",
                                   std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()).count() - 1);
  if (expired.state != sc411::WakeState::expired) {
    std::cerr << "expired wake was not rejected\n";
    return 10;
  }
  const auto second_wake = client.wake("AABBCCDDEE02", "smoke-wake-2");
  if (second_wake.state != sc411::WakeState::accepted &&
      second_wake.state != sc411::WakeState::broker_acknowledged) {
    std::cerr << "MAC-derived device wake was not accepted\n";
    return 11;
  }

  if (scenario == "dual-push" || scenario == "aws-s3" || scenario == "https-s3") {
    const std::size_t expected_cam1 = scenario == "dual-push" ? 5 : 2;
    bool saw_upload_fail = false;
    bool ready = wait_for([&] {
      for (const auto& event : client.poll_events(100)) {
        if (event.kind == sc411::EventKind::error &&
            event.detail.find("curl res: 7") != std::string::npos) {
          saw_upload_fail = true;
        }
      }
      return client.list_media({"SC411-SN-001"}).size() == expected_cam1 &&
             client.list_media({"AABBCCDDEE02"}).size() == 1 &&
             (scenario != "dual-push" || saw_upload_fail);
    }, 15000);
    if (!ready) {
      std::cerr << "dual-push/aws-s3 media did not complete in time\n";
      return 32;
    }
    const auto cam1_media = client.list_media({"SC411-SN-001"});
    for (const auto& item : cam1_media) {
      if (!std::filesystem::exists(root / item.relative_path) || item.size_bytes == 0) {
        std::cerr << "S3/dual-push stored file missing\n";
        return 33;
      }
    }
    client.stop();
    std::cout << "native " << scenario << " smoke passed\n";
    return 0;
  }

  bool got_status = false;
  bool got_alarm = false;
  bool got_snapshot = false;
  bool got_record = false;
  bool saw_identity_error = false;
  bool saw_json_error = false;
  bool saw_checksum_error = false;
  bool saw_marker = false;
  wait_for([&] {
    for (const auto& event : client.poll_events(100)) {
      got_status = got_status || event.kind == sc411::EventKind::status;
      got_alarm = got_alarm || event.kind == sc411::EventKind::alarm;
      got_snapshot = got_snapshot || event.kind == sc411::EventKind::media_ready && event.detail == "snapshot";
      got_record = got_record || event.kind == sc411::EventKind::media_ready && event.detail == "record";
      if (event.kind == sc411::EventKind::error) {
        saw_identity_error = saw_identity_error || event.detail.find("identity") != std::string::npos;
        saw_json_error = saw_json_error || event.detail.find("JSON") != std::string::npos;
        saw_checksum_error = saw_checksum_error || event.detail.find("checksum") != std::string::npos;
      }
    }
    const auto status = client.get_device_status("SC411-SN-001");
    const auto alarms = client.list_alarm_events("SC411-SN-001");
    const auto media = client.list_media({"SC411-SN-001"});
    if (status) got_status = status->json.find("AA:BB:CC:DD:EE:01") != std::string::npos;
    if (!alarms.empty()) got_alarm = alarms.front().event_id == "smoke-event-1" && alarms.front().event_type == "Motion Detection";
    got_snapshot = got_snapshot || has_kind(media, sc411::MediaKind::snapshot);
    got_record = got_record || has_kind(media, sc411::MediaKind::record);
    const auto marker = client.get_device_status("AABBCCDDEE02");
    saw_marker = marker && marker->json.find("after_faults") != std::string::npos;
    const bool base_contract = got_status && got_alarm && got_snapshot && got_record && media.size() >= 3 &&
                               client.list_media({"AABBCCDDEE02"}).size() >= 2;
    return base_contract && (scenario != "protocol" || (saw_identity_error && saw_json_error &&
                                                           saw_checksum_error && saw_marker));
  }, 7000);
  if (!(got_status && got_alarm && got_snapshot && got_record)) {
    std::cerr << "native MQTT status/alarm/media contract was not observed\n";
    return 4;
  }

  if (scenario == "protocol") {
    const auto status = client.get_device_status("AABBCCDDEE02");
    const auto alarms = client.list_alarm_events("SC411-SN-001");
    const auto all_media = client.list_media({});
    if (!saw_identity_error || !saw_json_error || !saw_checksum_error || !saw_marker ||
        all_media.size() != 5 || !status || status->json.find("after_faults") == std::string::npos ||
        alarms.size() != 1) {
      std::cerr << "native protocol fault/recovery contract was not observed\n";
      return 21;
    }
  }

  const auto media = client.list_media({"SC411-SN-001"});
  if (media.size() != 3) {
    std::cerr << "expected snapshot and record media\n";
    return 5;
  }
  for (const auto& item : media) {
    if (item.device_id != "SC411-SN-001" || item.relative_path.empty() || item.size_bytes == 0 ||
        !std::filesystem::exists(root / item.relative_path)) {
      std::cerr << "public media metadata does not point to a stored file\n";
      return 6;
    }
  }
  const auto second_media = client.list_media({"AABBCCDDEE02"});
  if (second_media.size() != 2) {
    std::cerr << "second MAC-derived device media was not isolated\n";
    return 12;
  }
  for (const auto& item : second_media) {
    if ((item.source_name != "fragment.jpg" && item.source_name != "fragment.mp4") ||
        item.device_id != "AABBCCDDEE02" || *item.relative_path.begin() != "AABBCCDDEE02" ||
        !std::filesystem::exists(root / item.relative_path)) {
      std::cerr << "same source filename was not isolated by device path\n";
      return 13;
    }
  }

  client.stop();
  client.start();
  if (!wait_for([&] { return client.connected(); }, 5000) || client.list_media({"SC411-SN-001"}).size() < 2) {
    std::cerr << "media index was not available after restart\n";
    return 7;
  }
  client.stop();
  if (!storage_contract(root)) {
    std::cerr << "storage restart, path, quota or retention contract failed\n";
    return 14;
  }
  if (!storage_negative_contract(root)) {
    std::cerr << "storage negative/recovery contract failed\n";
    return 15;
  }
  if (!storage_publication_recovery(root) || !storage_disk_reserve(root)) {
    std::cerr << "storage publication recovery or disk reserve contract failed\n";
    return 22;
  }
  std::cout << "native MQTT and storage smoke passed\n";
  return 0;
}
