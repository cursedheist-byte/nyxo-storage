// nyxo_service entry point.
//
// The storage engine and metadata store are implemented in nyxo_core and
// covered by tests. Mounting N: requires the WinFsp adapter
// (NYXO_ENABLE_WINSFSP=ON, driver installed with administrator rights), which
// this build does not include, so this executable only reports status and
// refuses to pretend a drive is mounted.
#include <cstdio>
#include <cstring>
#include <string>

#include "nyxo/app/prerequisites.h"
#include "nyxo/filesystem/winfsp_fs.h"
#include "nyxo/version.h"

// Single-binary integration: nyxo.exe dispatches here (see src/app/main.cpp).
namespace nyxo::app {
int runService(int argc, char** argv);
}
#ifndef NYXO_MONOLITH
int main(int argc, char** argv) {
    return nyxo::app::runService(argc, argv);
}
#endif

namespace nyxo::app {

int runService(int argc, char** argv) {
    if (argc > 1 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-v") == 0)) {
        std::printf("%s %s\n", std::string(nyxo::kProductName).c_str(),
                    std::string(nyxo::versionString()).c_str());
        return 0;
    }
    std::printf("%s %s\n", std::string(nyxo::kProductName).c_str(),
                std::string(nyxo::versionString()).c_str());
    std::printf("Virtual namespace capacity: %llu bytes (1 PB display limit, not guaranteed storage)\n",
                static_cast<unsigned long long>(nyxo::kMaxVirtualCapacity));
    // Ask the adapter itself rather than a compile-time macro: this line used
    // to sit behind NYXO_WITH_WINSFSP, which nothing ever defined, so a build
    // that could mount perfectly well still printed "NOT AVAILABLE". A
    // capability report must come from the object that performs the work.
    const bool haveFsp = filesystem::winfspAvailable();
    std::printf("WinFsp filesystem adapter: %s\n", haveFsp ? "available" : "NOT available");
    if (!haveFsp) {
        std::printf("  Drive mount (N:) needs the WinFsp driver; start the app normally and\n"
                    "  it offers to install what is missing before the window opens.\n");
    }
    // Same detection the GUI gate uses, so a report from the field can be
    // compared against what this machine actually has.
    {
        const auto prerequisites = detectPrerequisites();
        std::printf("System requirements: %s\n", summarise(prerequisites).c_str());
        for (const auto& p : prerequisites) {
            const char* state = "unknown";
            switch (p.state) {
            case PrerequisiteState::Satisfied: state = "OK"; break;
            case PrerequisiteState::Missing: state = "MISSING"; break;
            case PrerequisiteState::Outdated: state = "OUTDATED"; break;
            case PrerequisiteState::Unknown: state = "unknown"; break;
            }
            std::printf("  [%-8s] %-40s %s\n", state, p.name.c_str(), p.detail.c_str());
            if ((p.state == PrerequisiteState::Missing ||
                 p.state == PrerequisiteState::Outdated) &&
                !p.downloadUrl.empty()) {
                std::printf("             install from: %s\n", p.downloadUrl.c_str());
            }
        }
    }

    std::printf("Available tools in this build tree:\n"
#ifdef NYXO_MONOLITH
                "  nyxo service                   this report\n"
                "  nyxo gui                       desktop application\n"
                "  nyxo ctl <command>             encrypted storage CLI (put/get/ls/stat/rm,\n"
                "                                 mkdir/check/recovery-create/recovery-restore)\n"
                "  nyxo login --probe             verify TDLib connectivity (no phone submitted)\n"
                "  nyxo login                     owner login (phone + code from Telegram)\n"
                "                                 and real upload/download/read/delete round-trip\n"
                "  nyxo test                      unit tests for auth, chunking, hashing,\n"
                "                                 AES-256-GCM/DPAPI keystore, SQLite metadata,\n"
                "                                 storage engine\n"
                "  nyxo bench                     local benchmarks\n");
#else
                "  nyxo_login  --probe            verify TDLib connectivity (no phone submitted)\n"
                "  scripts\\login.bat              owner login (phone + code from Telegram) and\n"
                "                                 real upload/download/read/delete round-trip\n"
                "  scripts\\ctl.bat                encrypted storage CLI (put/get/ls/stat/rm/check,\n"
                "                                 recovery-create, recovery-restore)\n"
                "  nyxo_tests.exe                 unit tests for auth, chunking, hashing,\n"
                "                                 AES-256-GCM/DPAPI keystore, SQLite metadata,\n"
                "                                 storage engine\n"
                "  nyxo_bench.exe                 local benchmarks\n");
#endif
    return 0;
}

}  // namespace nyxo::app
