#pragma once

#include "sc411_mqtt_sdk/client.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sc411::detail {

class Storage {
public:
  explicit Storage(const StorageConfig &config);
  ~Storage();
  Storage(const Storage &) = delete;
  Storage &operator=(const Storage &) = delete;

  std::optional<Media> ingest(const std::string &device_id, MediaKind kind,
                              std::string_view payload,
                              std::int64_t received_at_ms);
  std::optional<Media> ingest_file(const std::string &device_id, MediaKind kind,
                                   const std::string &event_id,
                                   const std::string &source_name,
                                   const std::filesystem::path &temp_file,
                                   std::uint64_t size_bytes,
                                   std::int64_t received_at_ms,
                                   std::string_view expected_md5 = {});
  bool has_media(const std::string &device_id, MediaKind kind,
                 const std::string &event_id,
                 const std::string &source_name) const;
  std::filesystem::path incoming_dir() const { return canonical_incoming_; }
  std::vector<Media> list(const MediaFilter &filter) const;
  std::optional<Media> get(std::string_view id) const;
  StorageQuotas quotas() const { return {config_.snapshot, config_.record}; }
  void set_quotas(const StorageQuotas &quotas);
  void maintain(std::int64_t now_ms);

private:
  void sync_counters();
  void evict_to_budget_locked(MediaKind kind, std::uint64_t target_bytes,
                              std::vector<std::filesystem::path> &pending_unlinks,
                              bool strict);
  void ensure_dir_cached(const std::filesystem::path &rel_parent,
                         const std::string &parent_key);
  void maintain_locked(std::int64_t now_ms,
                       std::vector<std::filesystem::path> &pending_unlinks);
  Media publish_file(const std::string &device_id, MediaKind kind,
                     const std::string &id, const std::string &event_id,
                     const std::string &source_name,
                     const std::filesystem::path &temp_path,
                     std::uint64_t size_bytes, std::int64_t timestamp_ms,
                     const std::string &digest,
                     std::vector<std::filesystem::path> &pending_unlinks,
                     std::filesystem::path &moved_final);

  StorageConfig config_;
  std::filesystem::path root_;
  std::filesystem::path canonical_root_;
  std::filesystem::path canonical_incoming_;
  std::array<std::uint64_t, 2> used_bytes_{0, 0};
  std::uint64_t assembly_count_ = 0;
  std::unordered_set<std::string> created_dirs_;
  void *db_ = nullptr;
  void *lock_ = nullptr;
};

} // namespace sc411::detail
