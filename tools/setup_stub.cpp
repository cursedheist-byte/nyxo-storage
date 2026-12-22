// ---------------------------------------------------------------------------
// setup_stub.cpp -- the whole of NYXO-STORAGE-Setup.exe.
//
// The installer is this program plus an appended payload container, built by
// scripts/make_payload.py. It was previously an IExpress package, which always
// launched one extra empty command after the payload and produced
//   Error creating process <>.  Reason: The parameter is incorrect.
// on every install even when the install had worked; no SED setting removed it.
//
// Behaviour, deliberately minimal so a non-technical user cannot get stuck:
//
//   1. kill a running nyxo.exe (an upgrader must be able to replace it),
//   2. unpack the payload into %LOCALAPPDATA%\NYXO\app,
//   3. create/refresh the desktop shortcut,
//   4. start the app,
//   5. exit 0 silently.
//
// No prompts, no licence page, no completion box, no elevation, no registry
// writes, no services. The app's own first-run check installs the system-wide
// prerequisites (VC++ runtime, WinFsp) with a proper UAC prompt when needed.
// ---------------------------------------------------------------------------
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <compressapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr char kMagic[8] = {'N', 'Y', 'X', 'O', 'P', 'K', 'G', '1'};
constexpr char kTrailer[8] = {'N', 'Y', 'X', 'O', 'T', 'L', 'R', '1'};

// Everything the stub may report goes to %LOCALAPPDATA%\NYXO\setup.log as well
// as a message box, because a setup that fails silently is worse than one that
// explains itself.
std::wstring g_logPath;

void logLine(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);

    if (!g_logPath.empty()) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, g_logPath.c_str(), L"a, ccs=UTF-8") == 0 && f) {
            fwprintf(f, L"%ls\n", buf);
            fclose(f);
        }
    }
}

std::wstring exeDir() {
    wchar_t path[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    std::wstring s(path);
    const size_t cut = s.find_last_of(L"\\/");
    return cut == std::wstring::npos ? s : s.substr(0, cut);
}

std::wstring localAppData() {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) &&
        raw) {
        out = raw;
    }
    if (raw) CoTaskMemFree(raw);
    return out;
}

void fail(const wchar_t* message) {
    logLine(L"FATAL: %ls", message);
    MessageBoxW(nullptr, message, L"NYXO STORAGE Setup", MB_ICONERROR | MB_OK);
}

// ---- payload access -------------------------------------------------------

struct Entry {
    std::string name;
    unsigned long long rawSize = 0;
    unsigned long long compSize = 0;
    size_t blobOffset = 0;
};

bool loadPayload(std::vector<char>& image) {
    const std::wstring exe = exeDir();
    const std::wstring self = exe + L"\\";
    (void)self;

    wchar_t path[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) {
        logLine(L"cannot open own executable");
        return false;
    }
    _fseeki64(f, 0, SEEK_END);
    const long long total = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);

    constexpr long long kTail = 16;  // trailer magic + length
    if (total <= kTail) {
        fclose(f);
        logLine(L"executable too small to hold a payload");
        return false;
    }
    std::vector<char> tail(static_cast<size_t>(kTail));
    _fseeki64(f, total - kTail, SEEK_SET);
    if (fread(tail.data(), 1, tail.size(), f) != tail.size() ||
        memcmp(tail.data(), kTrailer, sizeof(kTrailer)) != 0) {
        fclose(f);
        logLine(L"payload trailer missing -- this file is not a NYXO setup");
        return false;
    }
    unsigned long long length = 0;
    memcpy(&length, tail.data() + sizeof(kTrailer), sizeof(length));
    if (length == 0 || length > static_cast<unsigned long long>(total - kTail)) {
        fclose(f);
        logLine(L"payload length is invalid");
        return false;
    }
    image.resize(static_cast<size_t>(length));
    _fseeki64(f, total - kTail - static_cast<long long>(length), SEEK_SET);
    const bool ok = fread(image.data(), 1, image.size(), f) == image.size();
    fclose(f);
    if (!ok) logLine(L"payload truncated");
    return ok;
}

bool parsePayload(const std::vector<char>& image, std::vector<Entry>& entries) {
    if (image.size() < sizeof(kMagic) + 4 ||
        memcmp(image.data(), kMagic, sizeof(kMagic)) != 0) {
        return false;
    }
    size_t at = sizeof(kMagic);
    unsigned int count = 0;
    memcpy(&count, image.data() + at, 4);
    at += 4;
    if (count == 0 || count > 10000) return false;

    entries.clear();
    entries.reserve(count);
    for (unsigned int i = 0; i < count; ++i) {
        if (at + 20 > image.size()) return false;
        unsigned int nameLen = 0;
        unsigned long long raw = 0, comp = 0;
        memcpy(&nameLen, image.data() + at, 4);
        memcpy(&raw, image.data() + at + 4, 8);
        memcpy(&comp, image.data() + at + 12, 8);
        at += 20;
        if (nameLen == 0 || nameLen > 4096 || at + nameLen > image.size()) {
            return false;
        }
        Entry e;
        e.name.assign(image.data() + at, nameLen);
        e.rawSize = raw;
        e.compSize = comp;
        at += nameLen;
        entries.push_back(e);
    }
    size_t blobAt = at;
    for (Entry& e : entries) {
        e.blobOffset = blobAt;
        if (blobAt + e.compSize > image.size()) return false;
        blobAt += static_cast<size_t>(e.compSize);
    }
    return true;
}

bool decompressOne(const char* src, size_t compSize, size_t rawSize,
                   std::vector<char>& out) {
    DECOMPRESSOR_HANDLE h = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &h)) return false;
    out.resize(rawSize);
    SIZE_T produced = 0;
    const BOOL ok = Decompress(h, src, compSize, out.data(), rawSize, &produced);
    CloseDecompressor(h);
    if (!ok || produced != rawSize) return false;
    return true;
}

bool ensureParentDirs(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return true;
    const std::wstring dir = filePath.substr(0, slash);
    if (dir.empty()) return true;
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                         static_cast<int>(utf8.size()),
                                         nullptr, 0);
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()),
                        &out[0], need);
    return out;
}

bool writeFileAtomic(const std::wstring& path, const std::vector<char>& data) {
    if (!ensureParentDirs(path)) {
        logLine(L"cannot create folder for %ls", path.c_str());
        return false;
    }
    // A file still memory-mapped by a running copy of the app cannot be
    // replaced; that is why a running nyxo.exe is killed before unpacking.
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) {
        logLine(L"cannot write %ls", path.c_str());
        return false;
    }
    const bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

void killRunningApp() {
    // Replace-in-place fails while the old copy is memory-mapped, and an
    // "upgrade" that leaves the old binary behind is worse than a restart.
    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    std::wstring target = exeDir();
    const size_t cut = target.find_last_of(L"\\/");
    if (cut != std::wstring::npos) target = target.substr(0, cut);
    // The payload lives in the setup's own (temporary) folder, so the install
    // location is the fixed per-user one, not the folder of self.
    (void)self;

    // Taskkill would need a child process; terminate by name through the
    // toolhelp snapshot instead.
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"nyxo.exe") == 0) {
                HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (p) {
                    TerminateProcess(p, 0);
                    CloseHandle(p);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

bool makeShortcut(const std::wstring& targetDir, const std::wstring& exePath) {
    PWSTR desktopRaw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktopRaw)) ||
        !desktopRaw) {
        logLine(L"cannot resolve the Desktop folder");
        return false;
    }
    std::wstring desktop = desktopRaw;
    CoTaskMemFree(desktopRaw);

    const std::wstring linkPath = desktop + L"\\NYXO STORAGE.lnk";

    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IShellLinkW, reinterpret_cast<void**>(&link)))) {
        logLine(L"cannot create the shell link object");
        return false;
    }
    link->SetPath(exePath.c_str());
    link->SetWorkingDirectory(targetDir.c_str());
    link->SetIconLocation(exePath.c_str(), 0);
    link->SetDescription(L"NYXO STORAGE");

    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile,
                                       reinterpret_cast<void**>(&file)))) {
        ok = SUCCEEDED(file->Save(linkPath.c_str(), TRUE));
        file->Release();
    }
    link->Release();
    if (!ok) logLine(L"cannot write the shortcut");
    return ok;
}

int runSetup() {
    const std::wstring root = localAppData();
    if (root.empty()) {
        fail(L"Windows did not report a per-user application folder, so NYXO "
             L"STORAGE cannot be installed.");
        return 1;
    }
    const std::wstring nyxoDir = root + L"\\NYXO";
    CreateDirectoryW(nyxoDir.c_str(), nullptr);
    g_logPath = nyxoDir + L"\\setup.log";

    logLine(L"--- NYXO STORAGE setup ---");

    std::vector<char> image;
    if (!loadPayload(image)) {
        fail(L"This file is not a complete NYXO STORAGE setup. Download it "
             L"again from the releases page.");
        return 1;
    }
    std::vector<Entry> entries;
    if (!parsePayload(image, entries)) {
        fail(L"The setup's file list is damaged. Download it again from the "
             L"releases page.");
        return 1;
    }

    const std::wstring target = nyxoDir + L"\\app";
    CreateDirectoryW(target.c_str(), nullptr);

    killRunningApp();

    size_t written = 0;
    for (const Entry& e : entries) {
        std::vector<char> raw;
        if (!decompressOne(image.data() + e.blobOffset,
                           static_cast<size_t>(e.compSize),
                           static_cast<size_t>(e.rawSize), raw)) {
            logLine(L"cannot decompress %hs", e.name.c_str());
            fail(L"The setup could not unpack its files. The download may be "
                 L"incomplete -- download it again.");
            return 1;
        }
        const std::wstring dest = target + L"\\" + widen(e.name);
        if (!writeFileAtomic(dest, raw)) {
            fail(L"The setup could not write its files into "
                 L"%LOCALAPPDATA%\\NYXO\\app. Check free disk space and that "
                 L"the folder is writable, then run the setup again.");
            return 1;
        }
        ++written;
    }
    logLine(L"unpacked %zu files into %ls", written, target.c_str());

    const std::wstring exePath = target + L"\\nyxo.exe";
    if (GetFileAttributesW(exePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fail(L"The setup did not produce nyxo.exe. Download the setup again.");
        return 1;
    }

    if (!makeShortcut(target, exePath)) {
        // Not fatal: the app itself can be started from the folder, and the
        // shortcut is only a convenience.
        logLine(L"shortcut creation failed; continuing");
    }

    // Start the app detached: the setup must not keep the user's taskbar
    // waiting on a process that never exits.
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exePath + L"\"";
    std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
    cmdline.push_back(L'\0');
    if (!CreateProcessW(exePath.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                        0, nullptr, target.c_str(), &si, &pi)) {
        logLine(L"cannot start nyxo.exe: %lu", GetLastError());
        fail(L"NYXO STORAGE was installed, but it could not be started. Open "
             L"%LOCALAPPDATA%\\NYXO\\app and run nyxo.exe.");
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    logLine(L"done");
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDPIAware();
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const int rc = runSetup();
    if (SUCCEEDED(hr)) CoUninitialize();
    return rc;
}
