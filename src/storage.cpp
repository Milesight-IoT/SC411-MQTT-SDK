#include "storage.h"

#include <cJSON.h>
#include <openssl/evp.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace sc411::detail {
namespace {

sqlite3 *db(void *value) { return static_cast<sqlite3 *>(value); }

std::string utf8_path(const std::filesystem::path &path) {
  const auto bytes = path.u8string();
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

void exec(sqlite3 *connection, const char *sql) {
  char *error = nullptr;
  if (sqlite3_exec(connection, sql, nullptr, nullptr, &error) != SQLITE_OK) {
    std::string message = error ? error : "sqlite error";
    sqlite3_free(error);
    throw std::runtime_error(message);
  }
}

struct Statement {
  sqlite3_stmt *value = nullptr;
  Statement(sqlite3 *connection, const char *sql) {
    if (sqlite3_prepare_v2(connection, sql, -1, &value, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(connection));
  }
  ~Statement() { sqlite3_finalize(value); }
};

std::size_t kind_index(MediaKind kind) {
  return kind == MediaKind::snapshot ? 0 : 1;
}
std::string kind_name(MediaKind kind) {
  return kind == MediaKind::snapshot ? "snapshot" : "record";
}
MediaKind parse_kind(const char *value) {
  return std::string(value) == "record" ? MediaKind::record
                                        : MediaKind::snapshot;
}

std::uint64_t hash_text(std::string_view text) {
  std::uint64_t value = 1469598103934665603ULL;
  for (unsigned char c : text)
    value = (value ^ c) * 1099511628211ULL;
  return value;
}

std::string hex(std::uint64_t value) {
  static constexpr char kHex[] = "0123456789abcdef";
  char buf[16];
  int pos = 16;
  do {
    buf[--pos] = kHex[value & 0xF];
    value >>= 4;
  } while (value != 0);
  return std::string(buf + pos, static_cast<std::size_t>(16 - pos));
}

std::string lowercase_ascii(std::string value) {
  for (char &c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

std::filesystem::path resolve_under_root(const std::filesystem::path &canonical_base,
                                           const std::filesystem::path &relative) {
  if (relative.empty() || relative.is_absolute() || relative.has_root_name()) {
    throw std::runtime_error("storage index path escapes root");
  }
  const auto target = std::filesystem::weakly_canonical(canonical_base / relative);
  const auto rel = target.lexically_relative(canonical_base);
  if (rel.empty() || rel == "." || *rel.begin() == "..") {
    throw std::runtime_error("storage index path escapes root");
  }
  return target;
}

std::filesystem::path resolve_new_under_root(const std::filesystem::path &canonical_base,
                                             const std::filesystem::path &relative) {
  if (relative.empty() || relative.is_absolute() || relative.has_root_name()) {
    throw std::runtime_error("storage index path escapes root");
  }
  const auto normalized = (canonical_base / relative).lexically_normal();
  const auto rel = normalized.lexically_relative(canonical_base);
  if (rel.empty() || rel == "." || *rel.begin() == "..") {
    throw std::runtime_error("storage index path escapes root");
  }
  std::error_code ec;
  if (std::filesystem::is_symlink(std::filesystem::symlink_status(normalized, ec))) {
    throw std::runtime_error("storage index path escapes root");
  }
  return normalized;
}

void ensure_safe_parent(const std::filesystem::path &canonical_base,
                        const std::filesystem::path &rel_parent) {
  auto current = canonical_base;
  std::error_code ec;
  for (const auto &part : rel_parent) {
    if (part.empty() || part == ".") continue;
    if (part == "..") throw std::runtime_error("storage index path escapes root");
    current /= part;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(current, ec))) {
      throw std::runtime_error("storage index path escapes root");
    }
  }
  const auto target_parent = (canonical_base / rel_parent).lexically_normal();
  std::filesystem::create_directories(target_parent);
  const auto resolved = std::filesystem::weakly_canonical(target_parent);
  const auto rel = resolved.lexically_relative(canonical_base);
  if (rel.empty() || rel == "." || *rel.begin() == "..") {
    throw std::runtime_error("storage index path escapes root");
  }
}

struct Transaction {
  sqlite3 *conn = nullptr;
  bool active = false;
  explicit Transaction(sqlite3 *c) : conn(c) {
    exec(conn, "BEGIN IMMEDIATE");
    active = true;
  }
  void commit() {
    if (!active) return;
    exec(conn, "COMMIT");
    active = false;
  }
  ~Transaction() {
    if (active) {
      char *err = nullptr;
      sqlite3_exec(conn, "ROLLBACK", nullptr, nullptr, &err);
      if (err) sqlite3_free(err);
    }
  }
};

bool move_replace(const std::filesystem::path &from,
                  const std::filesystem::path &to, std::error_code &ec) {
#ifdef _WIN32
  if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    ec.clear();
    return true;
  }
  ec.assign(static_cast<int>(GetLastError()), std::system_category());
  return false;
#else
  std::filesystem::rename(from, to, ec);
  return !ec;
#endif
}

void unlink_pending(const std::vector<std::filesystem::path> &paths) {
  for (const auto &path : paths) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
}

Media read_media_row(sqlite3_stmt *stmt) {
  Media m;
  m.id = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
  m.device_id = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
  m.event_id = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 2));
  m.kind = parse_kind(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
  m.relative_path = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 4));
  m.source_name = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 5));
  m.size_bytes = sqlite3_column_int64(stmt, 6);
  m.received_at_ms = sqlite3_column_int64(stmt, 7);
  return m;
}

std::string md5_impl(const std::filesystem::path &path, bool required) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    if (required) throw std::runtime_error("md5 init failed");
    return {};
  }
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
      EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestInit_ex(context.get(), EVP_md5(), nullptr) != 1) {
    if (required) throw std::runtime_error("md5 init failed");
    return {};
  }
  std::array<char, 64 * 1024> buffer{};
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (input.gcount() &&
        EVP_DigestUpdate(context.get(), buffer.data(),
                         static_cast<std::size_t>(input.gcount())) != 1) {
      if (required) throw std::runtime_error("md5 update failed");
      return {};
    }
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest, &length) != 1) {
    if (required) throw std::runtime_error("md5 finish failed");
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(static_cast<std::size_t>(length) * 2, '\0');
  for (unsigned int i = 0; i < length; ++i) {
    out[static_cast<std::size_t>(i) * 2] = kHex[(digest[i] >> 4) & 0x0F];
    out[static_cast<std::size_t>(i) * 2 + 1] = kHex[digest[i] & 0x0F];
  }
  return out;
}

std::string md5(const std::filesystem::path &path) {
  return md5_impl(path, true);
}

std::string md5_optional(const std::filesystem::path &path) {
  return md5_impl(path, false);
}

bool valid_md5(std::string_view value) {
  if (value.size() != 32)
    return false;
  return std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  });
}

std::optional<std::vector<unsigned char>> base64(std::string_view text) {
  if (text.empty() || text.size() % 4)
    return std::nullopt;
  auto digit = [](char c) {
    if (c >= 'A' && c <= 'Z')
      return c - 'A';
    if (c >= 'a' && c <= 'z')
      return c - 'a' + 26;
    if (c >= '0' && c <= '9')
      return c - '0' + 52;
    if (c == '+')
      return 62;
    if (c == '/')
      return 63;
    return -1;
  };
  std::vector<unsigned char> result;
  result.reserve(text.size() * 3 / 4);
  for (std::size_t i = 0; i < text.size(); i += 4) {
    int a = digit(text[i]), b = digit(text[i + 1]);
    if (a < 0 || b < 0)
      return std::nullopt;
    int c = text[i + 2] == '=' ? 0 : digit(text[i + 2]),
        d = text[i + 3] == '=' ? 0 : digit(text[i + 3]);
    if (c < 0 || d < 0 || (text[i + 2] == '=' && text[i + 3] != '=') ||
        (i + 4 != text.size() && (text[i + 2] == '=' || text[i + 3] == '=')))
      return std::nullopt;
    std::uint32_t n = (a << 18) | (b << 12) | (c << 6) | d;
    result.push_back(static_cast<unsigned char>(n >> 16));
    if (text[i + 2] != '=')
      result.push_back(static_cast<unsigned char>(n >> 8));
    if (text[i + 3] != '=')
      result.push_back(static_cast<unsigned char>(n));
  }
  return result;
}

struct Chunk {
  std::string event, name, md5, type;
  std::size_t start = 0, end = 0, total = 0;
  std::vector<unsigned char> bytes;
  bool complete = false;
};

std::optional<std::string> json_string(cJSON *object, const char *name) {
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
  return cJSON_IsString(item) ? std::optional<std::string>(item->valuestring)
                              : std::nullopt;
}

std::optional<std::size_t> number(std::string_view value) {
  if (value.empty())
    return std::nullopt;
  std::size_t result = 0;
  for (char c : value) {
    if (c < '0' || c > '9')
      return std::nullopt;
    const auto digit = static_cast<std::size_t>(c - '0');
    if (result > (static_cast<std::size_t>(-1) - digit) / 10)
      return std::nullopt;
    result = result * 10 + digit;
  }
  return result;
}

std::optional<Chunk> parse(std::string_view payload) {
  if (payload.size() >= 6) {
    auto read = [&](bool little) {
      std::uint32_t n = 0;
      for (int i = 0; i < 4; ++i)
        n |= static_cast<std::uint32_t>(static_cast<unsigned char>(payload[i]))
             << (little ? i * 8 : (3 - i) * 8);
      return n;
    };
    std::uint32_t length = read(false);
    if (length == 0 || length > payload.size() - 4)
      length = read(true);
    if (length && length <= payload.size() - 4) {
      const auto end = payload.substr(4, length).find('\0');
      const auto json =
          payload.substr(4, end == std::string_view::npos ? length : end);
      cJSON *object = cJSON_ParseWithLength(json.data(), json.size());
      if (object) {
        Chunk result;
        result.type = json_string(object, "Content-Type").value_or("");
        result.event = json_string(object, "X-Event-ID").value_or("");
        result.name = json_string(object, "X-File-Name").value_or("");
        result.md5 = lowercase_ascii(json_string(object, "X-File-MD5").value_or(""));
        const auto range = json_string(object, "Content-Range");
        cJSON_Delete(object);
        if (range) {
          const auto dash = range->find('-'), slash = range->find('/');
          if (dash != std::string::npos && slash != std::string::npos) {
            auto a = number(range->substr(0, dash)),
                 b = number(range->substr(dash + 1, slash - dash - 1)),
                 total = number(range->substr(slash + 1));
            if (a && b && total && *a <= *b && *b < *total &&
                *b - *a + 1 == payload.size() - 4 - length) {
              result.start = *a;
              result.end = *b;
              result.total = *total;
              result.bytes.assign(payload.begin() + 4 + length, payload.end());
              return result;
            }
          }
        }
      }
    }
  }
  cJSON *object = cJSON_ParseWithLength(payload.data(), payload.size());
  if (!object)
    return std::nullopt;
  const auto event = json_string(object, "event_id"),
             name = json_string(object, "filename"),
             encoded = json_string(object, "base64");
  cJSON_Delete(object);
  if (!event || !name || !encoded)
    return std::nullopt;
  auto bytes = base64(*encoded);
  if (!bytes || bytes->empty())
    return std::nullopt;
  Chunk result;
  result.event = *event;
  result.name = *name;
  result.type = "image/jpeg";
  result.md5 = "";
  result.start = 0;
  result.end = bytes->size() - 1;
  result.total = bytes->size();
  result.bytes = std::move(*bytes);
  result.complete = true;
  return result;
}

std::vector<std::pair<std::size_t, std::size_t>>
parse_ranges(const std::string &ranges) {
  std::vector<std::pair<std::size_t, std::size_t>> values;
  std::stringstream in(ranges);
  std::string token;
  while (std::getline(in, token, ',')) {
    const auto dash = token.find('-');
    if (dash == std::string::npos)
      continue;
    const auto a = number(token.substr(0, dash));
    const auto b = number(token.substr(dash + 1));
    if (a && b && *a <= *b)
      values.emplace_back(*a, *b);
  }
  return values;
}

std::string ranges_add(std::string ranges, std::size_t start, std::size_t end) {
  auto values = parse_ranges(ranges);
  values.emplace_back(start, end);
  std::sort(values.begin(), values.end());
  std::vector<std::pair<std::size_t, std::size_t>> merged;
  for (const auto &[a, b] : values) {
    if (merged.empty() ||
        (a > merged.back().second && a - merged.back().second > 1)) {
      merged.emplace_back(a, b);
    } else if (b > merged.back().second) {
      merged.back().second = b;
    }
  }
  std::string out;
  for (const auto &[a, b] : merged) {
    if (!out.empty())
      out.push_back(',');
    out += std::to_string(a) + "-" + std::to_string(b);
  }
  return out;
}
bool ranges_complete(const std::string &ranges, std::size_t total) {
  auto values = parse_ranges(ranges);
  std::sort(values.begin(), values.end());
  std::size_t cursor = 0;
  for (auto [a, b] : values) {
    if (a > cursor)
      return false;
    if (b + 1 > cursor)
      cursor = b + 1;
  }
  return cursor == total;
}

bool ranges_covers(const std::string &ranges, std::size_t start,
                   std::size_t end) {
  if (ranges.empty() || start > end)
    return false;
  auto values = parse_ranges(ranges);
  std::sort(values.begin(), values.end());
  std::size_t cursor = start;
  for (const auto &[a, b] : values) {
    if (b < cursor)
      continue;
    if (a > cursor)
      return false;
    if (b >= end)
      return true;
    cursor = b + 1;
  }
  return false;
}

bool ranges_conflict(const std::string &ranges, std::size_t start,
                     std::size_t end, const std::filesystem::path &path,
                     const std::vector<unsigned char> &bytes) {
  std::ifstream file(path, std::ios::binary);
  if (!file)
    return false;
  std::stringstream input(ranges);
  std::string token;
  while (std::getline(input, token, ',')) {
    const auto dash = token.find('-');
    if (dash == std::string::npos)
      continue;
    const auto old_start = number(token.substr(0, dash));
    const auto old_end = number(token.substr(dash + 1));
    if (!old_start || !old_end || *old_end < start || end < *old_start)
      continue;
    const auto overlap_start = (std::max)(start, *old_start);
    const auto overlap_end = (std::min)(end, *old_end);
    std::array<unsigned char, 64 * 1024> existing;
    file.seekg(static_cast<std::streamoff>(overlap_start));
    std::size_t offset = overlap_start;
    std::size_t remaining = overlap_end - overlap_start + 1;
    while (remaining != 0) {
      const auto size = (std::min)(remaining, existing.size());
      file.read(reinterpret_cast<char *>(existing.data()),
                static_cast<std::streamsize>(size));
      if (!file || !std::equal(existing.data(), existing.data() + size,
                               bytes.data() + (offset - start)))
        return true;
      offset += size;
      remaining -= size;
    }
  }
  return false;
}

std::string kind_path(MediaKind kind) {
  return kind == MediaKind::snapshot ? "snapshot" : "record";
}
std::string extension(const std::string &name, MediaKind kind) {
  auto p = name.find_last_of('.');
  if (p != std::string::npos && p + 1 < name.size()) {
    const auto suffix = lowercase_ascii(name.substr(p));
    if (kind == MediaKind::snapshot) {
      if (suffix == ".jpg" || suffix == ".jpeg" || suffix == ".png")
        return suffix;
    } else {
      if (suffix == ".mp4" || suffix == ".mkv" || suffix == ".avi" ||
          suffix == ".ts" || suffix == ".mov")
        return suffix;
    }
  }
  return kind == MediaKind::snapshot ? ".jpg" : ".mp4";
}
std::filesystem::path relative_path(const std::string &device, MediaKind kind,
                                    const std::string &id,
                                    const std::string &name, std::int64_t ms) {
  std::time_t seconds = static_cast<std::time_t>(ms / 1000);
  std::tm utc{};
#ifdef _WIN32
  if (gmtime_s(&utc, &seconds) != 0)
    throw std::runtime_error("invalid media timestamp");
#else
  if (gmtime_r(&seconds, &utc) == nullptr)
    throw std::runtime_error("invalid media timestamp");
#endif
  char date_dir[32];
  std::snprintf(date_dir, sizeof(date_dir), "/%04d/%02d/%02d/%02d/",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour);
  return device + date_dir + kind_path(kind) + "/" + id + extension(name, kind);
}

} // namespace

Storage::Storage(const StorageConfig &config)
    : config_(config), root_(config.root_dir) {
  if (root_.empty() || !root_.is_absolute())
    throw std::runtime_error("storage root must be absolute");
  if (!config_.snapshot.retention_days || !config_.snapshot.max_bytes ||
      !config_.record.retention_days || !config_.record.max_bytes ||
      !config_.max_media_bytes || config_.assembly_timeout_ms <= 0)
    throw std::invalid_argument("Positive media limits are required");
  std::filesystem::create_directories(root_);
  canonical_root_ = std::filesystem::weakly_canonical(root_);
  const auto incoming_dir = root_ / ".incoming";
  std::filesystem::create_directories(incoming_dir);
  canonical_incoming_ = std::filesystem::weakly_canonical(incoming_dir);
  const auto lock_path = root_ / ".sc411-media.lock";
#ifdef _WIN32
  HANDLE handle =
      CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                  OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    throw std::runtime_error("storage root is locked");
  lock_ = handle;
#else
  int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
  if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error("storage root is locked");
  lock_ = reinterpret_cast<void *>(static_cast<intptr_t>(fd));
#endif
  try {
    if (sqlite3_open(utf8_path(root_ / "index.sqlite3").c_str(),
                     reinterpret_cast<sqlite3 **>(&db_)) != SQLITE_OK)
      throw std::runtime_error("cannot open storage index");
    exec(db(db_),
         "PRAGMA journal_mode=WAL;"
         "PRAGMA synchronous=NORMAL;"
         "PRAGMA temp_store=MEMORY;"
         "PRAGMA busy_timeout=5000;"
         "CREATE TABLE IF NOT EXISTS media(id TEXT "
         "PRIMARY KEY,device_id TEXT,event_id TEXT,kind TEXT,relative_path "
         "TEXT,source_name TEXT,size_bytes INTEGER,received_at_ms INTEGER,md5 "
         "TEXT); CREATE INDEX IF NOT EXISTS media_order ON "
         "media(kind,received_at_ms,id); CREATE TABLE IF NOT EXISTS "
         "assemblies(key TEXT PRIMARY KEY,device_id TEXT,event_id TEXT,kind "
         "TEXT,source_name TEXT,content_type TEXT,md5 TEXT,total_bytes "
         "INTEGER,received_at_ms INTEGER,temp_path TEXT,ranges TEXT);");
    Statement stale(db(db_),
                    "SELECT "
                    "key,device_id,event_id,kind,source_name,md5,total_bytes,"
                    "received_at_ms,temp_path FROM assemblies");
    while (sqlite3_step(stale.value) == SQLITE_ROW) {
      const auto *path =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 8));
      const auto *key =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 0));
      const auto *device =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 1));
      const auto *event =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 2));
      const auto *kind_text =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 3));
      const auto *name =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 4));
      const auto *digest =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 5));
      const auto total =
          static_cast<std::uint64_t>(sqlite3_column_int64(stale.value, 6));
      const auto received = sqlite3_column_int64(stale.value, 7);
      const auto media_kind = kind_text && std::string(kind_text) == "record"
                                  ? MediaKind::record
                                  : MediaKind::snapshot;
      const auto id = kind_name(media_kind) + "-" + (key ? key : "");
      const auto rel_path = relative_path(device ? device : "", media_kind,
                                          id, name ? name : "", received);
      const auto final = resolve_under_root(canonical_root_, rel_path);
      const auto temp = (path && *path) ? resolve_under_root(canonical_root_, path)
                                        : std::filesystem::path{};
      const auto expected_digest = lowercase_ascii(digest ? digest : "");
      if ((temp.empty() || !std::filesystem::exists(temp)) &&
          std::filesystem::exists(final) &&
          std::filesystem::file_size(final) == total &&
          (expected_digest.empty() || md5(final) == expected_digest)) {
        Statement add(
            db(db_),
            "INSERT OR IGNORE INTO media VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
        sqlite3_bind_text(add.value, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(add.value, 2, device, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(add.value, 3, event, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(add.value, 4, kind_text, -1, SQLITE_TRANSIENT);
        const auto rel = rel_path.generic_string();
        sqlite3_bind_text(add.value, 5, rel.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(add.value, 6, name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(add.value, 7, static_cast<sqlite3_int64>(total));
        sqlite3_bind_int64(add.value, 8, received);
        sqlite3_bind_text(add.value, 9, expected_digest.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(add.value) != SQLITE_DONE)
          throw std::runtime_error(sqlite3_errmsg(db(db_)));
      }
      if (temp.empty() || !std::filesystem::exists(temp)) {
        Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
        sqlite3_bind_text(remove.value, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_step(remove.value);
      }
    }
    const auto incoming = root_ / ".incoming";
    if (std::filesystem::exists(incoming)) {
      std::error_code ec;
      for (const auto &entry : std::filesystem::directory_iterator(incoming, ec)) {
        const auto filename = entry.path().filename().string();
        if (filename.starts_with("put-") && filename.ends_with(".part")) {
          std::filesystem::remove(entry.path(), ec);
        }
      }
    }
    Statement indexed(db(db_), "SELECT id,relative_path FROM media");
    while (sqlite3_step(indexed.value) == SQLITE_ROW) {
      const auto *id =
          reinterpret_cast<const char *>(sqlite3_column_text(indexed.value, 0));
      const auto *path =
          reinterpret_cast<const char *>(sqlite3_column_text(indexed.value, 1));
      if (path && *path && std::filesystem::exists(resolve_under_root(canonical_root_, path)))
        continue;
      Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
      sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
      sqlite3_step(remove.value);
    }
    sync_counters();
  } catch (...) {
    if (db_) {
      sqlite3_close(db(db_));
      db_ = nullptr;
    }
#ifdef _WIN32
    CloseHandle(static_cast<HANDLE>(lock_));
    lock_ = nullptr;
#else
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(lock_));
    flock(fd, LOCK_UN);
    close(fd);
    lock_ = nullptr;
#endif
    throw;
  }
}

Storage::~Storage() {
  if (db_)
    sqlite3_close(db(db_));
#ifdef _WIN32
  if (lock_) {
    CloseHandle(static_cast<HANDLE>(lock_));
  }
#else
  if (lock_) {
    int fd = static_cast<int>(reinterpret_cast<intptr_t>(lock_));
    flock(fd, LOCK_UN);
    close(fd);
  }
#endif
}

void Storage::sync_counters() {
  used_bytes_ = {0, 0};
  Statement sum(db(db_),
                "SELECT kind, COALESCE(SUM(size_bytes),0) FROM media GROUP BY kind");
  while (sqlite3_step(sum.value) == SQLITE_ROW) {
    const auto *k = reinterpret_cast<const char *>(sqlite3_column_text(sum.value, 0));
    const auto bytes = static_cast<std::uint64_t>(sqlite3_column_int64(sum.value, 1));
    used_bytes_[kind_index(parse_kind(k ? k : "snapshot"))] = bytes;
  }
  Statement count(db(db_), "SELECT COUNT(*) FROM assemblies");
  assembly_count_ = sqlite3_step(count.value) == SQLITE_ROW
                        ? static_cast<std::uint64_t>(sqlite3_column_int64(count.value, 0))
                        : 0;
}

void Storage::evict_to_budget_locked(MediaKind kind, std::uint64_t target_bytes,
                                     std::vector<std::filesystem::path> &pending_unlinks,
                                     bool strict) {
  const auto kn = kind_name(kind);
  const auto idx = kind_index(kind);
  while (used_bytes_[idx] > target_bytes) {
    Statement oldest(db(db_), "SELECT id,relative_path,size_bytes FROM media WHERE "
                              "kind=?1 ORDER BY received_at_ms,id LIMIT 1");
    sqlite3_bind_text(oldest.value, 1, kn.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(oldest.value) != SQLITE_ROW) {
      if (strict) throw std::runtime_error("media quota cannot be satisfied");
      break;
    }
    const auto old_id = reinterpret_cast<const char *>(sqlite3_column_text(oldest.value, 0));
    const auto old_path = reinterpret_cast<const char *>(sqlite3_column_text(oldest.value, 1));
    const auto old_size = static_cast<std::uint64_t>(sqlite3_column_int64(oldest.value, 2));
    pending_unlinks.push_back(resolve_under_root(canonical_root_, old_path ? old_path : ""));
    Statement remove_old(db(db_), "DELETE FROM media WHERE id=?1");
    sqlite3_bind_text(remove_old.value, 1, old_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(remove_old.value) != SQLITE_DONE)
      throw std::runtime_error(sqlite3_errmsg(db(db_)));
    used_bytes_[idx] = used_bytes_[idx] < old_size ? 0 : used_bytes_[idx] - old_size;
  }
}

void Storage::ensure_dir_cached(const std::filesystem::path &rel_parent,
                                const std::string &parent_key) {
  constexpr std::size_t kMaxCreatedDirs = 4096;
  if (created_dirs_.contains(parent_key)) return;
  if (created_dirs_.size() >= kMaxCreatedDirs) created_dirs_.clear();
  ensure_safe_parent(canonical_root_, rel_parent);
  created_dirs_.insert(parent_key);
}

Media Storage::publish_file(const std::string &device_id, MediaKind kind,
                            const std::string &id, const std::string &event_id,
                            const std::string &source_name,
                            const std::filesystem::path &temp_path,
                            std::uint64_t size_bytes, std::int64_t timestamp_ms,
                            const std::string &digest,
                            std::vector<std::filesystem::path> &pending_unlinks,
                            std::filesystem::path &moved_final) {
  const auto kn = kind_name(kind);
  const auto idx = kind_index(kind);
  const auto &quota = kind == MediaKind::snapshot ? config_.snapshot : config_.record;
  if (quota.max_bytes && used_bytes_[idx] + size_bytes > quota.max_bytes) {
    evict_to_budget_locked(kind, quota.max_bytes - size_bytes, pending_unlinks, true);
  }
  const auto rel =
      relative_path(device_id, kind, id, source_name, timestamp_ms);
  const auto final = resolve_new_under_root(canonical_root_, rel);
  const auto parent_key = final.parent_path().string();
  ensure_dir_cached(rel.parent_path(), parent_key);
  std::error_code rename_ec;
  if (!move_replace(temp_path, final, rename_ec)) {
    created_dirs_.erase(parent_key);
    ensure_dir_cached(rel.parent_path(), parent_key);
    rename_ec.clear();
    if (!move_replace(temp_path, final, rename_ec))
      throw std::runtime_error("media publish failed");
  }
  moved_final = final;
  Statement insert(db(db_),
                   "INSERT INTO media VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
  sqlite3_bind_text(insert.value, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 2, device_id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 4, kn.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 5, rel.generic_string().c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 6, source_name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(insert.value, 7, static_cast<sqlite3_int64>(size_bytes));
  sqlite3_bind_int64(insert.value, 8, timestamp_ms);
  sqlite3_bind_text(insert.value, 9, digest.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(insert.value) != SQLITE_DONE)
    throw std::runtime_error(sqlite3_errmsg(db(db_)));
  used_bytes_[idx] += size_bytes;
  Media result;
  result.id = id;
  result.device_id = device_id;
  result.event_id = event_id;
  result.kind = kind;
  result.relative_path = rel;
  result.source_name = source_name;
  result.size_bytes = size_bytes;
  result.received_at_ms = timestamp_ms;
  return result;
}

std::optional<Media> Storage::ingest(const std::string &device_id,
                                     MediaKind kind, std::string_view payload,
                                     std::int64_t received_at_ms) {
  const auto chunk = parse(payload);
  if (!chunk || chunk->event.empty() || chunk->name.empty())
    throw std::runtime_error("malformed media payload");
  if (!chunk->complete && !valid_md5(chunk->md5))
    throw std::runtime_error("media payload has no valid md5");
  if (chunk->total > config_.max_media_bytes)
    throw std::runtime_error("media exceeds file size limit");
  const auto quota =
      kind == MediaKind::snapshot ? config_.snapshot : config_.record;
  if (chunk->total > quota.max_bytes)
    throw std::runtime_error("media exceeds type capacity");
  const auto key = device_id + "\n" + kind_name(kind) + "\n" + chunk->event +
                   "\n" + chunk->name;
  const auto key_hash = hex(hash_text(key));
  const auto id = kind_name(kind) + "-" + key_hash;
  if (get(id)) return std::nullopt;
  if (config_.min_free_bytes) {
    const auto space = std::filesystem::space(root_);
    if (space.available < config_.min_free_bytes ||
        space.available - config_.min_free_bytes < chunk->total)
      throw std::runtime_error("insufficient storage space");
  }
  Statement find(
      db(db_),
      "SELECT "
      "device_id,event_id,kind,source_name,content_type,md5,total_bytes,"
      "received_at_ms,temp_path,ranges FROM assemblies WHERE key=?1");
  sqlite3_bind_text(find.value, 1, key_hash.c_str(), -1, SQLITE_TRANSIENT);
  std::string temp;
  std::string ranges;
  std::size_t total = chunk->total;
  std::int64_t first_time = received_at_ms;
  std::string expected_md5 = chunk->md5;
  if (sqlite3_step(find.value) == SQLITE_ROW) {
    total = static_cast<std::size_t>(sqlite3_column_int64(find.value, 6));
    first_time = sqlite3_column_int64(find.value, 7);
    temp = reinterpret_cast<const char *>(sqlite3_column_text(find.value, 8));
    ranges = reinterpret_cast<const char *>(sqlite3_column_text(find.value, 9));
    const auto *db_md5_raw =
        reinterpret_cast<const char *>(sqlite3_column_text(find.value, 5));
    const auto db_md5 = lowercase_ascii(db_md5_raw ? db_md5_raw : "");
    if (chunk->total != total ||
        (!expected_md5.empty() && expected_md5 != db_md5))
      return std::nullopt;
    expected_md5 = db_md5;
  } else {
    if (chunk->total == 0 || chunk->end >= chunk->total)
      throw std::runtime_error("invalid media range");
    Statement count_stmt(db(db_), "SELECT COUNT(*) FROM assemblies");
    if (sqlite3_step(count_stmt.value) == SQLITE_ROW &&
        sqlite3_column_int64(count_stmt.value, 0) >= 256)
      throw std::runtime_error("too many concurrent media assemblies");
    temp = ".incoming/" + key_hash + ".part";
    std::filesystem::create_directories(root_ / ".incoming");
    Statement add(
        db(db_),
        "INSERT INTO assemblies VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)");
    sqlite3_bind_text(add.value, 1, key_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 2, device_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 3, chunk->event.c_str(), -1, SQLITE_TRANSIENT);
    auto kn = kind_name(kind);
    sqlite3_bind_text(add.value, 4, kn.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 5, chunk->name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 6, chunk->type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 7, expected_md5.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(add.value, 8, static_cast<sqlite3_int64>(total));
    sqlite3_bind_int64(add.value, 9, first_time);
    sqlite3_bind_text(add.value, 10, temp.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(add.value, 11, "", -1, SQLITE_TRANSIENT);
    if (sqlite3_step(add.value) != SQLITE_DONE)
      throw std::runtime_error(sqlite3_errmsg(db(db_)));
    ++assembly_count_;
  }
  if (chunk->end >= total ||
      chunk->bytes.size() != chunk->end - chunk->start + 1)
    return std::nullopt;
  const auto temp_path = resolve_new_under_root(canonical_root_, temp);
  if (ranges_conflict(ranges, chunk->start, chunk->end, temp_path, chunk->bytes))
    throw std::runtime_error("conflicting media range");
  if (!chunk->complete &&
      ranges_covers(ranges, chunk->start, chunk->end) &&
      !ranges_complete(ranges, total) &&
      std::filesystem::exists(temp_path)) {
    return std::nullopt;
  }
  {
    std::fstream file(temp_path, std::ios::in | std::ios::out | std::ios::binary);
    if (!file) {
      std::ofstream create(temp_path, std::ios::binary);
      create.seekp(static_cast<std::streamoff>(total - 1));
      create.put('\0');
      create.close();
      file.open(temp_path, std::ios::in | std::ios::out | std::ios::binary);
    }
    file.seekp(static_cast<std::streamoff>(chunk->start));
    file.write(reinterpret_cast<const char *>(chunk->bytes.data()),
               static_cast<std::streamsize>(chunk->bytes.size()));
    if (!file)
      throw std::runtime_error("media write failed");
  }
  ranges = ranges_add(ranges, chunk->start, chunk->end);
  Statement update(db(db_), "UPDATE assemblies SET ranges=?1 WHERE key=?2");
  sqlite3_bind_text(update.value, 1, ranges.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(update.value, 2, key_hash.c_str(), -1, SQLITE_TRANSIENT);
  if (sqlite3_step(update.value) != SQLITE_DONE)
    throw std::runtime_error(sqlite3_errmsg(db(db_)));
  if (!chunk->complete && !ranges_complete(ranges, total))
    return std::nullopt;
  if (!expected_md5.empty() && md5(temp_path) != expected_md5) {
    std::filesystem::remove(temp_path);
    Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
    sqlite3_bind_text(remove.value, 1, key_hash.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(remove.value) != SQLITE_DONE)
      throw std::runtime_error(sqlite3_errmsg(db(db_)));
    if (assembly_count_ > 0) --assembly_count_;
    throw std::runtime_error("media checksum mismatch");
  }
  std::vector<std::filesystem::path> pending_unlinks;
  std::filesystem::path moved_final;
  try {
    Transaction tx(db(db_));
    auto result = publish_file(device_id, kind, id, chunk->event, chunk->name,
                               temp_path, total, first_time, expected_md5,
                               pending_unlinks, moved_final);
    Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
    sqlite3_bind_text(remove.value, 1, key_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(remove.value);
    if (assembly_count_ > 0) --assembly_count_;
    maintain_locked(received_at_ms, pending_unlinks);
    tx.commit();
    unlink_pending(pending_unlinks);
    return result;
  } catch (...) {
    if (!moved_final.empty()) {
      std::error_code undo_ec;
      move_replace(moved_final, temp_path, undo_ec);
    }
    sync_counters();
    throw;
  }
}

bool Storage::has_media(const std::string &device_id, MediaKind kind,
                        const std::string &event_id,
                        const std::string &source_name) const {
  const auto key =
      device_id + "\n" + kind_name(kind) + "\n" + event_id + "\n" + source_name;
  const auto id = kind_name(kind) + "-" + hex(hash_text(key));
  return get(id).has_value();
}

std::optional<Media> Storage::ingest_file(const std::string &device_id,
                                          MediaKind kind,
                                          const std::string &event_id,
                                          const std::string &source_name,
                                          const std::filesystem::path &temp_file,
                                          std::uint64_t size_bytes,
                                          std::int64_t received_at_ms,
                                          std::string_view expected_md5) {
  if (device_id.empty() || event_id.empty() || source_name.empty() ||
      size_bytes == 0)
    throw std::runtime_error("malformed media file");
  if (size_bytes > config_.max_media_bytes)
    throw std::runtime_error("media exceeds file size limit");
  const auto quota =
      kind == MediaKind::snapshot ? config_.snapshot : config_.record;
  if (size_bytes > quota.max_bytes)
    throw std::runtime_error("media exceeds type capacity");

  std::filesystem::path resolved_temp;
  std::error_code temp_ec;
  if (temp_file.parent_path() == canonical_incoming_ &&
      !temp_file.filename().empty() &&
      temp_file.filename() != "." &&
      temp_file.filename() != "..") {
    const auto st = std::filesystem::symlink_status(temp_file, temp_ec);
    if (!temp_ec && st.type() == std::filesystem::file_type::regular) {
      resolved_temp = temp_file;
    }
  }
  if (resolved_temp.empty()) {
    const auto wc = std::filesystem::weakly_canonical(temp_file, temp_ec);
    const auto rel_temp = wc.lexically_relative(canonical_incoming_);
    if (!temp_ec && !rel_temp.empty() && rel_temp != "." &&
        *rel_temp.begin() != ".." &&
        std::filesystem::is_regular_file(wc, temp_ec)) {
      resolved_temp = wc;
    }
  }
  if (resolved_temp.empty()) {
    throw std::runtime_error("invalid temporary media path");
  }
  const auto key =
      device_id + "\n" + kind_name(kind) + "\n" + event_id + "\n" + source_name;
  const auto id = kind_name(kind) + "-" + hex(hash_text(key));
  if (get(id)) {
    std::error_code ec;
    std::filesystem::remove(resolved_temp, ec);
    return std::nullopt;
  }
  if (config_.min_free_bytes) {
    const auto space = std::filesystem::space(root_);
    if (space.available < config_.min_free_bytes)
      throw std::runtime_error("insufficient storage space");
  }
  const auto digest = valid_md5(expected_md5)
                          ? lowercase_ascii(std::string(expected_md5))
                          : md5_optional(resolved_temp);
  std::vector<std::filesystem::path> pending_unlinks;
  std::filesystem::path moved_final;
  try {
    Transaction tx(db(db_));
    auto result = publish_file(device_id, kind, id, event_id, source_name,
                               resolved_temp, size_bytes, received_at_ms, digest,
                               pending_unlinks, moved_final);
    maintain_locked(received_at_ms, pending_unlinks);
    tx.commit();
    unlink_pending(pending_unlinks);
    return result;
  } catch (...) {
    if (!moved_final.empty()) {
      std::error_code undo_ec;
      move_replace(moved_final, resolved_temp, undo_ec);
    }
    sync_counters();
    throw;
  }
}

std::vector<Media> Storage::list(const MediaFilter &filter) const {
  std::vector<Media> result;
  std::string sql = "SELECT "
                    "id,device_id,event_id,kind,relative_path,source_name,size_"
                    "bytes,received_at_ms FROM media WHERE 1=1";
  if (!filter.device_id.empty())
    sql += " AND device_id=?";
  if (filter.kind)
    sql += " AND kind=?";
  if (filter.from_ms)
    sql += " AND received_at_ms>=?";
  if (filter.until_ms)
    sql += " AND received_at_ms<=?";
  sql += " ORDER BY received_at_ms DESC,id DESC LIMIT ? OFFSET ?";
  Statement statement(db(db_), sql.c_str());
  int index = 1;
  if (!filter.device_id.empty())
    sqlite3_bind_text(statement.value, index++, filter.device_id.c_str(), -1,
                      SQLITE_TRANSIENT);
  if (filter.kind) {
    auto k = kind_name(*filter.kind);
    sqlite3_bind_text(statement.value, index++, k.c_str(), -1,
                      SQLITE_TRANSIENT);
  }
  if (filter.from_ms)
    sqlite3_bind_int64(statement.value, index++, *filter.from_ms);
  if (filter.until_ms)
    sqlite3_bind_int64(statement.value, index++, *filter.until_ms);
  sqlite3_bind_int64(statement.value, index++, filter.limit);
  sqlite3_bind_int64(statement.value, index, filter.offset);
  while (sqlite3_step(statement.value) == SQLITE_ROW) {
    result.push_back(read_media_row(statement.value));
  }
  return result;
}

std::optional<Media> Storage::get(std::string_view id) const {
  Statement statement(db(db_),
                      "SELECT "
                      "id,device_id,event_id,kind,relative_path,source_name,"
                      "size_bytes,received_at_ms FROM media WHERE id=?1");
  sqlite3_bind_text(statement.value, 1, id.data(), static_cast<int>(id.size()),
                    SQLITE_TRANSIENT);
  if (sqlite3_step(statement.value) != SQLITE_ROW)
    return std::nullopt;
  return read_media_row(statement.value);
}

void Storage::set_quotas(const StorageQuotas &quotas) {
  if (!quotas.snapshot.retention_days || !quotas.snapshot.max_bytes ||
      !quotas.record.retention_days || !quotas.record.max_bytes)
    throw std::invalid_argument("Positive media limits are required");
  config_.snapshot = quotas.snapshot;
  config_.record = quotas.record;
}

void Storage::maintain(std::int64_t now_ms) {
  std::vector<std::filesystem::path> pending_unlinks;
  try {
    Transaction tx(db(db_));
    maintain_locked(now_ms, pending_unlinks);
    tx.commit();
    unlink_pending(pending_unlinks);
  } catch (...) {
    sync_counters();
    throw;
  }
}

void Storage::maintain_locked(std::int64_t now_ms,
                              std::vector<std::filesystem::path> &pending_unlinks) {
  if (config_.assembly_timeout_ms > 0 && assembly_count_ > 0) {
    Statement stale(db(db_), "SELECT key,temp_path,received_at_ms FROM "
                             "assemblies WHERE received_at_ms<?1");
    sqlite3_bind_int64(stale.value, 1, now_ms - config_.assembly_timeout_ms);
    while (sqlite3_step(stale.value) == SQLITE_ROW) {
      const auto key =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 0));
      const auto path =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 1));
      pending_unlinks.push_back(resolve_under_root(canonical_root_, path ? path : ""));
      Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
      sqlite3_bind_text(remove.value, 1, key, -1, SQLITE_TRANSIENT);
      sqlite3_step(remove.value);
      if (assembly_count_ > 0) --assembly_count_;
    }
  }
  const auto expire = [&](MediaKind kind, const MediaQuota &quota) {
    const auto kind_text = kind_name(kind);
    const auto idx = kind_index(kind);
    if (quota.retention_days) {
      Statement old(db(db_), "SELECT id,relative_path,size_bytes FROM media WHERE kind=?1 "
                             "AND received_at_ms<?2");
      sqlite3_bind_text(old.value, 1, kind_text.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(
          old.value, 2,
          now_ms - static_cast<std::int64_t>(quota.retention_days) * 86400000);
      while (sqlite3_step(old.value) == SQLITE_ROW) {
        const auto id =
            reinterpret_cast<const char *>(sqlite3_column_text(old.value, 0));
        const auto path =
            reinterpret_cast<const char *>(sqlite3_column_text(old.value, 1));
        const auto old_size =
            static_cast<std::uint64_t>(sqlite3_column_int64(old.value, 2));
        pending_unlinks.push_back(resolve_under_root(canonical_root_, path ? path : ""));
        Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
        sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_step(remove.value);
        used_bytes_[idx] = used_bytes_[idx] < old_size ? 0 : used_bytes_[idx] - old_size;
      }
    }
    if (quota.max_bytes && used_bytes_[idx] > quota.max_bytes) {
      evict_to_budget_locked(kind, quota.max_bytes, pending_unlinks, false);
    }
  };
  expire(MediaKind::snapshot, config_.snapshot);
  expire(MediaKind::record, config_.record);
}

} // namespace sc411::detail
