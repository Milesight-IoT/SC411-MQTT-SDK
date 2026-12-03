#pragma once

#include "sc411_mqtt_sdk/client.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
  std::vector<Media> list(const MediaFilter &filter) const;
  std::optional<Media> get(std::string_view id) const;
  StorageQuotas quotas() const { return {config_.snapshot, config_.record}; }
  void set_quotas(const StorageQuotas &quotas);
  void maintain(std::int64_t now_ms);

private:
  StorageConfig config_;
  std::filesystem::path root_;
  void *db_ = nullptr;
  void *lock_ = nullptr;
};

} // namespace sc411::detail
