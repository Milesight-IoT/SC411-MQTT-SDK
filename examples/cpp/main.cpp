#include "http_server.h"

#include <sc411_mqtt_sdk/client.h>

#include <cJSON.h>
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <objbase.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr wchar_t window_class[] = L"SC411MqttDemoWindow";
constexpr int device_list_id = 1001;
constexpr int media_list_id = 1002;
constexpr int wake_button_id = 1003;
constexpr int open_media_button_id = 1004;
constexpr int open_folder_button_id = 1005;
constexpr int refresh_button_id = 1006;
constexpr int root_edit_id = 1007;
constexpr int browse_root_button_id = 1008;
constexpr int snapshot_days_id = 1009;
constexpr int snapshot_gib_id = 1010;
constexpr int record_days_id = 1011;
constexpr int record_gib_id = 1012;
constexpr int apply_settings_button_id = 1013;
constexpr int details_button_id = 1014;
constexpr int save_media_button_id = 1015;
std::atomic_bool keep_running = true;

std::wstring widen(std::string_view value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                          static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return std::wstring(value.begin(), value.end());
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), count);
    return result;
}

std::string narrow(std::wstring_view value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) throw std::runtime_error("Could not encode a configuration value as UTF-8");
    std::string result(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}

std::wstring read_control(HWND control) {
    const int length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<std::size_t>(length) + 1, L'\0');
    GetWindowTextW(control, value.data(), length + 1);
    value.resize(static_cast<std::size_t>(length));
    return value;
}

void write_control(HWND control, std::wstring_view value) {
    SetWindowTextW(control, std::wstring(value).c_str());
}

std::string require_string(const cJSON* value, const char* name) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
    if (!cJSON_IsString(field) || !field->valuestring) {
        throw std::runtime_error(std::string("Missing string config field: ") + name);
    }
    return field->valuestring;
}

std::string optional_string(const cJSON* value, const char* name) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
    return cJSON_IsString(field) && field->valuestring ? field->valuestring : std::string{};
}

std::optional<std::string> optional_typed_string(const cJSON* value, const char* prefix, const char* name) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
    if (field == nullptr) return std::nullopt;
    if (!cJSON_IsString(field) || !field->valuestring) {
        throw std::runtime_error(std::string(prefix) + "." + name + " must be a string");
    }
    return std::string(field->valuestring);
}

std::uint64_t require_number(const cJSON* value, const char* name) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
    if (!cJSON_IsNumber(field) || !std::isfinite(field->valuedouble) || field->valuedouble < 0 ||
        std::floor(field->valuedouble) != field->valuedouble ||
        field->valuedouble > 9007199254740991.0) {
        throw std::runtime_error(std::string("Missing numeric config field: ") + name);
    }
    return static_cast<std::uint64_t>(field->valuedouble);
}

std::uint64_t require_bounded_number(const cJSON* value, const char* name,
                                     std::uint64_t min_value, std::uint64_t max_value) {
    const auto number = require_number(value, name);
    if (number < min_value || number > max_value) {
        throw std::runtime_error(std::string("Out-of-range numeric config field: ") + name);
    }
    return number;
}

const cJSON* require_object(const cJSON* value, const char* name) {
    const auto* field = cJSON_GetObjectItemCaseSensitive(value, name);
    if (!cJSON_IsObject(field)) throw std::runtime_error(std::string("Missing config object: ") + name);
    return field;
}

sc411::MediaQuota read_quota(const cJSON* storage, const char* name) {
    const auto* quota = require_object(storage, name);
    return {static_cast<std::uint32_t>(require_bounded_number(quota, "retention_days", 1, 4294967295ULL)),
            require_bounded_number(quota, "max_bytes", 1, 9007199254740991ULL)};
}

struct Settings {
    sc411::Config sdk;
    std::uint16_t http_port = 0;
    std::string http_token;
};

Settings read_settings(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open configuration file");
    const std::string bytes(std::istreambuf_iterator<char>(input), {});
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> json(
        cJSON_ParseWithLength(bytes.data(), bytes.size()), cJSON_Delete);
    if (!cJSON_IsObject(json.get())) throw std::runtime_error("Configuration must be a JSON object");

    Settings settings;
    const auto* broker = require_object(json.get(), "broker");
    settings.sdk.broker.host = require_string(broker, "host");
    settings.sdk.broker.port = static_cast<std::uint16_t>(
        require_bounded_number(broker, "port", 1, 65535));
    settings.sdk.broker.client_id = require_string(broker, "client_id");
    settings.sdk.broker.username = optional_string(broker, "username");
    settings.sdk.broker.password = optional_string(broker, "password");
    const auto ca = optional_string(broker, "ca_file");
    if (!ca.empty()) settings.sdk.broker.ca_file = std::filesystem::u8path(ca);

    settings.sdk.discovery_topic = require_string(json.get(), "discovery_topic");
    if (const auto* wake_prefix = cJSON_GetObjectItemCaseSensitive(json.get(), "wake_prefix");
        cJSON_IsString(wake_prefix) && wake_prefix->valuestring) {
        settings.sdk.discovery_wake_prefix = wake_prefix->valuestring;
    }
    settings.sdk.application_topic = optional_string(json.get(), "app_topic");

    const auto* storage = require_object(json.get(), "storage");
    settings.sdk.storage.root_dir = std::filesystem::u8path(require_string(storage, "root_dir"));
    settings.sdk.storage.snapshot = read_quota(storage, "snapshot");
    settings.sdk.storage.record = read_quota(storage, "record");
    settings.sdk.storage.max_media_bytes = require_bounded_number(
        storage, "max_media_bytes", 1, 9007199254740991ULL);
    settings.sdk.storage.assembly_timeout_ms = static_cast<std::int64_t>(
        require_bounded_number(storage, "assembly_timeout_ms", 1, 9007199254740991ULL));
    if (cJSON_GetObjectItemCaseSensitive(storage, "min_free_bytes") != nullptr) {
        settings.sdk.storage.min_free_bytes = require_number(storage, "min_free_bytes");
    }

    if (const auto* upload = cJSON_GetObjectItemCaseSensitive(json.get(), "http_upload");
        upload != nullptr) {
        if (!cJSON_IsObject(upload)) {
            throw std::runtime_error("Configuration field http_upload must be a JSON object");
        }
        if (const auto* enabled = cJSON_GetObjectItemCaseSensitive(upload, "enabled");
            enabled != nullptr) {
            if (!cJSON_IsBool(enabled)) {
                throw std::runtime_error("http_upload.enabled must be a boolean");
            }
            settings.sdk.http_upload.enabled = cJSON_IsTrue(enabled);
        }
        if (const auto mode = optional_typed_string(upload, "http_upload", "mode"); mode.has_value()) {
            if (*mode == "adaptive") settings.sdk.http_upload.mode = sc411::MediaPushMode::adaptive;
            else if (*mode == "general") settings.sdk.http_upload.mode = sc411::MediaPushMode::general;
            else if (*mode == "aws_s3") settings.sdk.http_upload.mode = sc411::MediaPushMode::aws_s3;
            else throw std::runtime_error("http_upload.mode must be adaptive, general, or aws_s3");
        }
        if (const auto bind_host = optional_typed_string(upload, "http_upload", "bind_host");
            bind_host.has_value()) {
            settings.sdk.http_upload.bind_host = *bind_host;
        }
        if (cJSON_GetObjectItemCaseSensitive(upload, "port") != nullptr) {
            settings.sdk.http_upload.port = static_cast<std::uint16_t>(
                require_bounded_number(upload, "port", 0, 65535));
        }
        if (const auto advertise_host = optional_typed_string(upload, "http_upload", "advertise_host");
            advertise_host.has_value()) {
            settings.sdk.http_upload.advertise_host = *advertise_host;
        }
        if (cJSON_GetObjectItemCaseSensitive(upload, "advertise_port") != nullptr) {
            settings.sdk.http_upload.advertise_port = static_cast<std::uint16_t>(
                require_bounded_number(upload, "advertise_port", 0, 65535));
        }
        if (const auto scheme = optional_typed_string(upload, "http_upload", "advertise_scheme");
            scheme.has_value()) {
            settings.sdk.http_upload.advertise_scheme = *scheme;
        }
        if (cJSON_GetObjectItemCaseSensitive(upload, "request_ttl_ms") != nullptr) {
            settings.sdk.http_upload.request_ttl_ms = static_cast<std::int64_t>(
                require_bounded_number(upload, "request_ttl_ms", 1, 86400000ULL));
        }
        if (cJSON_GetObjectItemCaseSensitive(upload, "cgi_timeout_ms") != nullptr) {
            settings.sdk.http_upload.cgi_timeout_ms = static_cast<std::int64_t>(
                require_bounded_number(upload, "cgi_timeout_ms", 1, 60000ULL));
        }
        if (const auto cert = optional_typed_string(upload, "http_upload", "tls_cert_file");
            cert.has_value() && !cert->empty()) {
            settings.sdk.http_upload.tls_cert_file = std::filesystem::u8path(*cert);
        }
        if (const auto key = optional_typed_string(upload, "http_upload", "tls_key_file");
            key.has_value() && !key->empty()) {
            settings.sdk.http_upload.tls_key_file = std::filesystem::u8path(*key);
        }
    }

    const auto* http = require_object(json.get(), "http");
    settings.http_port = static_cast<std::uint16_t>(
        require_bounded_number(http, "port", 0, 65535));
    settings.http_token = require_string(http, "token");
    if (settings.http_token.empty()) throw std::runtime_error("http.token must not be empty");
    return settings;
}

std::filesystem::path choose_config() {
    wchar_t path[MAX_PATH]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFile = path;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrFilter = L"JSON configuration\0*.json\0All files\0*.*\0\0";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"Open SC411 Demo configuration";
    if (!GetOpenFileNameW(&dialog)) return {};
    return path;
}

struct App {
    Settings settings;
    std::filesystem::path config_path;
    std::unique_ptr<sc411::Client> client;
    std::unique_ptr<DemoHttpServer> server;
    HWND window = nullptr;
    HWND devices_view = nullptr;
    HWND media_view = nullptr;
    HWND event_view = nullptr;
    HWND status_view = nullptr;
    HWND root_edit = nullptr;
    HWND snapshot_days_edit = nullptr;
    HWND snapshot_gib_edit = nullptr;
    HWND record_days_edit = nullptr;
    HWND record_gib_edit = nullptr;
    std::vector<sc411::Device> devices;
    std::vector<sc411::Media> media;
    HWND details_view = nullptr;
    bool headless = false;

    void start() {
        client = std::make_unique<sc411::Client>(settings.sdk);
        client->start();
        try {
            server = std::make_unique<DemoHttpServer>(*client, settings.sdk.storage.root_dir,
                                                       settings.http_port, settings.http_token);
            server->start();
        } catch (...) {
            server.reset();
            if (client) client->stop();
            client.reset();
            throw;
        }
    }

    void stop() {
        server.reset();
        if (client) client->stop();
        client.reset();
    }

    int selected_device() const {
        if (!devices_view) return -1;
        return static_cast<int>(SendMessageW(devices_view, LB_GETCURSEL, 0, 0));
    }

    void refresh() {
        if (!client || !devices_view) return;
        const auto selection = selected_device();
        devices = client->list_devices();
        SendMessageW(devices_view, LB_RESETCONTENT, 0, 0);
        for (const auto& device : devices) {
            std::wstring label = widen(device.id) + L"   " + widen(device.mac);
            if (!device.serial_number.empty()) label += L"   SN " + widen(device.serial_number);
            SendMessageW(devices_view, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }
        if (!devices.empty()) {
            const auto new_selection = selection >= 0 && selection < static_cast<int>(devices.size())
                ? selection : 0;
            SendMessageW(devices_view, LB_SETCURSEL, new_selection, 0);
        }
        refresh_media();

        const auto connected = client->connected();
        const auto text = L"MQTT " + std::wstring(connected ? L"connected" : L"waiting") +
            L"     HTTP API http://127.0.0.1:" + std::to_wstring(server ? server->port() : 0) +
            L"     Bearer token configured in JSON file";
        SetWindowTextW(status_view, text.c_str());
    }

    void refresh_media() {
        if (!client || !media_view) return;
        const auto selection = selected_device();
        sc411::MediaFilter filter;
        if (selection >= 0 && selection < static_cast<int>(devices.size())) {
            filter.device_id = devices[selection].id;
        }
        filter.limit = 100;
        const auto previous = SendMessageW(media_view, LB_GETCURSEL, 0, 0);
        const auto selected_id = previous >= 0 && static_cast<std::size_t>(previous) < media.size()
            ? media[previous].id : std::string{};
        auto updated = client->list_media(filter);
        if (std::ranges::equal(updated, media, {}, &sc411::Media::id, &sc411::Media::id)) return;
        media = std::move(updated);
        SendMessageW(media_view, LB_RESETCONTENT, 0, 0);
        for (const auto& item : media) {
            const auto kind = item.kind == sc411::MediaKind::snapshot ? L"Image" : L"Video";
            const auto label = std::wstring(kind) + L"   " + widen(item.source_name) + L"   " +
                std::to_wstring(item.size_bytes) + L" bytes";
            SendMessageW(media_view, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }
        const auto selected = std::ranges::find(media, selected_id, &sc411::Media::id);
        if (selected != media.end()) {
            SendMessageW(media_view, LB_SETCURSEL, selected - media.begin(), 0);
        }
    }

    void show_device_details() {
        const auto selected = selected_device();
        if (selected < 0 || selected >= static_cast<int>(devices.size())) return;
        const auto& device = devices[selected];
        std::wstring text = L"Device: " + widen(device.id) + L"    MAC: " + widen(device.mac) +
            L"    SN: " + widen(device.serial_number);
        if (const auto status = client->get_device_status(device.id)) {
            text += L"\r\n\r\nLatest status\r\n" + widen(status->json);
        } else {
            text += L"\r\n\r\nWaiting for a status report.";
        }
        const auto alarms = client->list_alarm_events(device.id);
        text += L"\r\n\r\nRecent alarms";
        if (alarms.empty()) text += L"\r\nNo alarms received.";
        for (std::size_t i = alarms.size(); i > 0 && alarms.size() - i < 20; --i) {
            const auto& alarm = alarms[i - 1];
            text += L"\r\n\r\n" + widen(alarm.event_type) + L"  " + widen(alarm.event_id) +
                L"\r\n" + widen(alarm.json);
        }
        if (!IsWindow(details_view)) {
            details_view = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CLIENTEDGE, L"EDIT", nullptr,
                WS_OVERLAPPEDWINDOW | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                CW_USEDEFAULT, CW_USEDEFAULT, 750, 480, window, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!details_view) return;
            SendMessageW(details_view, EM_SETLIMITTEXT, 0, 0);
        }
        SetWindowTextW(details_view, text.c_str());
        ShowWindow(details_view, SW_SHOWNORMAL);
        SetForegroundWindow(details_view);
    }

    void append_event(const sc411::Event& event) {
        if (!event_view) return;
        std::wstring label;
        switch (event.kind) {
        case sc411::EventKind::connected: label = L"Broker connected"; break;
        case sc411::EventKind::disconnected: label = L"Broker disconnected"; break;
        case sc411::EventKind::device_discovered: label = L"Device discovered"; break;
        case sc411::EventKind::status: label = L"Status received"; break;
        case sc411::EventKind::alarm: label = L"Alarm received"; break;
        case sc411::EventKind::wake:
            label = L"Wake request";
            if (const auto wake = client->get_wake_request(event.id)) {
                switch (wake->state) {
                case sc411::WakeState::accepted: label = L"Wake submitted"; break;
                case sc411::WakeState::broker_acknowledged: label = L"Wake confirmed by broker"; break;
                case sc411::WakeState::failed: label = L"Wake failed"; break;
                case sc411::WakeState::expired: label = L"Wake expired"; break;
                case sc411::WakeState::delivery_unknown: label = L"Wake delivery unknown"; break;
                }
            }
            break;
        case sc411::EventKind::media_ready: label = L"Media saved"; break;
        case sc411::EventKind::error: label = L"Error"; break;
        }
        if (!event.device_id.empty()) label += L"  " + widen(event.device_id);
        if (!event.id.empty()) label += L"  " + widen(event.id);
        if (!event.detail.empty()) label += L"  " + widen(event.detail);
        SendMessageW(event_view, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        const auto count = SendMessageW(event_view, LB_GETCOUNT, 0, 0);
        if (count > 200) SendMessageW(event_view, LB_DELETESTRING, 0, 0);
        SendMessageW(event_view, LB_SETTOPINDEX, SendMessageW(event_view, LB_GETCOUNT, 0, 0) - 1, 0);
    }

    void wake_selected() {
        const auto selection = selected_device();
        if (selection < 0 || selection >= static_cast<int>(devices.size())) return;
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto request_id = "cpp-demo-" + std::to_string(now);
        try {
            const auto request = client->wake(devices[selection].id, request_id);
            const auto message = L"Wake request " + widen(request.request_id) + L": " +
                widen(request.error.empty() ? "accepted" : request.error);
            MessageBoxW(window, message.c_str(), L"SC411 Demo", MB_OK | MB_ICONINFORMATION);
        } catch (const std::exception& error) {
            const auto message = widen(error.what());
            MessageBoxW(window, message.c_str(), L"Wake failed", MB_OK | MB_ICONERROR);
        }
    }

    void open_selected_media() {
        const auto selection = static_cast<int>(SendMessageW(media_view, LB_GETCURSEL, 0, 0));
        if (selection < 0 || selection >= static_cast<int>(media.size())) return;
        std::error_code path_error;
        const auto root = std::filesystem::canonical(settings.sdk.storage.root_dir, path_error);
        if (path_error) {
            MessageBoxW(window, L"Refused to open an unsafe or missing media file.",
                        L"Open media", MB_OK | MB_ICONERROR);
            return;
        }
        const auto file = std::filesystem::canonical(
            settings.sdk.storage.root_dir / media[selection].relative_path, path_error);
        if (path_error) {
            MessageBoxW(window, L"Refused to open an unsafe or missing media file.",
                        L"Open media", MB_OK | MB_ICONERROR);
            return;
        }
        const auto relative = file.lexically_relative(root);
        auto ext = file.extension().wstring();
        for (auto& ch : ext) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        const bool allowed_ext = ext == L".jpg" || ext == L".jpeg" || ext == L".png" ||
                                 ext == L".mp4" || ext == L".mkv" || ext == L".avi" ||
                                 ext == L".ts" || ext == L".mov";
        if (relative.empty() || relative == L"." || *relative.begin() == L".." ||
            !std::filesystem::is_regular_file(file, path_error) || path_error || !allowed_ext) {
            MessageBoxW(window, L"Refused to open an unsafe or missing media file.",
                        L"Open media", MB_OK | MB_ICONERROR);
            return;
        }
        ShellExecuteW(window, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void save_selected_media() {
        const auto selected = SendMessageW(media_view, LB_GETCURSEL, 0, 0);
        if (selected < 0 || static_cast<std::size_t>(selected) >= media.size()) return;
        const auto source = settings.sdk.storage.root_dir / media[selected].relative_path;
        std::wstring target(32768, L'\0');
        const auto name = source.filename().wstring();
        target.replace(0, name.size(), name);
        const auto extension = source.extension().wstring();
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window;
        dialog.lpstrFile = target.data();
        dialog.nMaxFile = static_cast<DWORD>(target.size());
        dialog.lpstrDefExt = extension.empty() ? nullptr : extension.c_str() + 1;
        dialog.Flags = OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (GetSaveFileNameW(&dialog) && !CopyFileW(source.c_str(), target.c_str(), FALSE)) {
            MessageBoxW(window, L"Could not save the media file to the selected path.",
                        L"Save media", MB_OK | MB_ICONERROR);
        }
    }

    void open_media_folder() {
        ShellExecuteW(window, L"open", settings.sdk.storage.root_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void set_current_storage_fields() {
        write_control(root_edit, settings.sdk.storage.root_dir.wstring());
        write_control(snapshot_days_edit, std::to_wstring(settings.sdk.storage.snapshot.retention_days));
        write_control(record_days_edit, std::to_wstring(settings.sdk.storage.record.retention_days));
        const auto to_gib = [](std::uint64_t bytes) {
            std::wostringstream text;
            text << std::fixed << std::setprecision(2) <<
                static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
            return text.str();
        };
        write_control(snapshot_gib_edit, to_gib(settings.sdk.storage.snapshot.max_bytes));
        write_control(record_gib_edit, to_gib(settings.sdk.storage.record.max_bytes));
    }

    void browse_storage_root() {
        BROWSEINFOW dialog{};
        dialog.hwndOwner = window;
        dialog.lpszTitle = L"Select the SC411 media storage directory";
        dialog.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE selected = SHBrowseForFolderW(&dialog);
        if (!selected) return;
        wchar_t path[MAX_PATH]{};
        const bool has_path = SHGetPathFromIDListW(selected, path) != FALSE;
        CoTaskMemFree(selected);
        if (has_path) write_control(root_edit, path);
    }

    void save_storage_settings() {
        const auto parse_days = [](std::wstring_view text) {
            const auto value = narrow(text);
            std::uint32_t result = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
            if (error != std::errc{} || end != value.data() + value.size() || result == 0) {
                throw std::runtime_error("Retention days must be a positive integer");
            }
            return result;
        };
        const auto parse_bytes = [](std::wstring_view text) {
            const auto value = narrow(text);
            double gib = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), gib);
            constexpr double bytes_per_gib = 1024.0 * 1024.0 * 1024.0;
            if (error != std::errc{} || end != value.data() + value.size() ||
                !std::isfinite(gib) || gib <= 0 ||
                gib > 9007199254740991.0 / bytes_per_gib) {
                throw std::runtime_error("Media capacity must be a positive GiB number");
            }
            return static_cast<std::uint64_t>(std::round(gib * bytes_per_gib));
        };

        auto root_text = read_control(root_edit);
        if (root_text.empty()) throw std::runtime_error("Choose a media storage directory");
        const auto root = std::filesystem::path(root_text);
        if (!root.is_absolute()) throw std::runtime_error("Media storage directory must be an absolute path");
        const auto snapshot_days = parse_days(read_control(snapshot_days_edit));
        const auto snapshot_bytes = parse_bytes(read_control(snapshot_gib_edit));
        const auto record_days = parse_days(read_control(record_days_edit));
        const auto record_bytes = parse_bytes(read_control(record_gib_edit));

        std::ifstream input(config_path, std::ios::binary);
        const std::string source(std::istreambuf_iterator<char>(input), {});
        input.close();
        if (!input) throw std::runtime_error("Could not read the configuration file");
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> json(
            cJSON_ParseWithLength(source.data(), source.size()), cJSON_Delete);
        auto* storage = cJSON_GetObjectItemCaseSensitive(json.get(), "storage");
        auto* snapshot = cJSON_GetObjectItemCaseSensitive(storage, "snapshot");
        auto* record = cJSON_GetObjectItemCaseSensitive(storage, "record");
        if (!cJSON_IsObject(json.get()) || !cJSON_IsObject(storage) ||
            !cJSON_IsObject(snapshot) || !cJSON_IsObject(record)) {
            throw std::runtime_error("Storage settings in the JSON file are invalid");
        }
        const auto root_utf8 = narrow(root_text);
        cJSON_ReplaceItemInObjectCaseSensitive(storage, "root_dir",
                                                cJSON_CreateString(root_utf8.c_str()));
        cJSON_ReplaceItemInObjectCaseSensitive(snapshot, "retention_days",
                                                cJSON_CreateNumber(snapshot_days));
        cJSON_ReplaceItemInObjectCaseSensitive(snapshot, "max_bytes",
                                                cJSON_CreateNumber(static_cast<double>(snapshot_bytes)));
        cJSON_ReplaceItemInObjectCaseSensitive(record, "retention_days",
                                                cJSON_CreateNumber(record_days));
        cJSON_ReplaceItemInObjectCaseSensitive(record, "max_bytes",
                                                cJSON_CreateNumber(static_cast<double>(record_bytes)));
        std::unique_ptr<char, decltype(&cJSON_free)> serialized(
            cJSON_PrintUnformatted(json.get()), cJSON_free);
        if (!serialized) throw std::runtime_error("Could not serialize storage settings");
        auto temporary = config_path;
        temporary += L".tmp";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output << serialized.get();
            if (!output) throw std::runtime_error("Could not write the configuration file");
        }
        if (!MoveFileExW(temporary.c_str(), config_path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::filesystem::remove(temporary);
            throw std::runtime_error("Could not replace the configuration file");
        }

        app_stop_and_restart(root, snapshot_days, snapshot_bytes, record_days, record_bytes);
    }

    void app_stop_and_restart(const std::filesystem::path& root,
                              std::uint32_t snapshot_days, std::uint64_t snapshot_bytes,
                              std::uint32_t record_days, std::uint64_t record_bytes) {
        stop();
        settings.sdk.storage.root_dir = root;
        settings.sdk.storage.snapshot = {snapshot_days, snapshot_bytes};
        settings.sdk.storage.record = {record_days, record_bytes};
        start();
        refresh();
    }

    void pump_events() {
        if (!client) return;
        for (const auto& event : client->poll_events(0)) append_event(event);
        refresh();
    }
};

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        app = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->window = window;
    }
    if (!app) return DefWindowProcW(window, message, wparam, lparam);

    switch (message) {
    case WM_CREATE:
        CreateWindowW(L"STATIC", L"Media directory", WS_CHILD | WS_VISIBLE,
                      16, 14, 110, 24, window, nullptr, nullptr, nullptr);
        app->root_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 130, 10, 640, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(root_edit_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Choose...", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            780, 10, 100, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(browse_root_button_id)), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Image days", WS_CHILD | WS_VISIBLE,
                      16, 48, 105, 24, window, nullptr, nullptr, nullptr);
        app->snapshot_days_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 118, 44, 64, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(snapshot_days_id)), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Image max GiB", WS_CHILD | WS_VISIBLE,
                      196, 48, 105, 24, window, nullptr, nullptr, nullptr);
        app->snapshot_gib_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 300, 44, 90, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(snapshot_gib_id)), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Record days", WS_CHILD | WS_VISIBLE,
                      420, 48, 105, 24, window, nullptr, nullptr, nullptr);
        app->record_days_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 522, 44, 64, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(record_days_id)), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Record max GiB", WS_CHILD | WS_VISIBLE,
                      604, 48, 110, 24, window, nullptr, nullptr, nullptr);
        app->record_gib_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 714, 44, 90, 26, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(record_gib_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Save and restart", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            900, 10, 150, 34, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(apply_settings_button_id)), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"SC411 devices", WS_CHILD | WS_VISIBLE,
                      16, 84, 250, 24, window, nullptr, nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Recent events", WS_CHILD | WS_VISIBLE,
                      440, 84, 250, 24, window, nullptr, nullptr, nullptr);
        app->devices_view = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY, 16, 110, 400, 190, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(device_list_id)), nullptr, nullptr);
        app->event_view = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
            WS_CHILD | WS_VISIBLE | WS_VSCROLL, 440, 110, 620, 190, window, nullptr, nullptr, nullptr);
        CreateWindowW(L"STATIC", L"Completed media", WS_CHILD | WS_VISIBLE,
                      16, 318, 250, 24, window, nullptr, nullptr, nullptr);
        app->media_view = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY,
            16, 344, 1044, 316, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(media_list_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Wake selected device", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            16, 680, 175, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(wake_button_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Open selected media", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            205, 680, 175, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(open_media_button_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Open media folder", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            394, 680, 160, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(open_folder_button_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Refresh", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            568, 680, 100, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(refresh_button_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Device status and alarms", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            682, 680, 178, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(details_button_id)), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Save media as...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            874, 680, 150, 32, window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(save_media_button_id)), nullptr, nullptr);
        app->status_view = CreateWindowW(L"STATIC", L"Starting...", WS_CHILD | WS_VISIBLE,
            16, 728, 1044, 24, window, nullptr, nullptr, nullptr);
        app->set_current_storage_fields();
        SetTimer(window, 1, 750, nullptr);
        app->refresh();
        return 0;
    case WM_SIZE: {
        const int width = LOWORD(lparam);
        const int height = HIWORD(lparam);
        const int top_width = (width - 54) / 2;
        MoveWindow(app->devices_view, 16, 110, top_width, 190, TRUE);
        MoveWindow(app->event_view, 38 + top_width, 110, width - top_width - 54, 190, TRUE);
        MoveWindow(app->media_view, 16, 344, width - 32, height - 464, TRUE);
        MoveWindow(app->status_view, 16, height - 42, width - 32, 24, TRUE);
        MoveWindow(GetDlgItem(window, wake_button_id), 16, height - 86, 175, 32, TRUE);
        MoveWindow(GetDlgItem(window, open_media_button_id), 205, height - 86, 175, 32, TRUE);
        MoveWindow(GetDlgItem(window, open_folder_button_id), 394, height - 86, 160, 32, TRUE);
        MoveWindow(GetDlgItem(window, refresh_button_id), 568, height - 86, 100, 32, TRUE);
        MoveWindow(GetDlgItem(window, details_button_id), 682, height - 86, 178, 32, TRUE);
        MoveWindow(GetDlgItem(window, save_media_button_id), 874, height - 86, 150, 32, TRUE);
        return 0;
    }
    case WM_TIMER:
        app->pump_events();
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case details_button_id: app->show_device_details(); return 0;
        case save_media_button_id: app->save_selected_media(); return 0;
        case wake_button_id: app->wake_selected(); return 0;
        case open_media_button_id: app->open_selected_media(); return 0;
        case open_folder_button_id: app->open_media_folder(); return 0;
        case refresh_button_id: app->refresh(); return 0;
        case browse_root_button_id: app->browse_storage_root(); return 0;
        case apply_settings_button_id:
            try {
                app->save_storage_settings();
                MessageBoxW(window, L"Storage settings saved and the SDK restarted.",
                            L"SC411 Demo", MB_OK | MB_ICONINFORMATION);
            } catch (const std::exception& error) {
                const auto text = widen(error.what());
                MessageBoxW(window, text.c_str(), L"Storage settings", MB_OK | MB_ICONERROR);
            }
            return 0;
        case device_list_id:
            if (HIWORD(wparam) == LBN_SELCHANGE) app->refresh_media();
            return 0;
        case media_list_id:
            if (HIWORD(wparam) == LBN_DBLCLK) app->open_selected_media();
            return 0;
        }
        break;
    case WM_DESTROY:
        KillTimer(window, 1);
        app->stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

BOOL WINAPI console_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        keep_running.store(false);
        return TRUE;
    }
    return FALSE;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    bool headless = false;
    try {
        int count = 0;
        std::unique_ptr<LPWSTR, decltype(&LocalFree)> arguments(
            CommandLineToArgvW(GetCommandLineW(), &count), LocalFree);
        std::filesystem::path config_path;
        for (int i = 1; i < count; ++i) {
            if (std::wstring_view(arguments.get()[i]) == L"--headless") headless = true;
            else if (std::wstring_view(arguments.get()[i]) == L"--config" && i + 1 < count)
                config_path = arguments.get()[++i];
        }
        if (config_path.empty() && !headless) config_path = choose_config();
        if (config_path.empty()) return headless ? 2 : 0;

        App app;
        app.settings = read_settings(config_path);
        app.config_path = config_path;
        app.headless = headless;
        app.start();
        if (headless) {
            AttachConsole(ATTACH_PARENT_PROCESS);
            SetConsoleCtrlHandler(console_handler, TRUE);
            while (keep_running.load()) Sleep(100);
            app.stop();
            return 0;
        }

        WNDCLASSEXW window_class_data{};
        window_class_data.cbSize = sizeof(window_class_data);
        window_class_data.hInstance = instance;
        window_class_data.lpfnWndProc = window_proc;
        window_class_data.lpszClassName = window_class;
        window_class_data.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        window_class_data.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        if (!RegisterClassExW(&window_class_data)) throw std::runtime_error("Could not register window class");
        HWND window = CreateWindowExW(0, window_class, L"SC411 MQTT SDK Demo",
            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1090, 790, nullptr, nullptr,
            instance, &app);
        if (!window) throw std::runtime_error("Could not create demo window");
        ShowWindow(window, show);
        UpdateWindow(window);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    } catch (const std::exception& error) {
        if (headless) {
            AttachConsole(ATTACH_PARENT_PROCESS);
            const auto line = std::string("SC411 Demo startup failed: ") + error.what() + "\r\n";
            if (HANDLE stderr_handle = GetStdHandle(STD_ERROR_HANDLE);
                stderr_handle != nullptr && stderr_handle != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(stderr_handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
            }
            return 1;
        }
        const auto message = widen(error.what());
        MessageBoxW(nullptr, message.c_str(), L"SC411 Demo startup failed", MB_OK | MB_ICONERROR);
        return 1;
    }
}
