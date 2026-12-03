#pragma once

#include <sc411_mqtt_sdk/client.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

class DemoHttpServer {
public:
    DemoHttpServer(sc411::Client& client, std::filesystem::path media_root,
                   std::uint16_t port, std::string token);
    ~DemoHttpServer();
    DemoHttpServer(const DemoHttpServer&) = delete;
    DemoHttpServer& operator=(const DemoHttpServer&) = delete;

    void start();
    void stop();
    std::uint16_t port() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
