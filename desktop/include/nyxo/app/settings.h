#pragma once

// Persistent user preferences for the desktop app.
//
// Stored as a tiny "key=value" text file under the data root so the settings
// survive a restart without adding another binary format or dependency. Only
// plain, non-secret values live here; keys and tokens never do.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace nyxo::app {

struct UserSettings {
    // Drive
    std::string driveLetter = "N:";
    // Mount the drive automatically when this user signs in to Windows.
    bool autoMount = false;

    // Engine
    std::uint64_t ramCacheBytes = 64ull * 1024ull * 1024ull;
    std::size_t uploadConcurrency = 2;
};

// "Mount at sign-in" registration.
//
// Uses a per-user HKCU\...\Run value: writing it needs no administrator rights
// and the entry starts with the user's own token, so enabling this never shows
// a UAC prompt. (A Task Scheduler ONLOGON task does require elevation.)
std::string autoStartCommand();           // value currently registered, "" if none
bool autoStartRegistered();
bool enableAutoStart(std::string* error);
bool disableAutoStart(std::string* error);

// Path of the running executable, for registering the sign-in entry.
std::string currentExecutablePath();

class SettingsStore {
public:
    // path is the settings file (usually <dataRoot>/settings.ini).
    explicit SettingsStore(std::filesystem::path path);

    // Missing or malformed values fall back to the struct defaults; a broken
    // file must never stop the app from starting.
    UserSettings load() const;
    bool save(const UserSettings& settings, std::string* error) const;

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace nyxo::app
