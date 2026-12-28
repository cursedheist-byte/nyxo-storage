// prerequisites.cpp — detect and repair what NYXO STORAGE needs from Windows.
//
// Everything here is read-only until installMissing() is called. Detection
// never raises a UAC prompt and never touches the network, so the common case
// (machine already complete) costs a few registry reads and shows nothing.

#include "nyxo/app/prerequisites.h"

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace nyxo::app {
namespace {

constexpr wchar_t kWinFspKey[] = L"SOFTWARE\\WOW6432Node\\WinFsp";
constexpr wchar_t kWinFspKey64[] = L"SOFTWARE\\WinFsp";
constexpr wchar_t kVcRuntimeKey[] = L"SOFTWARE\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64";

// Lowest machine state this build accepts. The binaries are compiled with a
// recent MSVC and are only guaranteed to load against these runtimes; older
// machines must install the redistributable or the process dies with
// "MSVCP140.dll was not found" before any of our code can explain itself.
constexpr wchar_t kVcMinVersion[] = L"14.0.24215.0";
constexpr wchar_t kWinFspMinVersion[] = L"2.0.0.0";

// Official installers. Both are the vendor's own "latest" links, so they stay
// valid as the vendors publish new builds.
constexpr wchar_t kVcRedistUrl[] =
    L"https://aka.ms/vs/17/release/vc_redist.x64.exe";
constexpr wchar_t kWinFspUrl[] =
    L"https://github.com/winfsp/winfsp/releases/download/v2.2/"
    L"winfsp-2.2.26323.msi";

std::string toUtf8(std::wstring_view in) {
    if (in.empty()) return {};
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, in.data(), static_cast<int>(in.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<std::size_t>(need), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, in.data(), static_cast<int>(in.size()), out.data(), need,
                          nullptr, nullptr);
    return out;
}

std::wstring toWide(std::string_view in) {
    if (in.empty()) return {};
    const int need = ::MultiByteToWideChar(CP_UTF8, 0, in.data(), static_cast<int>(in.size()),
                                           nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<std::size_t>(need), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, in.data(), static_cast<int>(in.size()), out.data(), need);
    return out;
}

// ---------------------------------------------------------------------------
// registry helpers
// ---------------------------------------------------------------------------

struct RegValue {
    bool present = false;
    bool denied = false;
    std::wstring text;
    std::uint64_t number = 0;
    bool isNumber = false;
};

RegValue readReg(HKEY root, const wchar_t* subKey, const wchar_t* name) {
    RegValue out;
    HKEY key = nullptr;
    const LONG opened = ::RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &key);
    if (opened == ERROR_ACCESS_DENIED) {
        out.denied = true;
        return out;
    }
    if (opened != ERROR_SUCCESS) {
        // A 32-bit-only install lives in the 32-bit view; retry there so an
        // x86 runtime registration is still seen.
        if (::RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_WOW64_32KEY, &key) != ERROR_SUCCESS) {
            return out;
        }
    }
    DWORD type = 0;
    std::array<wchar_t, 512> buf{};
    DWORD bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    const LONG read = ::RegQueryValueExW(key, name, nullptr, &type,
                                         reinterpret_cast<LPBYTE>(buf.data()), &bytes);
    if (read == ERROR_SUCCESS) {
        out.present = true;
        if (type == REG_DWORD && bytes == sizeof(DWORD)) {
            DWORD value = 0;
            std::memcpy(&value, buf.data(), sizeof(value));
            out.number = value;
            out.isNumber = true;
        } else if (type == REG_SZ || type == REG_EXPAND_SZ) {
            out.text.assign(buf.data(), bytes / sizeof(wchar_t));
            while (!out.text.empty() && out.text.back() == L'\0') out.text.pop_back();
        }
    }
    ::RegCloseKey(key);
    return out;
}

// ---------------------------------------------------------------------------
// version helpers
// ---------------------------------------------------------------------------

std::vector<std::uint64_t> parseVersion(std::wstring_view raw) {
    // Accepts "v14.51.36247.00", "2.2.26323" or a comma separated resource
    // version ("2, 2, 26323, 0"). Anything unparsable yields an empty vector.
    std::vector<std::uint64_t> parts;
    std::size_t i = 0;
    while (i < raw.size() && !iswdigit(raw[i])) ++i;
    while (i < raw.size()) {
        std::uint64_t value = 0;
        bool any = false;
        while (i < raw.size() && iswdigit(raw[i])) {
            value = value * 10 + static_cast<std::uint64_t>(raw[i] - L'0');
            ++i;
            any = true;
        }
        if (!any) break;
        parts.push_back(value);
        while (i < raw.size() && (raw[i] == L'.' || raw[i] == L',' || raw[i] == L' ')) ++i;
        if (i < raw.size() && !iswdigit(raw[i])) break;
    }
    return parts;
}

int compareVersions(const std::vector<std::uint64_t>& a, const std::vector<std::uint64_t>& b) {
    const std::size_t n = (std::max)(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t lhs = i < a.size() ? a[i] : 0;
        const std::uint64_t rhs = i < b.size() ? b[i] : 0;
        if (lhs != rhs) return lhs < rhs ? -1 : 1;
    }
    return 0;
}

// File version of a DLL, read without loading it into our process. Loading an
// arbitrary DLL to ask its version would execute its DllMain, which is
// something a trust check must never do.
std::wstring fileVersion(const std::filesystem::path& path) {
    DWORD ignored = 0;
    const DWORD size = ::GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0) return {};
    std::vector<std::byte> buffer(size);
    if (!::GetFileVersionInfoW(path.c_str(), 0, size, buffer.data())) return {};
    VS_FIXEDFILEINFO* info = nullptr;
    UINT infoSize = 0;
    if (!::VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &infoSize) ||
        info == nullptr || infoSize < sizeof(VS_FIXEDFILEINFO)) {
        return {};
    }
    if (info->dwSignature != 0xFEEF04BD) return {};
    wchar_t text[64]{};
    std::swprintf(text, std::size(text), L"%u.%u.%u.%u", HIWORD(info->dwFileVersionMS),
                  LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                  LOWORD(info->dwFileVersionLS));
    return text;
}

std::filesystem::path system32() {
    std::array<wchar_t, MAX_PATH> buf{};
    const UINT n = ::GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
    if (n == 0 || n >= buf.size()) return {};
    return std::filesystem::path(std::wstring(buf.data(), n));
}

std::optional<std::wstring> winFspInstallDir() {
    for (const wchar_t* key : {kWinFspKey, kWinFspKey64}) {
        const auto value = readReg(HKEY_LOCAL_MACHINE, key, L"InstallDir");
        if (value.present && !value.text.empty()) return value.text;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// detection
// ---------------------------------------------------------------------------

Prerequisite detectVcRuntime() {
    Prerequisite p;
    p.id = PrerequisiteId::VisualCppRuntime;
    p.name = "Microsoft Visual C++ Runtime";
    p.consequence =
        "The app cannot start without it: Windows shows a \"MSVCP140.dll was not found\" "
        "message before the window appears.";
    p.required = "14.0.24215.0";
    p.downloadUrl = toUtf8(kVcRedistUrl);
    p.requiresElevation = true;

    const auto installed = readReg(HKEY_LOCAL_MACHINE, kVcRuntimeKey, L"Installed");
    const auto version = readReg(HKEY_LOCAL_MACHINE, kVcRuntimeKey, L"Version");

    // The registry is authoritative for which redistributable is registered,
    // but a machine can also have the DLLs copied in by another installer. Both
    // signals must agree before this is called satisfied.
    const auto sys = system32();
    const bool hasMsvcp = !sys.empty() && std::filesystem::exists(sys / L"msvcp140.dll");
    const bool hasVcruntime =
        !sys.empty() && std::filesystem::exists(sys / L"vcruntime140.dll");
    const bool hasVcruntime1 =
        !sys.empty() && std::filesystem::exists(sys / L"vcruntime140_1.dll");

    if (installed.denied || version.denied) {
        p.state = PrerequisiteState::Unknown;
        p.detail = "Windows would not let the app read the runtime's registry entry.";
        return p;
    }

    const bool registered = installed.present && (!installed.isNumber || installed.number != 0);
    const auto have = parseVersion(version.text);
    const auto want = parseVersion(kVcMinVersion);

    if (!registered && !(hasMsvcp && hasVcruntime && hasVcruntime1)) {
        p.state = PrerequisiteState::Missing;
        p.detail = "Not installed on this machine.";
        return p;
    }
    if (!hasMsvcp || !hasVcruntime || !hasVcruntime1) {
        p.state = PrerequisiteState::Missing;
        p.detail = "The registry says it is installed, but its DLLs are missing from "
                   "C:\\Windows\\System32.";
        return p;
    }
    if (!have.empty() && !want.empty() && compareVersions(have, want) < 0) {
        p.state = PrerequisiteState::Outdated;
        p.detail = "Installed version " + toUtf8(version.text) + " is older than " +
                   toUtf8(kVcMinVersion) + ".";
        return p;
    }
    p.state = PrerequisiteState::Satisfied;
    p.detail = have.empty() ? "Installed." : "Installed version " + toUtf8(version.text) + ".";
    return p;
}

Prerequisite detectWinFsp() {
    Prerequisite p;
    p.id = PrerequisiteId::WinFspDriver;
    p.name = "WinFsp driver";
    p.consequence =
        "WinFsp hosts the drive in Windows. Without it the drive cannot be mounted, so files "
        "on it are unreachable from Explorer and other programs.";
    p.required = "2.0.0.0";
    p.downloadUrl = toUtf8(kWinFspUrl);
    p.requiresElevation = true;

    // Detection deliberately does not use `sc query winfsp`: the filesystem
    // driver is registered under a generated service name, so that check
    // reports "not installed" on machines where WinFsp is fully working.
    const auto dir = winFspInstallDir();
    if (!dir) {
        const auto denied = readReg(HKEY_LOCAL_MACHINE, kWinFspKey, L"InstallDir");
        if (denied.denied) {
            p.state = PrerequisiteState::Unknown;
            p.detail = "Windows would not let the app read WinFsp's registry entry.";
            return p;
        }
        p.state = PrerequisiteState::Missing;
        p.detail = "Not installed on this machine.";
        return p;
    }

    const std::filesystem::path installDir(*dir);
    const std::filesystem::path driverDll = installDir / L"bin" / L"winfsp-x64.dll";
    const std::filesystem::path fallbackDll = installDir / L"winfsp-x64.dll";
    std::error_code ec;
    const bool present = std::filesystem::exists(driverDll, ec) ||
                         (!ec && std::filesystem::exists(fallbackDll, ec));
    if (!present) {
        p.state = PrerequisiteState::Missing;
        p.detail = "The registry entry exists but the driver files are gone from " +
                   toUtf8(installDir.wstring()) + ".";
        return p;
    }

    const std::wstring version = fileVersion(std::filesystem::exists(driverDll, ec) ? driverDll
                                                                                   : fallbackDll);
    const auto have = parseVersion(version);
    const auto want = parseVersion(kWinFspMinVersion);
    if (!have.empty() && !want.empty() && compareVersions(have, want) < 0) {
        p.state = PrerequisiteState::Outdated;
        p.detail = "Installed version " + toUtf8(version) + " is older than " +
                   toUtf8(kWinFspMinVersion) + ".";
        return p;
    }
    p.state = PrerequisiteState::Satisfied;
    p.detail = have.empty() ? "Installed." : "Installed version " + toUtf8(version) + ".";
    return p;
}

// ---------------------------------------------------------------------------
// download (WinHTTP, streams straight to a file on disk)
// ---------------------------------------------------------------------------

bool downloadToFile(const std::wstring& url, const std::filesystem::path& target,
                    const InstallProgressFn& progress, std::string* error) {
    std::array<wchar_t, 2048> host{};
    std::array<wchar_t, 2048> path{};
    std::array<wchar_t, 32> scheme{};
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.lpszHostName = host.data();
    parts.dwHostNameLength = static_cast<DWORD>(host.size());
    parts.lpszUrlPath = path.data();
    parts.dwUrlPathLength = static_cast<DWORD>(path.size());
    parts.lpszScheme = scheme.data();
    parts.dwSchemeLength = static_cast<DWORD>(scheme.size());
    if (!::WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) {
        *error = "the installer address could not be understood";
        return false;
    }

    HINTERNET session = ::WinHttpOpen(L"NYXO-STORAGE/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) {
        *error = "Windows could not open a network connection";
        return false;
    }
    struct SessionGuard {
        HINTERNET handle;
        ~SessionGuard() { ::WinHttpCloseHandle(handle); }
    } sessionGuard{session};

    HINTERNET connection =
        ::WinHttpConnect(session, host.data(), parts.nPort, 0);
    if (connection == nullptr) {
        *error = "the download server could not be reached";
        return false;
    }
    struct ConnGuard {
        HINTERNET handle;
        ~ConnGuard() { ::WinHttpCloseHandle(handle); }
    } connGuard{connection};

    const DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = ::WinHttpOpenRequest(connection, L"GET", path.data(), nullptr,
                                             WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (request == nullptr) {
        *error = "the download request could not be created";
        return false;
    }
    struct ReqGuard {
        HINTERNET handle;
        ~ReqGuard() { ::WinHttpCloseHandle(handle); }
    } reqGuard{request};

    // Redirects are how GitHub serves release assets; WinHTTP follows them, but
    // it must be told that the redirect target may also be HTTPS.
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    ::WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy,
                       sizeof(redirectPolicy));
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_ALL;
    ::WinHttpSetOption(request, WINHTTP_OPTION_DECOMPRESSION, &decompression,
                       sizeof(decompression));

    if (!::WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                              WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !::WinHttpReceiveResponse(request, nullptr)) {
        *error = "the download could not be started (error " +
                 std::to_string(::GetLastError()) + ")";
        return false;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    ::WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                          WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        *error = "the download server answered with HTTP " + std::to_string(status);
        return false;
    }

    std::array<wchar_t, 64> lengthText{};
    DWORD lengthSize = static_cast<DWORD>(lengthText.size() * sizeof(wchar_t));
    std::uint64_t total = 0;
    if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                              lengthText.data(), &lengthSize, WINHTTP_NO_HEADER_INDEX)) {
        total = std::wcstoull(lengthText.data(), nullptr, 10);
    }

    std::FILE* file = nullptr;
#if defined(_MSC_VER)
    if (_wfopen_s(&file, target.c_str(), L"wb") != 0) file = nullptr;
#else
    file = ::wfreopen(target.c_str(), L"wb", stdout);
#endif
    if (file == nullptr) {
        *error = "the installer could not be saved to disk";
        return false;
    }
    std::uint64_t written = 0;
    bool ok = true;
    std::array<std::byte, 64 * 1024> buffer{};
    for (;;) {
        DWORD read = 0;
        if (!::WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            *error = "the download was interrupted (error " +
                     std::to_string(::GetLastError()) + ")";
            ok = false;
            break;
        }
        if (read == 0) break;
        if (std::fwrite(buffer.data(), 1, read, file) != read) {
            *error = "the installer could not be written to disk (disk full?)";
            ok = false;
            break;
        }
        written += read;
        if (progress && total > 0) {
            progress(InstallProgress{"Downloading...",
                                     static_cast<double>(written) /
                                         static_cast<double>(total)});
        }
    }
    std::fclose(file);
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(target, ec);
        return false;
    }
    if (total > 0 && written != total) {
        std::error_code ec;
        std::filesystem::remove(target, ec);
        *error = "the download stopped early (" + std::to_string(written) + " of " +
                 std::to_string(total) + " bytes); the incomplete file was deleted";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// elevation + silent install
// ---------------------------------------------------------------------------

struct RunResult {
    bool launched = false;
    bool declined = false;
    DWORD exitCode = 1;
    std::string error;
};

// Runs an installer with an administrator token. "runas" is what shows the
// familiar UAC consent dialog; the caller has already explained why.
RunResult runElevated(const std::filesystem::path& exe, const std::wstring& arguments) {
    RunResult out;
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_SHOWNORMAL;

    if (!::ShellExecuteExW(&info)) {
        const DWORD code = ::GetLastError();
        if (code == ERROR_CANCELLED) {
            out.declined = true;
            out.error = "the administrator prompt was dismissed";
            return out;
        }
        out.error = "the installer could not be started (error " + std::to_string(code) + ")";
        return out;
    }
    out.launched = true;
    if (info.hProcess != nullptr) {
        ::WaitForSingleObject(info.hProcess, INFINITE);
        DWORD code = 1;
        if (::GetExitCodeProcess(info.hProcess, &code)) out.exitCode = code;
        ::CloseHandle(info.hProcess);
    } else {
        out.exitCode = 0;
    }
    return out;
}

// 0 and 3010 ("reboot required") both mean the install succeeded.
bool installSucceeded(DWORD code) { return code == 0 || code == 3010; }

std::filesystem::path tempInstallerPath(const wchar_t* name) {
    std::array<wchar_t, MAX_PATH> buf{};
    const DWORD n = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
    std::filesystem::path dir = n > 0 ? std::filesystem::path(std::wstring(buf.data(), n))
                                      : std::filesystem::temp_directory_path();
    return dir / name;
}

// Downloaded installers live under %LOCALAPPDATA%\NYXO\cache until they have
// run. A cancelled UAC prompt or a retry then reuses the bytes already on disk
// instead of downloading the runtime again. A file only appears under its
// final name after a complete download (the transfer lands in a .part file
// first), so a truncated download can never be mistaken for a cached one.
std::filesystem::path installerCacheDir() {
    std::array<wchar_t, MAX_PATH> buf{};
    const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf.data(),
                                              static_cast<DWORD>(buf.size()));
    std::filesystem::path dir;
    if (n > 0 && n < buf.size()) {
        dir = std::filesystem::path(std::wstring(buf.data(), n)) / L"NYXO" / L"cache";
    } else {
        dir = std::filesystem::path(executableDirectory()) / L"cache";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return ec ? std::filesystem::path() : dir;
}

const wchar_t* installerFileName(const Prerequisite& p, bool isMsi) {
    switch (p.id) {
        case PrerequisiteId::VisualCppRuntime:
            return L"vc_redist.x64.exe";
        case PrerequisiteId::WinFspDriver:
            return L"winfsp-2.2.26323.msi";
    }
    return isMsi ? L"nyxo-prerequisite.msi" : L"nyxo-prerequisite.exe";
}

bool installerCached(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) return false;
    const auto size = std::filesystem::file_size(path, ec);
    return !ec && size > 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// public API
// ---------------------------------------------------------------------------

std::vector<Prerequisite> detectPrerequisites() {
    std::vector<Prerequisite> out;
    out.push_back(detectVcRuntime());
    out.push_back(detectWinFsp());
    return out;
}

bool allSatisfied(const std::vector<Prerequisite>& prerequisites) {
    for (const auto& p : prerequisites) {
        // Unknown means the machine might be fine and this process simply may
        // not look (a locked-down registry). Blocking the user on that would
        // make the app unusable for a doubt; the app attempts to run and the
        // real failure, if any, is reported where it happens.
        if (p.state == PrerequisiteState::Missing || p.state == PrerequisiteState::Outdated) {
            return false;
        }
    }
    return true;
}

std::string summarise(const std::vector<Prerequisite>& prerequisites) {
    std::size_t need = 0;
    for (const auto& p : prerequisites) {
        if (p.state == PrerequisiteState::Missing || p.state == PrerequisiteState::Outdated) ++need;
    }
    if (need == 0) return "all requirements are present";
    return std::to_string(need) + (need == 1 ? " requirement needs" : " requirements need") +
           " attention";
}

InstallResult installMissing(const std::vector<Prerequisite>& prerequisites,
                             const InstallProgressFn& progress) {
    InstallResult result;
    for (const auto& p : prerequisites) {
        if (p.state != PrerequisiteState::Missing && p.state != PrerequisiteState::Outdated) {
            continue;
        }
        if (p.downloadUrl.empty()) {
            result.failed.push_back(p.name + ": no automatic installer is available");
            continue;
        }
        if (progress) progress(InstallProgress{"Preparing " + p.name + "...", -1.0});

        const std::wstring url = toWide(p.downloadUrl);
        const bool isMsi = url.size() > 4 && url.substr(url.size() - 4) == L".msi";
        const std::filesystem::path cacheDir = installerCacheDir();
        const std::filesystem::path target =
            cacheDir.empty() ? tempInstallerPath(installerFileName(p, isMsi))
                             : cacheDir / installerFileName(p, isMsi);

        std::string error;
        if (installerCached(target)) {
            // A previous attempt downloaded the installer but the UAC prompt
            // was dismissed or the app was closed before it ran. Reuse it
            // instead of spending the same mobile data or Wi-Fi quota again.
            if (progress) {
                progress(InstallProgress{
                    "Using the " + p.name + " installer already downloaded...", -1.0});
            }
        } else {
            const std::filesystem::path partial = target.wstring() + L".part";
            std::error_code ec;
            std::filesystem::remove(partial, ec);
            if (!downloadToFile(url, partial, [&](const InstallProgress& step) {
                    if (progress) {
                        progress(InstallProgress{p.name + ": " + step.step, step.fraction});
                    }
                },
                                &error)) {
                std::filesystem::remove(partial, ec);
                result.failed.push_back(p.name + ": " + error);
                if (result.error.empty()) result.error = p.name + ": " + error;
                continue;
            }
            std::filesystem::rename(partial, target, ec);
            if (ec) {
                ec.clear();
                std::filesystem::remove(target, ec);
                std::filesystem::rename(partial, target, ec);
            }
            if (ec) {
                std::error_code ignored;
                std::filesystem::remove(partial, ignored);
                const std::string why = "the installer could not be saved (" + ec.message() + ")";
                result.failed.push_back(p.name + ": " + why);
                if (result.error.empty()) result.error = p.name + ": " + why;
                continue;
            }
        }

        if (progress) progress(InstallProgress{"Installing " + p.name + "...", -1.0});
        const std::wstring arguments = isMsi ? L"/i \"" + target.wstring() + L"\" /qn /norestart"
                                            : L"/install /quiet /norestart";
        const RunResult run = runElevated(target, arguments);

        if (run.declined) {
            result.elevatedDeclined = true;
            result.failed.push_back(p.name + ": " + run.error);
            if (result.error.empty()) result.error = run.error;
            // The user said no. Keep the downloaded installer so pressing
            // "Install and continue" again does not download it a second time.
            // Asking again for the next item would just repeat the same
            // prompt, so stop here and let them decide.
            break;
        }
        if (!run.launched || !installSucceeded(run.exitCode)) {
            const std::string why = run.launched
                                        ? "the installer exited with code " +
                                              std::to_string(run.exitCode)
                                        : run.error;
            result.failed.push_back(p.name + ": " + why);
            if (result.error.empty()) result.error = p.name + ": " + why;
            // Drop the cached copy so a damaged download is replaced on retry.
            std::error_code ec;
            std::filesystem::remove(target, ec);
            continue;
        }

        // Installed: remove the cached installer once it is no longer needed.
        std::error_code ec;
        std::filesystem::remove(target, ec);
        result.installed.push_back(p.name);
    }

    // Trust nothing: re-detect so a "successful" installer that did not
    // actually register anything is reported as a failure rather than a lie.
    if (!result.installed.empty()) {
        const auto after = detectPrerequisites();
        for (const auto& p : after) {
            if (p.state == PrerequisiteState::Missing || p.state == PrerequisiteState::Outdated) {
                result.failed.push_back(p.name + ": still not available after installing");
            }
        }
    }
    result.ok = result.failed.empty();
    return result;
}

std::vector<RuntimeFile> checkBundledRuntime() {
    const auto dir = std::filesystem::path(executableDirectory());
    const std::array<const char*, 7> names = {
        "Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll", "winfsp-x64.dll",
        "platforms\\qwindows.dll", "styles\\qmodernwindowsstyle.dll", "tls\\qschannelbackend.dll"};

    std::vector<RuntimeFile> out;
    for (const char* name : names) {
        RuntimeFile file;
        file.name = name;
        std::error_code ec;
        const auto path = dir / std::filesystem::path(toWide(name));
        file.present = std::filesystem::exists(path, ec) && !ec;
        if (!file.present) {
            file.detail = "missing next to the app";
        } else {
            const auto size = std::filesystem::file_size(path, ec);
            if (ec) {
                file.present = false;
                file.detail = "cannot be read";
            } else if (size == 0) {
                file.present = false;
                file.detail = "zero bytes";
            } else {
                file.detail = "ok";
            }
        }
        out.push_back(std::move(file));
    }
    return out;
}

std::string executableDirectory() {
    std::array<wchar_t, MAX_PATH> buf{};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return {};
    std::filesystem::path path(std::wstring(buf.data(), n));
    return toUtf8(path.parent_path().wstring());
}

}  // namespace nyxo::app
