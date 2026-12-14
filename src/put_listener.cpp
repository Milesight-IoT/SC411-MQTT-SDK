#include "put_listener.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef TCP_NODELAY
#define TCP_NODELAY 0x0001
#endif
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sc411::detail {
namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

constexpr std::size_t kWorkerCount = 32;
constexpr std::size_t kQueueLimit = 256;
constexpr std::size_t kMaxUploads = 4096;
constexpr std::size_t kMaxCreatedDirs = 64;
constexpr std::size_t kBufferSize = 64 * 1024;
constexpr std::size_t kMax404DrainBytes = 256 * 1024;

void shutdown_socket(SocketHandle s) {
#ifdef _WIN32
    ::shutdown(s, SD_BOTH);
#else
    ::shutdown(s, SHUT_RDWR);
#endif
}

void close_socket(SocketHandle s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
}

struct WsaGuard {
    bool active = false;
    bool start() {
#ifdef _WIN32
        WSADATA wsa_data{};
        active = (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
        return active;
#else
        return true;
#endif
    }
    void dismiss() { active = false; }
    ~WsaGuard() {
#ifdef _WIN32
        if (active) WSACleanup();
#endif
    }
};

struct SocketGuard {
    SocketHandle handle = kInvalidSocket;
    void dismiss() { handle = kInvalidSocket; }
    ~SocketGuard() { close_socket(handle); }
};

bool set_socket_timeout(SocketHandle client, int optname, long long ms) {
    if (ms <= 0) return false;
#ifdef _WIN32
    const DWORD timeout = static_cast<DWORD>(ms);
    return ::setsockopt(client, SOL_SOCKET, optname,
                        reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0;
#else
    timeval tv{};
    tv.tv_sec = static_cast<long>(ms / 1000);
    tv.tv_usec = static_cast<long>((ms % 1000) * 1000);
    return ::setsockopt(client, SOL_SOCKET, optname, &tv, sizeof(tv)) == 0;
#endif
}

std::string lower_trim(std::string_view value) {
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) return {};
    const auto end = value.find_last_not_of(" \t\r\n");
    std::string result(value.substr(begin, end - begin + 1));
    for (char& ch : result) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return result;
}

bool read_pem_file(const std::filesystem::path& path, std::string& out) {
    constexpr std::size_t kMaxPemBytes = 4 * 1024 * 1024;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    input.seekg(0, std::ios::end);
    const auto pos = input.tellg();
    if (pos <= 0 || static_cast<std::size_t>(pos) > kMaxPemBytes) return false;
    out.resize(static_cast<std::size_t>(pos));
    input.seekg(0, std::ios::beg);
    input.read(out.data(), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(input);
}

bool load_tls_credentials(SSL_CTX* ctx, const std::filesystem::path& cert_file,
                          const std::filesystem::path& key_file) {
    std::string cert_pem;
    std::string key_pem;
    struct KeyCleanse {
        std::string& value;
        ~KeyCleanse() {
            if (!value.empty()) OPENSSL_cleanse(value.data(), value.size());
        }
    } cleanse{key_pem};
    if (!read_pem_file(cert_file, cert_pem) || !read_pem_file(key_file, key_pem)) return false;

    ERR_clear_error();
    std::unique_ptr<BIO, decltype(&BIO_free)> cert_bio(
        BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size())), BIO_free);
    if (!cert_bio) return false;
    std::unique_ptr<X509, decltype(&X509_free)> leaf(
        PEM_read_bio_X509_AUX(cert_bio.get(), nullptr, nullptr, nullptr), X509_free);
    if (!leaf || SSL_CTX_use_certificate(ctx, leaf.get()) != 1) {
        ERR_clear_error();
        return false;
    }
    while (X509* extra = PEM_read_bio_X509(cert_bio.get(), nullptr, nullptr, nullptr)) {
        if (SSL_CTX_add_extra_chain_cert(ctx, extra) != 1) {
            X509_free(extra);
            ERR_clear_error();
            return false;
        }
    }
    const unsigned long pem_err = ERR_peek_last_error();
    if (pem_err != 0 && !(ERR_GET_LIB(pem_err) == ERR_LIB_PEM &&
                          ERR_GET_REASON(pem_err) == PEM_R_NO_START_LINE)) {
        ERR_clear_error();
        return false;
    }
    ERR_clear_error();

    auto no_password = +[](char*, int, int, void*) -> int { return 0; };
    std::unique_ptr<BIO, decltype(&BIO_free)> key_bio(
        BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size())), BIO_free);
    if (!key_bio) return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
        PEM_read_bio_PrivateKey(key_bio.get(), nullptr, no_password, nullptr), EVP_PKEY_free);
    if (!pkey || SSL_CTX_use_PrivateKey(ctx, pkey.get()) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        ERR_clear_error();
        return false;
    }
    return true;
}

struct SslSession {
    std::unique_ptr<SSL, decltype(&SSL_free)> handle{nullptr, SSL_free};
    bool fatal = false;
    bool shutdown_sent = false;
    SSL* get() const { return handle.get(); }
    explicit operator bool() const { return static_cast<bool>(handle); }
};

void record_ssl_error(SslSession& ssl, int result) {
    if (!ssl || result > 0) return;
    const int err = SSL_get_error(ssl.get(), result);
    if (err != SSL_ERROR_NONE && err != SSL_ERROR_ZERO_RETURN) ssl.fatal = true;
    ERR_clear_error();
}

struct TimeoutState {
    PutListener::Clock::time_point refresh_at{};
    long long last_ms = 0;
};

struct WorkerBuffers {
    std::vector<char> net = std::vector<char>(kBufferSize);
    std::vector<char> file = std::vector<char>(kBufferSize);
};

struct ParsedPut {
    unsigned short error_status = 0;
    std::string token;
    std::uint64_t content_length = 0;
    bool expect_continue = false;
};

ParsedPut parse_put_request(std::string_view head) {
    const auto first_end = head.find("\r\n");
    const auto first = head.substr(0, first_end);
    constexpr std::string_view prefix = "PUT /sc411-put/";
    if (!first.starts_with(prefix)) return {400};
    const auto version_pos = first.find(" HTTP/", prefix.size());
    if (version_pos == std::string_view::npos) return {400};

    ParsedPut parsed;
    parsed.token = std::string(first.substr(prefix.size(), version_pos - prefix.size()));
    if (parsed.token.empty() || parsed.token.find('/') != std::string::npos ||
        parsed.token.find('\\') != std::string::npos || parsed.token.find('?') != std::string::npos ||
        parsed.token.find("..") != std::string::npos) {
        return {404};
    }

    bool has_length = false;
    if (first_end != std::string_view::npos) {
        const auto headers = head.substr(first_end + 2);
        std::size_t cursor = 0;
        while (cursor < headers.size()) {
            const auto line_end = headers.find("\r\n", cursor);
            const auto line = headers.substr(cursor, line_end == std::string_view::npos
                                                         ? std::string_view::npos
                                                         : line_end - cursor);
            const auto separator = line.find(':');
            if (separator == std::string_view::npos) return {400};
            const auto name = lower_trim(line.substr(0, separator));
            const auto trimmed = lower_trim(line.substr(separator + 1));
            if (name == "transfer-encoding") return {400};
            if (name == "content-length") {
                if (has_length || trimmed.empty()) return {400};
                std::uint64_t value = 0;
                const auto [end, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
                if (ec != std::errc{} || end != trimmed.data() + trimmed.size()) return {400};
                parsed.content_length = value;
                has_length = true;
            } else if (name == "expect" && trimmed == "100-continue") {
                parsed.expect_continue = true;
            }
            if (line_end == std::string_view::npos) break;
            cursor = line_end + 2;
        }
    }
    if (!has_length || parsed.content_length == 0) return {400};
    return parsed;
}

int receive_bytes(SocketHandle client, SslSession& ssl, char* buffer, int size,
                  PutListener::Clock::time_point deadline, TimeoutState& state) {
    if (ssl && SSL_pending(ssl.get()) > 0) {
        ERR_clear_error();
        const int n = SSL_read(ssl.get(), buffer, size);
        if (n <= 0) record_ssl_error(ssl, n);
        return n;
    }
    const auto now = PutListener::Clock::now();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (remaining <= 0) {
        if (ssl) ssl.fatal = true;
        return -1;
    }
    const auto target_ms = std::min<long long>(60000, remaining);
    if (state.last_ms <= 0 || target_ms < state.last_ms / 2 || now >= state.refresh_at) {
        if (!set_socket_timeout(client, SO_RCVTIMEO, target_ms)) {
            if (ssl) ssl.fatal = true;
            return -1;
        }
        state.last_ms = target_ms;
        state.refresh_at = now + std::chrono::seconds(15);
    }
    if (ssl) {
        ERR_clear_error();
        const int n = SSL_read(ssl.get(), buffer, size);
        if (n <= 0) record_ssl_error(ssl, n);
        return n;
    }
    return static_cast<int>(::recv(client, buffer, size, 0));
}

bool send_all(SocketHandle socket, SslSession& ssl, std::string_view data) {
    std::size_t sent_total = 0;
    while (sent_total < data.size()) {
        int sent = 0;
        if (ssl) {
            ERR_clear_error();
            sent = SSL_write(ssl.get(), data.data() + sent_total, static_cast<int>(data.size() - sent_total));
            if (sent <= 0) {
                record_ssl_error(ssl, sent);
                return false;
            }
        } else {
            sent = static_cast<int>(::send(socket, data.data() + sent_total,
                                           static_cast<int>(data.size() - sent_total), 0));
            if (sent <= 0) return false;
        }
        sent_total += static_cast<std::size_t>(sent);
    }
    return true;
}

bool send_status(SocketHandle socket, SslSession& ssl, unsigned short code) {
    const std::string_view line =
        code == 200 ? "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
        : code == 404 ? "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                      : "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    return send_all(socket, ssl, line);
}

bool receive_file(const std::filesystem::path& part_path, std::uint64_t length,
                  const char* initial, std::size_t initial_size, SocketHandle client,
                  SslSession& ssl, bool expect_continue, WorkerBuffers& buffers,
                  std::string& digest_hex) {
    digest_hex.clear();
    std::ofstream output;
    output.rdbuf()->pubsetbuf(buffers.file.data(), static_cast<std::streamsize>(buffers.file.size()));
    output.open(part_path, std::ios::binary | std::ios::trunc);
    if (!output) return false;

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md5_ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    bool md5_enabled = md5_ctx && EVP_DigestInit_ex(md5_ctx.get(), EVP_md5(), nullptr) == 1;

    if (expect_continue && !send_all(client, ssl, "HTTP/1.1 100 Continue\r\n\r\n")) return false;
    if (initial_size > 0) {
        output.write(initial, static_cast<std::streamsize>(initial_size));
        if (md5_enabled && EVP_DigestUpdate(md5_ctx.get(), initial, initial_size) != 1) md5_enabled = false;
    }
    std::uint64_t received = initial_size;
    const auto deadline = PutListener::Clock::now() + std::chrono::seconds(60 + length / 16384);
    TimeoutState timeout_state;
    while (output && received < length) {
        const int chunk = static_cast<int>(std::min<std::uint64_t>(buffers.net.size(), length - received));
        const int count = receive_bytes(client, ssl, buffers.net.data(), chunk, deadline, timeout_state);
        if (count <= 0) return false;
        output.write(buffers.net.data(), count);
        if (md5_enabled && EVP_DigestUpdate(md5_ctx.get(), buffers.net.data(), static_cast<std::size_t>(count)) != 1) {
            md5_enabled = false;
        }
        received += static_cast<std::uint64_t>(count);
    }
    output.close();
    if (!static_cast<bool>(output) || received != length) return false;
    if (md5_enabled) {
        unsigned char raw_digest[EVP_MAX_MD_SIZE]{};
        unsigned int raw_len = 0;
        if (EVP_DigestFinal_ex(md5_ctx.get(), raw_digest, &raw_len) == 1) {
            static constexpr char kHex[] = "0123456789abcdef";
            digest_hex.resize(static_cast<std::size_t>(raw_len) * 2);
            for (unsigned int i = 0; i < raw_len; ++i) {
                digest_hex[static_cast<std::size_t>(i) * 2] = kHex[(raw_digest[i] >> 4) & 0x0F];
                digest_hex[static_cast<std::size_t>(i) * 2 + 1] = kHex[raw_digest[i] & 0x0F];
            }
        }
    }
    return true;
}

} // namespace

struct PutListener::Impl {
    struct Upload {
        std::filesystem::path part;
        std::uint64_t max_bytes = 0;
        Clock::time_point expires;
        Commit commit;
        bool receiving = false;
        bool cancelled = false;
    };

    struct QueuedClient {
        SocketHandle socket = kInvalidSocket;
        Clock::time_point deadline;
    };

    mutable std::mutex lifecycle_mutex;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ssl_ctx{nullptr, SSL_CTX_free};
    SocketHandle listener = kInvalidSocket;
    std::uint16_t port = 0;
    bool running = false;
    std::set<SocketHandle> active_clients;
    std::thread accept_thread;

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<QueuedClient> queued_clients;
    std::vector<std::thread> workers;
    bool workers_stopping = false;

    std::mutex uploads_mutex;
    std::unordered_map<std::string, Upload> uploads;
    std::unordered_set<std::string> created_dirs;

    void accept_loop() {
        for (;;) {
            SocketHandle current_listener = kInvalidSocket;
            {
                std::lock_guard lock(lifecycle_mutex);
                if (!running) return;
                current_listener = listener;
            }
            SocketHandle client = ::accept(current_listener, nullptr, nullptr);
            if (client == kInvalidSocket) {
                std::lock_guard lock(lifecycle_mutex);
                if (!running) return;
                continue;
            }
            bool pushed = false;
            {
                std::lock_guard lock(queue_mutex);
                if (!workers_stopping && queued_clients.size() < kQueueLimit) {
                    queued_clients.push_back({client, Clock::now() + std::chrono::seconds(5)});
                    pushed = true;
                }
            }
            if (pushed) {
                queue_cv.notify_one();
            } else {
                close_socket(client);
            }
        }
    }

    void worker_loop() {
        WorkerBuffers buffers;
        for (;;) {
            QueuedClient task;
            {
                std::unique_lock lock(queue_mutex);
                queue_cv.wait(lock, [this] { return workers_stopping || !queued_clients.empty(); });
                if (workers_stopping && queued_clients.empty()) {
                    OPENSSL_thread_stop();
                    return;
                }
                task = queued_clients.front();
                queued_clients.pop_front();
            }
            try {
                handle_client(task.socket, task.deadline, buffers);
            } catch (...) {
            }
        }
    }

    void handle_client(SocketHandle client, Clock::time_point deadline, WorkerBuffers& buffers) {
        SSL_CTX* ctx = nullptr;
        {
            std::lock_guard lock(lifecycle_mutex);
            if (!running) {
                close_socket(client);
                return;
            }
            active_clients.insert(client);
            ctx = ssl_ctx.get();
        }
        SslSession ssl;
        struct ClientGuard {
            Impl& owner;
            SocketHandle socket;
            SslSession& ssl;
            ~ClientGuard() {
                if (ssl) {
                    if (!ssl.fatal && !ssl.shutdown_sent) {
                        set_socket_timeout(socket, SO_SNDTIMEO, 500);
                        SSL_shutdown(ssl.get());
                    }
                    ssl.handle.reset();
                }
                ERR_clear_error();
                std::lock_guard lock(owner.lifecycle_mutex);
                owner.active_clients.erase(socket);
                close_socket(socket);
            }
        } guard{*this, client, ssl};

        int nodelay = 1;
        ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        set_socket_timeout(client, SO_SNDTIMEO, 10000);

        if (ctx != nullptr) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (remaining <= 0 || !set_socket_timeout(client, SO_RCVTIMEO, remaining)) return;
#ifdef _WIN32
            if (client > static_cast<SocketHandle>((std::numeric_limits<int>::max)())) return;
#endif
            ERR_clear_error();
            ssl.handle.reset(SSL_new(ctx));
            if (!ssl.handle || SSL_set_fd(ssl.get(), static_cast<int>(client)) != 1 || SSL_accept(ssl.get()) != 1) {
                ERR_clear_error();
                ssl.handle.reset();
                return;
            }
        }

        std::string request;
        std::size_t header_end = std::string::npos;
        TimeoutState timeout_state;
        const int header_chunk = static_cast<int>(std::min<std::size_t>(8192, buffers.net.size()));
        while (request.size() < 64 * 1024 && header_end == std::string::npos) {
            const int received = receive_bytes(client, ssl, buffers.net.data(), header_chunk, deadline, timeout_state);
            if (received <= 0) return;
            request.append(buffers.net.data(), static_cast<std::size_t>(received));
            header_end = request.find("\r\n\r\n");
        }
        if (header_end == std::string::npos) {
            send_status(client, ssl, 400);
            return;
        }

        const auto parsed = parse_put_request(std::string_view(request).substr(0, header_end));
        if (parsed.error_status != 0) {
            send_status(client, ssl, parsed.error_status);
            return;
        }

        const auto body_start = header_end + 4;
        const std::size_t initial_size = request.size() - body_start;
        const unsigned short status = write_body(
            parsed.token, parsed.content_length, request.data() + body_start, initial_size,
            client, ssl, parsed.expect_continue, buffers);
        send_status(client, ssl, status);
        if (status == 404 && initial_size < parsed.content_length) {
            if (ssl) {
                if (!ssl.fatal && !ssl.shutdown_sent) {
                    set_socket_timeout(client, SO_SNDTIMEO, 500);
                    SSL_shutdown(ssl.get());
                    ssl.shutdown_sent = true;
                }
            } else {
#ifdef _WIN32
                ::shutdown(client, SD_SEND);
#else
                ::shutdown(client, SHUT_WR);
#endif
            }
            const auto drain_until = Clock::now() + std::chrono::milliseconds(200);
            TimeoutState drain_timeout;
            std::uint64_t remaining = std::min<std::uint64_t>(parsed.content_length - initial_size, kMax404DrainBytes);
            while (remaining > 0) {
                const int read = receive_bytes(
                    client, ssl, buffers.net.data(),
                    static_cast<int>(std::min<std::uint64_t>(remaining, buffers.net.size())),
                    drain_until, drain_timeout);
                if (read <= 0) break;
                remaining -= static_cast<std::uint64_t>(read);
            }
        }
    }

    unsigned short write_body(const std::string& token, std::uint64_t length, const char* initial,
                              std::size_t initial_size, SocketHandle client, SslSession& ssl,
                              bool expect_continue, WorkerBuffers& buffers) {
        std::filesystem::path part_path;
        Commit commit;
        {
            std::lock_guard lock(uploads_mutex);
            auto it = uploads.find(token);
            if (it == uploads.end() || it->second.cancelled) return 404;
            if (it->second.expires <= Clock::now()) {
                if (!it->second.receiving) uploads.erase(it);
                return 404;
            }
            if (it->second.receiving) return 404;
            if (length > it->second.max_bytes || initial_size > length) return 400;
            it->second.receiving = true;
            part_path = it->second.part;
            commit = it->second.commit;
        }

        std::string digest_hex;
        const bool io_ok = receive_file(
            part_path, length, initial, initial_size, client, ssl, expect_continue, buffers, digest_hex);

        unsigned short pre_commit_status = 0;
        {
            std::lock_guard lock(uploads_mutex);
            auto it = uploads.find(token);
            if (it == uploads.end() || it->second.cancelled) {
                if (it != uploads.end()) uploads.erase(it);
                pre_commit_status = 404;
            } else if (!io_ok) {
                if (it->second.expires > Clock::now()) {
                    it->second.receiving = false;
                } else {
                    uploads.erase(it);
                }
                pre_commit_status = 400;
            }
        }
        if (pre_commit_status != 0) {
            std::error_code ec;
            std::filesystem::remove(part_path, ec);
            return pre_commit_status;
        }

        const bool committed = commit && commit(part_path, static_cast<std::size_t>(length), digest_hex);
        if (!committed) {
            std::error_code ec;
            std::filesystem::remove(part_path, ec);
        }
        {
            std::lock_guard lock(uploads_mutex);
            auto it = uploads.find(token);
            if (it != uploads.end()) {
                if (committed || it->second.cancelled || it->second.expires <= Clock::now()) {
                    uploads.erase(it);
                } else {
                    it->second.receiving = false;
                }
            }
        }
        return committed ? 200 : 400;
    }
};

PutListener::PutListener() : impl_(std::make_unique<Impl>()) {}
PutListener::~PutListener() { stop(); }

std::uint16_t PutListener::start(const std::string& bind_host, std::uint16_t port,
                                 const std::filesystem::path& tls_cert_file,
                                 const std::filesystem::path& tls_key_file) {
    std::unique_lock lock(impl_->lifecycle_mutex);
    if (impl_->running) return impl_->port;

    if (tls_cert_file.empty() != tls_key_file.empty()) {
        throw std::invalid_argument("Both tls_cert_file and tls_key_file are required for HTTPS upload TLS");
    }

    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(nullptr, SSL_CTX_free);
    if (!tls_cert_file.empty()) {
        ctx.reset(SSL_CTX_new(TLS_server_method()));
        if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1) {
            throw std::runtime_error("Could not initialize TLS context for HTTP upload listener");
        }
        SSL_CTX_set_mode(ctx.get(), SSL_MODE_AUTO_RETRY);
        if (!load_tls_credentials(ctx.get(), tls_cert_file, tls_key_file)) {
            throw std::runtime_error("Could not load HTTP upload TLS certificate or private key");
        }
    }

    WsaGuard wsa;
    if (!wsa.start()) throw std::runtime_error("WSAStartup failed for HTTP upload listener");

    const std::string host = bind_host.empty() ? "0.0.0.0" : bind_host;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (host == "0.0.0.0") {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        throw std::invalid_argument("Invalid HTTP upload bind_host IPv4 address");
    }

    SocketGuard value{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (value.handle == kInvalidSocket) {
        throw std::runtime_error("Could not create HTTP upload socket");
    }
#ifdef _WIN32
#ifdef SO_EXCLUSIVEADDRUSE
    int exclusive = 1;
    ::setsockopt(value.handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#endif
#else
    int reuse = 1;
    setsockopt(value.handle, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    if (::bind(value.handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(value.handle, 128) != 0) {
        throw std::runtime_error("Could not bind or listen on HTTP upload socket");
    }
    sockaddr_in bound{};
#ifdef _WIN32
    int length = sizeof(bound);
#else
    socklen_t length = sizeof(bound);
#endif
    if (::getsockname(value.handle, reinterpret_cast<sockaddr*>(&bound), &length) != 0) {
        throw std::runtime_error("Could not inspect bound HTTP upload port");
    }

    impl_->ssl_ctx = std::move(ctx);
    impl_->listener = value.handle;
    impl_->port = ntohs(bound.sin_port);
    impl_->running = true;
    impl_->workers_stopping = false;
    impl_->queued_clients.clear();
    value.dismiss();
    wsa.dismiss();

    try {
        for (std::size_t i = 0; i < kWorkerCount; ++i) {
            impl_->workers.emplace_back([this] { impl_->worker_loop(); });
        }
        impl_->accept_thread = std::thread([this] { impl_->accept_loop(); });
    } catch (...) {
        lock.unlock();
        stop();
        throw;
    }
    return impl_->port;
}

void PutListener::stop() {
    SocketHandle listener_to_close = kInvalidSocket;
    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (!impl_->running) return;
        impl_->running = false;
        listener_to_close = impl_->listener;
        impl_->listener = kInvalidSocket;
        impl_->port = 0;
        for (auto client : impl_->active_clients) shutdown_socket(client);
    }
    if (listener_to_close != kInvalidSocket) {
        shutdown_socket(listener_to_close);
        close_socket(listener_to_close);
    }
    if (impl_->accept_thread.joinable()) impl_->accept_thread.join();
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->workers_stopping = true;
        while (!impl_->queued_clients.empty()) {
            close_socket(impl_->queued_clients.front().socket);
            impl_->queued_clients.pop_front();
        }
    }
    impl_->queue_cv.notify_all();
    for (auto& worker : impl_->workers) {
        if (worker.joinable()) worker.join();
    }
    impl_->workers.clear();
    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        impl_->ssl_ctx.reset();
    }
    {
        std::lock_guard lock(impl_->uploads_mutex);
        impl_->uploads.clear();
        impl_->created_dirs.clear();
    }
#ifdef _WIN32
    WSACleanup();
#endif
}

std::uint16_t PutListener::port() const {
    std::lock_guard lock(impl_->lifecycle_mutex);
    return impl_->port;
}

bool PutListener::reserve(const std::string& token, const std::filesystem::path& incoming_dir,
                          std::uint64_t max_bytes, Clock::time_point expires, Commit commit) {
    if (token.empty() || token.find('/') != std::string::npos ||
        token.find('\\') != std::string::npos || token.find("..") != std::string::npos) {
        return false;
    }
    const auto dir_key = incoming_dir.string();
    std::lock_guard lock(impl_->uploads_mutex);
    if (!impl_->created_dirs.contains(dir_key)) {
        if (impl_->created_dirs.size() >= kMaxCreatedDirs) impl_->created_dirs.clear();
        std::error_code ec;
        std::filesystem::create_directories(incoming_dir, ec);
        if (ec) return false;
        impl_->created_dirs.insert(dir_key);
    }
    const auto now = Clock::now();
    std::erase_if(impl_->uploads, [now](const auto& entry) {
        return !entry.second.receiving && entry.second.expires <= now;
    });
    if (impl_->uploads.size() >= kMaxUploads) return false;
    return impl_->uploads.emplace(
        token, Impl::Upload{incoming_dir / ("put-" + token + ".part"), max_bytes, expires,
                            std::move(commit), false, false}
    ).second;
}

void PutListener::cancel(const std::string& token) {
    std::lock_guard lock(impl_->uploads_mutex);
    const auto it = impl_->uploads.find(token);
    if (it == impl_->uploads.end()) return;
    if (it->second.receiving) {
        it->second.cancelled = true;
    } else {
        impl_->uploads.erase(it);
    }
}

bool PutListener::is_valid_ipv4(std::string_view ip) {
    if (ip.empty() || ip.size() >= INET_ADDRSTRLEN) return false;
    sockaddr_in addr{};
    return ::inet_pton(AF_INET, std::string(ip).c_str(), &addr.sin_addr) == 1 && addr.sin_addr.s_addr != 0;
}

std::string PutListener::probe_local_ipv4(std::string_view peer_host, std::uint16_t peer_port) {
    if (peer_host.empty()) return {};
    WsaGuard wsa;
    if (!wsa.start()) return {};

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* resolved = nullptr;
    const std::string host_str(peer_host);
    const std::string port_str = std::to_string(peer_port == 0 ? 80 : peer_port);
    if (::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &resolved) != 0 || !resolved) {
        return {};
    }
    std::string result;
    for (addrinfo* cur = resolved; cur != nullptr; cur = cur->ai_next) {
        if (cur->ai_family != AF_INET || cur->ai_addr == nullptr) continue;
        SocketGuard probe{::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
        if (probe.handle == kInvalidSocket) continue;
        sockaddr_in local{};
#ifdef _WIN32
        int len = sizeof(local);
#else
        socklen_t len = sizeof(local);
#endif
        if (::connect(probe.handle, cur->ai_addr, static_cast<int>(cur->ai_addrlen)) == 0 &&
            ::getsockname(probe.handle, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char text[INET_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text)) != nullptr &&
                local.sin_addr.s_addr != 0) {
                result = text;
                break;
            }
        }
    }
    ::freeaddrinfo(resolved);
    return result;
}

} // namespace sc411::detail
