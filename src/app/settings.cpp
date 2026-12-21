// settings.cpp — key=value persistence for UserSettings.

#include "nyxo/app/settings.h"

#include "nyxo/env.h"

#include <fstream>

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <string_view>

namespace nyxo::app {
namespace {

std::string trim(std::string_view in) {
    std::size_t b = 0;
    std::size_t e = in.size();
    while (b < e && std::isspace(static_cast<unsigned char>(in[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(in[e - 1]))) --e;
    return std::string(in.substr(b, e - b));
}

bool parseBool(std::string_view v) {
    return v == "1" || v == "true" || v == "yes" || v == "on";
}

std::uint64_t parseU64(std::string_view v, std::uint64_t fallback) {
    try {
        std::size_t consumed = 0;
        const auto n = std::stoull(std::string(v), &consumed);
        if (consumed == 0) return fallback;
        return static_cast<std::uint64_t>(n);
    } catch (...) {
        return fallback;
    }
}

std::size_t parseSize(std::string_view v, std::size_t fallback) {
    try {
        std::size_t consumed = 0;
        const auto n = std::stoull(std::string(v), &consumed);
        if (consumed == 0) return fallback;
        return static_cast<std::size_t>(n);
    } catch (...) {
        return fallback;
    }
}

}  // namespace


// ---------------------------------------------------------------------------
// Sign-in registration (HKCU Run value)
// ---------------------------------------------------------------------------
namespace {

// Registry path and value name for the sign-in entry.
constexpr const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValue = L"NYXO STORAGE";

std::string quoteForCommand(const std::string& value) { return "\"" + value + "\""; }

}  // namespace

std::string currentExecutablePath() {
    wchar_t module[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, module, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    const int len =
        WideCharToMultiByte(CP_UTF8, 0, module, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(len), char(0));
    WideCharToMultiByte(CP_UTF8, 0, module, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
}

namespace {

std::string readRegisteredCommand() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return {};
    wchar_t buffer[2048]{};
    DWORD bytes = sizeof buffer;
    DWORD type = 0;
    const LONG rc =
        RegQueryValueExW(key, kRunValue, nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &bytes);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<std::size_t>(len - 1), char(0));
    WideCharToMultiByte(CP_UTF8, 0, buffer, -1, out.data(), len, nullptr, nullptr);
    return out;
}

}  // namespace

std::string autoStartCommand() { return readRegisteredCommand(); }

bool autoStartRegistered() { return !readRegisteredCommand().empty(); }

namespace {

// Directory that holds the per-user generated helper files (settings, hidden
// sign-in launcher). Same rule as the rest of the app: %LOCALAPPDATA%/NYXO.
std::filesystem::path exeAutoStartDir() {
    if (const std::string local = nyxo::envVar("LOCALAPPDATA"); !local.empty()) {
        return std::filesystem::path(local) / "NYXO";
    }
    return std::filesystem::temp_directory_path() / "NYXO";
}

// Writes a tiny hidden-launcher script next to the settings file and returns
// the command that runs it. A console-subsystem binary started straight from
// the Run key always gets a console window, and FreeConsole() runs only after
// the window has already flashed on screen. WScript.Shell.Run with a window
// style of 0 starts the process with no window at all, so sign-in is silent.
std::string writeHiddenLauncher(const std::string& exe, const std::filesystem::path& dir,
                                std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto script = dir / "mount-on-login.vbs";
    const std::string target = quoteForCommand(exe) + " mount-on-login";
    const std::string body = "Set sh = CreateObject(\"WScript.Shell\")\r\n" +
                             std::string("sh.Run \"") + target + "\", 0, False\r\n";
    std::ofstream out(script, std::ios::binary | std::ios::trunc);
    if (!out) {
        if (error) *error = "cannot write the hidden launcher script";
        return {};
    }
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    out.close();
    if (!out) {
        if (error) *error = "cannot write the hidden launcher script";
        return {};
    }
    return "wscript.exe //B //Nologo " + quoteForCommand(script.string());
}

}  // namespace

bool enableAutoStart(std::string* error) {
    const std::string exe = currentExecutablePath();
    if (exe.empty()) {
        if (error) *error = "cannot determine the path of nyxo.exe";
        return false;
    }
    const std::string command = writeHiddenLauncher(exe, exeAutoStartDir(), error);
    if (command.empty()) return false;

    const int wideLen = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
    if (wideLen <= 0) {
        if (error) *error = "cannot encode the sign-in command";
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wideLen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), wideLen);

    HKEY key = nullptr;
    const LONG open =
        RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr);
    if (open != ERROR_SUCCESS) {
        if (error) *error = "cannot open the Run registry key";
        return false;
    }
    const LONG rc =
        RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(wide.c_str()),
                       static_cast<DWORD>(wide.size() * sizeof(wchar_t)));
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        if (error) *error = "cannot write the Run registry value";
        return false;
    }
    return true;
}

bool disableAutoStart(std::string* error) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return true;  // nothing registered
    }
    const LONG rc = RegDeleteValueW(key, kRunValue);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        if (error) *error = "cannot remove the Run registry value";
        return false;
    }
    return true;
}

SettingsStore::SettingsStore(std::filesystem::path path) : path_(std::move(path)) {}

UserSettings SettingsStore::load() const {
    UserSettings settings;
    std::ifstream in(path_);
    if (!in) return settings;  // first run: defaults

    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(std::string_view(line).substr(0, eq));
        const std::string value = trim(std::string_view(line).substr(eq + 1));

        if (key == "driveLetter" && value.size() >= 2) {
            settings.driveLetter = value;
        } else if (key == "autoMount") {
            settings.autoMount = parseBool(value);
        } else if (key == "ramCacheBytes") {
            settings.ramCacheBytes = parseU64(value, settings.ramCacheBytes);
        } else if (key == "uploadConcurrency") {
            settings.uploadConcurrency =
                std::clamp<std::size_t>(parseSize(value, settings.uploadConcurrency), 1, 8);
        }
    }
    return settings;
}

bool SettingsStore::save(const UserSettings& settings, std::string* error) const {
    std::error_code ec;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
    }
    // Write to a temporary file and rename, so a crash mid-write cannot leave a
    // half-written settings file behind.
    const auto tmp = path_.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error) *error = "cannot write " + tmp;
            return false;
        }
        out << "# NYXO STORAGE settings\n";
        out << "driveLetter=" << settings.driveLetter << "\n";
        out << "autoMount=" << (settings.autoMount ? 1 : 0) << "\n";
        out << "ramCacheBytes=" << settings.ramCacheBytes << "\n";
        out << "uploadConcurrency=" << settings.uploadConcurrency << "\n";
        out.flush();
        if (!out) {
            if (error) *error = "cannot flush " + tmp;
            return false;
        }
    }
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        // Rename over an existing file can fail on some filesystems; fall back
        // to a direct overwrite rather than losing the settings.
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
        std::filesystem::rename(tmp, path_, ignored);
        if (ignored) {
            if (error) *error = "cannot save " + path_.string() + ": " + ignored.message();
            return false;
        }
    }
    return true;
}

}  // namespace nyxo::app
