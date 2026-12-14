#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace sc411::detail {

class PutListener final {
public:
    using Clock = std::chrono::steady_clock;
    using Commit = std::function<bool(const std::filesystem::path&, std::size_t, const std::string&)>;

    PutListener();
    PutListener(const PutListener&) = delete;
    PutListener& operator=(const PutListener&) = delete;
    ~PutListener();

    std::uint16_t start(const std::string& bind_host, std::uint16_t port,
                        const std::filesystem::path& tls_cert_file = {},
                        const std::filesystem::path& tls_key_file = {});
    void stop();
    std::uint16_t port() const;

    bool reserve(const std::string& token, const std::filesystem::path& incoming_dir,
                 std::uint64_t max_bytes, Clock::time_point expires, Commit commit);
    void cancel(const std::string& token);

    static bool is_valid_ipv4(std::string_view ip);
    static std::string probe_local_ipv4(std::string_view peer_host, std::uint16_t peer_port);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sc411::detail
