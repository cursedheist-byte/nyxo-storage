// src/app/main.cpp — single-binary entry point for NYXO STORAGE.
//
// One executable, `nyxo.exe`, carries the desktop application and every
// command-line tool that used to ship as a separate .exe:
//
//   nyxo.exe                      open the desktop app
//   nyxo.exe gui                  open the desktop app explicitly
//   nyxo.exe ctl <command> ...    encrypted storage CLI
//   nyxo.exe login [--probe]      TDLib connectivity probe / owner login
//   nyxo.exe service              environment and capability report
//   nyxo.exe test [gtest args]    unit tests
//   nyxo.exe bench                local benchmarks
//   nyxo.exe help | --version
//
// The old stand-alone executables still build when NYXO_MONOLITH=OFF.
//
// How the merge works: each former `main` now lives in namespace nyxo::app as
// `runCtl`, `runLogin`, `runGui`, `runTests`, `runBench`, `runService`. They are
// ordinary functions linked into this one executable, so no child process is
// spawned and no extra module is loaded — the "single one" is one real program.
//
// The binary is a console-subsystem program because most of its tools write to
// a terminal. When it opens the GUI it releases the console, so double-clicking
// from Explorer does not leave a stray console window behind.

#include <windows.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include "nyxo/version.h"

namespace nyxo::app {
#ifdef NYXO_WITH_QT
int runGui(int argc, char** argv);
#endif
int runCtl(int argc, char** argv);
int runMountOnLogin(int argc, char** argv);
int runLogin(int argc, char** argv);
int runService(int argc, char** argv);
int runTests(int argc, char** argv);
int runBench(int argc, char** argv);
}  // namespace nyxo::app

namespace {

constexpr const char* kUsage =
    "NYXO STORAGE - one executable, every tool.\n"
    "\n"
    "Usage:\n"
    "  nyxo                          open the desktop application\n"
    "  nyxo gui                      open the desktop application\n"
    "  nyxo ctl <command> [args]     encrypted storage CLI\n"
    "  nyxo mount-on-login           mount the drive at sign-in (no window)\n"
    "  nyxo login [--probe]          TDLib probe / owner Telegram login\n"
    "  nyxo service                  environment and capability report\n"
    "  nyxo test  [gtest args]       unit tests\n"
    "  nyxo bench                    local benchmarks\n"
    "  nyxo help | --version\n"
    "\n"
    "ctl commands: status, put, get, ls, stat, rm, mkdir, check,\n"
    "              recovery-create, recovery-restore,\n"
    "              vault-save, vault-restore\n"
    "Run `nyxo ctl` with no arguments for the full storage CLI help.\n";

// The sub-tools index their own arguments from argv[1], exactly as they did
// when each was a separate executable. Shifting by one keeps `nyxo ctl status`
// looking like `nyxo_ctl status` to runCtl: argv = {"ctl", "status"}.
std::pair<int, char**> shift(int argc, char** argv) {
    return {argc - 1, argv + 1};
}

int openGui(int argc, char** argv) {
#ifdef NYXO_WITH_QT
    // Detach from any console the user owns so launching the desktop app does
    // not leave a terminal open behind the window.
    FreeConsole();
    // Present a clean argv to Qt: just the program name plus any switches the
    // GUI itself understands, so subcommand tokens such as "gui" are not
    // mistaken for options but `--prerequisite-preview <path>` still arrives.
    std::vector<char*> clean;
    clean.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--prerequisite-preview") {
            clean.push_back(argv[i]);
            if (i + 1 < argc && argv[i + 1][0] != '-') clean.push_back(argv[++i]);
        } else if (arg == "--layout-check" || arg == "--layout-check-min") {
            clean.push_back(argv[i]);
        }
    }
    clean.push_back(nullptr);
    return nyxo::app::runGui(static_cast<int>(clean.size()) - 1, clean.data());
#else
    (void)argc;
    (void)argv;
    std::fputs("This build has no GUI (compiled with NYXO_ENABLE_QT=OFF).\n"
               "Run `nyxo help` for the command-line tools.\n",
               stderr);
    return 3;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        // Double-clicked or no arguments: the customer experience is the GUI.
        return openGui(argc, argv);
    }

    const std::string_view cmd = argv[1];

    if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        std::fputs(kUsage, stdout);
        return 0;
    }
    if (cmd == "--version" || cmd == "-v" || cmd == "version") {
        std::printf("%s %s\n", std::string(nyxo::kProductName).c_str(),
                    std::string(nyxo::versionString()).c_str());
        return 0;
    }

    if (cmd == "gui") return openGui(argc, argv);

    if (cmd == "layout-check") {
#ifdef NYXO_WITH_QT
        // Keep the console: the whole point is to print a measurement report.
        char* check[] = {argv[0], const_cast<char*>("--layout-check"),
                          const_cast<char*>("--layout-check-min"), nullptr};
        return nyxo::app::runGui(3, check);
#else
        std::fputs("This build has no GUI (compiled with NYXO_ENABLE_QT=OFF).\n", stderr);
        return 3;
#endif
    }

#ifdef NYXO_WITH_QT
    if (cmd == "prerequisite-preview") {
        // Keep the console: the point is to report the screenshot path and the
        // exit status, like layout-check.
        char* preview[] = {argv[0], const_cast<char*>("--prerequisite-preview"),
                           argc > 2 ? argv[2] : const_cast<char*>(""), nullptr};
        return nyxo::app::runGui(argc > 2 ? 3 : 2, preview);
    }
#endif

    const auto [subArgc, subArgv] = shift(argc, argv);
    if (cmd == "ctl") return nyxo::app::runCtl(subArgc, subArgv);
    if (cmd == "mount-on-login") return nyxo::app::runMountOnLogin(0, nullptr);
    if (cmd == "login") return nyxo::app::runLogin(subArgc, subArgv);
    if (cmd == "service") return nyxo::app::runService(subArgc, subArgv);
    if (cmd == "test" || cmd == "tests") return nyxo::app::runTests(subArgc, subArgv);
    if (cmd == "bench" || cmd == "benchmark") return nyxo::app::runBench(0, nullptr);

    std::fprintf(stderr, "unknown command: %s\n\n", std::string(cmd).c_str());
    std::fputs(kUsage, stderr);
    return 2;
}
