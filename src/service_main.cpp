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
#ifdef NYXO_WITH_WINSFSP
    std::printf("WinFsp filesystem adapter: compiled in\n");
#else
    std::printf("Drive mount (N:): NOT AVAILABLE in this build.\n"
                "  The WinFsp filesystem adapter is not compiled and the WinFsp driver\n"
                "  is not installed on this machine (requires administrator rights).\n");
#endif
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
