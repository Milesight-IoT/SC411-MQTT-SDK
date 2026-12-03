#include "storage.h"

#include <cJSON.h>
#include <openssl/evp.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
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
  std::ostringstream out;
  out << std::hex << value;
  return out.str();
}

std::string lowercase_ascii(std::string value) {
  for (char &c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

std::filesystem::path resolve_under_root(const std::filesystem::path &root,
                                           const std::filesystem::path &relative) {
  if (relative.empty() || relative.is_absolute()) {
    throw std::runtime_error("storage index path escapes root");
  }
  const auto base = std::filesystem::weakly_canonical(root);
  const auto target = std::filesystem::weakly_canonical(root / relative);
  const auto rel = target.lexically_relative(base);
  if (rel.empty() || rel == "." || *rel.begin() == "..") {
    throw std::runtime_error("storage index path escapes root");
  }
  return target;
}

std::string md5(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("md5 init failed");
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
      EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestInit_ex(context.get(), EVP_md5(), nullptr) != 1)
    throw std::runtime_error("md5 init failed");
  std::array<char, 64 * 1024> buffer{};
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (input.gcount() &&
        EVP_DigestUpdate(context.get(), buffer.data(),
                         static_cast<std::size_t>(input.gcount())) != 1) {
      throw std::runtime_error("md5 update failed");
    }
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(context.get(), digest, &length) != 1)
    throw std::runtime_error("md5 finish failed");
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < length; ++i)
    out << std::setw(2) << static_cast<unsigned>(digest[i]);
  return out.str();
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

std::string ranges_add(std::string ranges, std::size_t start, std::size_t end) {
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
  std::vector<std::pair<std::size_t, std::size_t>> values;
  std::stringstream in(ranges);
  std::string token;
  while (std::getline(in, token, ',')) {
    auto dash = token.find('-');
    if (dash == std::string::npos)
      return false;
    auto a = number(token.substr(0, dash)), b = number(token.substr(dash + 1));
    if (a && b)
      values.emplace_back(*a, *b);
  }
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
  std::ostringstream part;
  part << device << '/' << std::setfill('0') << std::setw(4)
       << utc.tm_year + 1900 << '/' << std::setw(2) << utc.tm_mon + 1 << '/'
       << std::setw(2) << utc.tm_mday << '/' << std::setw(2) << utc.tm_hour
       << '/' << kind_path(kind) << '/' << id << extension(name, kind);
  return part.str();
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
         "PRAGMA journal_mode=WAL; CREATE TABLE IF NOT EXISTS media(id TEXT "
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
      const auto final = resolve_under_root(root_, rel_path);
      const auto temp = (path && *path) ? resolve_under_root(root_, path)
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
    Statement indexed(db(db_), "SELECT id,relative_path FROM media");
    while (sqlite3_step(indexed.value) == SQLITE_ROW) {
      const auto *id =
          reinterpret_cast<const char *>(sqlite3_column_text(indexed.value, 0));
      const auto *path =
          reinterpret_cast<const char *>(sqlite3_column_text(indexed.value, 1));
      if (path && *path && std::filesystem::exists(resolve_under_root(root_, path)))
        continue;
      Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
      sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
      sqlite3_step(remove.value);
    }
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
  }
  if (chunk->end >= total ||
      chunk->bytes.size() != chunk->end - chunk->start + 1)
    return std::nullopt;
  const auto temp_path = resolve_under_root(root_, temp);
  if (ranges_conflict(ranges, chunk->start, chunk->end, temp_path, chunk->bytes))
    throw std::runtime_error("conflicting media range");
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
    throw std::runtime_error("media checksum mismatch");
  }
  auto bytes_for = [&](const char *kind_value) {
    Statement sum(
        db(db_), "SELECT COALESCE(SUM(size_bytes),0) FROM media WHERE kind=?1");
    sqlite3_bind_text(sum.value, 1, kind_value, -1, SQLITE_STATIC);
    return sqlite3_step(sum.value) == SQLITE_ROW
               ? static_cast<std::uint64_t>(sqlite3_column_int64(sum.value, 0))
               : 0ULL;
  };
  const auto current_kind_bytes = bytes_for(kind_name(kind).c_str());
  if (quota.max_bytes && current_kind_bytes + total > quota.max_bytes) {
    auto remaining_bytes = current_kind_bytes;
    for (;;) {
      Statement oldest(db(db_),
                       "SELECT id,relative_path,size_bytes FROM media WHERE "
                       "kind=?1 ORDER BY received_at_ms,id LIMIT 1");
      const auto kind_text = kind_name(kind);
      sqlite3_bind_text(oldest.value, 1, kind_text.c_str(), -1,
                        SQLITE_TRANSIENT);
      if (sqlite3_step(oldest.value) != SQLITE_ROW)
        throw std::runtime_error("media quota cannot be satisfied");
      const auto id =
          reinterpret_cast<const char *>(sqlite3_column_text(oldest.value, 0));
      const auto path =
          reinterpret_cast<const char *>(sqlite3_column_text(oldest.value, 1));
      const auto old_size =
          static_cast<std::uint64_t>(sqlite3_column_int64(oldest.value, 2));
      std::error_code ec;
      std::filesystem::remove(resolve_under_root(root_, path ? path : ""), ec);
      if (ec)
        throw std::runtime_error("media quota eviction failed");
      Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
      sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
      sqlite3_step(remove.value);
      remaining_bytes =
          remaining_bytes < old_size ? 0 : remaining_bytes - old_size;
      if (remaining_bytes + total <= quota.max_bytes)
        break;
    }
  }
  const auto rel = relative_path(device_id, kind, id, chunk->name, first_time);
  const auto final = resolve_under_root(root_, rel);
  std::filesystem::create_directories(final.parent_path());
  std::error_code ec;
  std::filesystem::rename(temp_path, final, ec);
  if (ec)
    throw std::runtime_error("media publish failed");
  Statement insert(db(db_),
                   "INSERT INTO media VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
  sqlite3_bind_text(insert.value, 1, id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 2, device_id.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 3, chunk->event.c_str(), -1,
                    SQLITE_TRANSIENT);
  auto kn = kind_name(kind);
  sqlite3_bind_text(insert.value, 4, kn.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 5, rel.generic_string().c_str(), -1,
                    SQLITE_TRANSIENT);
  sqlite3_bind_text(insert.value, 6, chunk->name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(insert.value, 7, static_cast<sqlite3_int64>(total));
  sqlite3_bind_int64(insert.value, 8, first_time);
  sqlite3_bind_text(insert.value, 9, expected_md5.c_str(), -1,
                    SQLITE_TRANSIENT);
  if (sqlite3_step(insert.value) != SQLITE_DONE)
    throw std::runtime_error(sqlite3_errmsg(db(db_)));
  Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
  sqlite3_bind_text(remove.value, 1, key_hash.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(remove.value);
  Media result;
  result.id = id;
  result.device_id = device_id;
  result.event_id = chunk->event;
  result.kind = kind;
  result.relative_path = rel;
  result.source_name = chunk->name;
  result.size_bytes = total;
  result.received_at_ms = first_time;
  maintain(received_at_ms);
  return result;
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
    Media m;
    m.id =
        reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 0));
    m.device_id =
        reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 1));
    m.event_id =
        reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 2));
    m.kind = parse_kind(reinterpret_cast<const char *>(
        sqlite3_column_text(statement.value, 3)));
    m.relative_path =
        reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 4));
    m.source_name =
        reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 5));
    m.size_bytes = sqlite3_column_int64(statement.value, 6);
    m.received_at_ms = sqlite3_column_int64(statement.value, 7);
    result.push_back(std::move(m));
  }
  return result;
}

std::optional<Media> Storage::get(std::string_view id) const {
  MediaFilter f;
  f.limit = 1;
  Statement statement(db(db_),
                      "SELECT "
                      "id,device_id,event_id,kind,relative_path,source_name,"
                      "size_bytes,received_at_ms FROM media WHERE id=?1");
  sqlite3_bind_text(statement.value, 1, id.data(), static_cast<int>(id.size()),
                    SQLITE_TRANSIENT);
  if (sqlite3_step(statement.value) != SQLITE_ROW)
    return std::nullopt;
  Media m;
  m.id =
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 0));
  m.device_id =
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 1));
  m.event_id =
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 2));
  m.kind = parse_kind(
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 3)));
  m.relative_path =
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 4));
  m.source_name =
      reinterpret_cast<const char *>(sqlite3_column_text(statement.value, 5));
  m.size_bytes = sqlite3_column_int64(statement.value, 6);
  m.received_at_ms = sqlite3_column_int64(statement.value, 7);
  return m;
}

void Storage::set_quotas(const StorageQuotas &quotas) {
  if (!quotas.snapshot.retention_days || !quotas.snapshot.max_bytes ||
      !quotas.record.retention_days || !quotas.record.max_bytes)
    throw std::invalid_argument("Positive media limits are required");
  config_.snapshot = quotas.snapshot;
  config_.record = quotas.record;
}

void Storage::maintain(std::int64_t now_ms) {
  if (config_.assembly_timeout_ms > 0) {
    Statement stale(db(db_), "SELECT key,temp_path,received_at_ms FROM "
                             "assemblies WHERE received_at_ms<?1");
    sqlite3_bind_int64(stale.value, 1, now_ms - config_.assembly_timeout_ms);
    while (sqlite3_step(stale.value) == SQLITE_ROW) {
      const auto key =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 0));
      const auto path =
          reinterpret_cast<const char *>(sqlite3_column_text(stale.value, 1));
      std::error_code ec;
      std::filesystem::remove(resolve_under_root(root_, path ? path : ""), ec);
      if (!ec) {
        Statement remove(db(db_), "DELETE FROM assemblies WHERE key=?1");
        sqlite3_bind_text(remove.value, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_step(remove.value);
      }
    }
  }
  const auto expire = [&](MediaKind kind, const MediaQuota &quota) {
    const auto kind_text = kind_name(kind);
    if (quota.retention_days) {
      Statement old(db(db_), "SELECT id,relative_path FROM media WHERE kind=?1 "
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
        std::error_code ec;
        std::filesystem::remove(resolve_under_root(root_, path ? path : ""), ec);
        if (!ec) {
          Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
          sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
          sqlite3_step(remove.value);
        }
      }
    }
    if (quota.max_bytes) {
      for (;;) {
        Statement sum(
            db(db_),
            "SELECT COALESCE(SUM(size_bytes),0) FROM media WHERE kind=?1");
        sqlite3_bind_text(sum.value, 1, kind_text.c_str(), -1,
                          SQLITE_TRANSIENT);
        if (sqlite3_step(sum.value) != SQLITE_ROW ||
            static_cast<std::uint64_t>(sqlite3_column_int64(sum.value, 0)) <=
                quota.max_bytes)
          break;
        Statement old(db(db_), "SELECT id,relative_path FROM media WHERE "
                               "kind=?1 ORDER BY received_at_ms,id LIMIT 1");
        sqlite3_bind_text(old.value, 1, kind_text.c_str(), -1,
                          SQLITE_TRANSIENT);
        if (sqlite3_step(old.value) != SQLITE_ROW)
          break;
        const auto id =
            reinterpret_cast<const char *>(sqlite3_column_text(old.value, 0));
        const auto path =
            reinterpret_cast<const char *>(sqlite3_column_text(old.value, 1));
        std::error_code ec;
        std::filesystem::remove(resolve_under_root(root_, path ? path : ""), ec);
        if (ec)
          break;
        Statement remove(db(db_), "DELETE FROM media WHERE id=?1");
        sqlite3_bind_text(remove.value, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_step(remove.value);
      }
    }
  };
  expire(MediaKind::snapshot, config_.snapshot);
  expire(MediaKind::record, config_.record);
}

} // namespace sc411::detail
