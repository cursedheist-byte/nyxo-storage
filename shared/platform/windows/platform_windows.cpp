// Windows implementation of the NYXO platform layer.
#include "nyxo/platform/platform.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdlib>
#include <format>
#include <thread>

namespace nyxo::platform {
namespace {

using WideFunction = FARPROC;

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        wide.data(), needed);
    return wide;
}

}  // namespace

LibraryHandle openLibrary(const char* name, std::string* error) {
    const std::wstring wide = widen(name == nullptr ? "" : name);
    HMODULE module = wide.empty() ? nullptr : LoadLibraryW(wide.c_str());
    if (module == nullptr && error != nullptr) {
        *error = std::format("{} could not be loaded (Win32 error {})",
                             name == nullptr ? "library" : name, GetLastError());
    }
    return static_cast<LibraryHandle>(module);
}

void* librarySymbol(LibraryHandle library, const char* symbol) {
    if (library == nullptr || symbol == nullptr) return nullptr;
    return reinterpret_cast<void*>(
        static_cast<WideFunction>(GetProcAddress(static_cast<HMODULE>(library), symbol)));
}

void closeLibrary(LibraryHandle library) {
    if (library != nullptr) FreeLibrary(static_cast<HMODULE>(library));
}

std::string lastLibraryError() {
    return std::format("Win32 error {}", GetLastError());
}

std::string environmentVariable(std::string_view name) {
    const std::string key(name);
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, key.c_str()) != 0 || value == nullptr) return {};
    std::string out(value, value + (length > 0 ? length - 1 : 0));
    std::free(value);
    return out;
}

unsigned hardwareThreads() {
    const unsigned count = std::thread::hardware_concurrency();
    return count == 0 ? 1u : count;
}

void sleepMilliseconds(std::uint64_t milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

}  // namespace nyxo::platform
