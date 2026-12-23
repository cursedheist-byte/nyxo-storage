// src/app/mount_on_login.cpp — headless "mount the drive now" entry point.
//
// This is what the per-user "NYXO STORAGE Mount" scheduled task runs at sign-in.
// It deliberately does not touch Qt: it starts the engine, waits until the
// metadata store and Telegram client are ready, mounts the configured drive,
// and then stays resident so the mounted volume keeps working.
//
// It is started by the Task Scheduler at logon, so it must be quiet and must
// never show a window. Failures are written to a small log next to the data
// root so a support case can see why a mount did not appear.

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "nyxo/app/settings.h"
#include "nyxo/env.h"
#include "nyxo/version.h"

// Re-use the real CLI mount implementation instead of a second, drifting copy.
namespace nyxo::app {
int runCtl(int argc, char** argv);
}

namespace {

std::filesystem::path dataRoot() {
    if (const std::string overridePath = nyxo::envVar("NYXO_DATA_DIR"); !overridePath.empty()) {
        return std::filesystem::path(overridePath);
    }
    if (const std::string local = nyxo::envVar("LOCALAPPDATA"); !local.empty()) {
        return std::filesystem::path(local) / "NYXO";
    }
    return std::filesystem::temp_directory_path() / "NYXO";
}

void appendLog(const std::string& message) {
    std::error_code ec;
    const auto root = dataRoot();
    std::filesystem::create_directories(root, ec);
    const auto path = root / "mount-on-login.log";
    FILE* f = nullptr;
    if (fopen_s(&f, path.string().c_str(), "ab") == 0 && f != nullptr) {
        std::fputs(message.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

}  // namespace

namespace nyxo::app {

int runMountOnLogin(int argc, char** argv) {
    (void)argc;
    (void)argv;

    // Sign-in must be invisible: this process is started by the HKCU Run key,
    // which gives a console-subsystem binary a visible console window. Detach
    // from it immediately so the user sees nothing at all while the drive is
    // brought up in the background.
    if (HWND console = GetConsoleWindow()) {
        ShowWindow(console, SW_HIDE);
    }
    FreeConsole();

    const app::SettingsStore store(dataRoot() / "settings.ini");
    const app::UserSettings settings = store.load();
    if (!settings.autoMount) {
        appendLog("mount-on-login: skipped, automatic mounting is disabled");
        return 0;
    }

    // `ctl mount <letter>` blocks for as long as the volume is mounted, which is
    // exactly the lifetime this task needs. Arguments are the same shape the
    // CLI expects: argv[0] is the program name.
    std::string letter = settings.driveLetter;
    if (letter.size() > 2) letter.resize(2);  // tolerate "N:\" in the settings file

    appendLog("mount-on-login: mounting " + letter);
    char* args[] = {const_cast<char*>("nyxo"), const_cast<char*>("mount"),
                    letter.data(), nullptr};
    const int rc = runCtl(3, args);
    appendLog("mount-on-login: mount exited with code " + std::to_string(rc));
    return rc;
}

}  // namespace nyxo::app
