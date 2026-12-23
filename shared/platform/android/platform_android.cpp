// Android implementation of the NYXO platform layer.
//
// Android has no LoadLibraryW; TDLib is shipped inside the APK as
// libtdjson.so and loaded with the NDK's dlopen. Environment variables are
// still readable through getenv (the app sets none, but the tools and tests do).
#include "nyxo/platform/platform.h"

#include <dlfcn.h>

#include <cstdlib>
#include <thread>

namespace nyxo::platform {

LibraryHandle openLibrary(const char* name, std::string* error) {
    if (name == nullptr) {
        if (error != nullptr) *error = "no library name given";
        return nullptr;
    }
    // RTLD_NOW resolves every symbol up front so a missing dependency fails
    // here, where the message is useful, rather than on first use.
    void* handle = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr && error != nullptr) {
        const char* detail = dlerror();
        *error = std::string(name) + " could not be loaded: " +
                 (detail != nullptr ? detail : "unknown dlopen failure");
    }
    return handle;
}

void* librarySymbol(LibraryHandle library, const char* symbol) {
    if (library == nullptr || symbol == nullptr) return nullptr;
    return dlsym(library, symbol);
}

void closeLibrary(LibraryHandle library) {
    if (library != nullptr) dlclose(library);
}

std::string lastLibraryError() {
    const char* detail = dlerror();
    return detail != nullptr ? detail : "no dynamic-loader error recorded";
}

std::string environmentVariable(std::string_view name) {
    const std::string key(name);
    const char* value = std::getenv(key.c_str());
    return value != nullptr ? std::string(value) : std::string();
}

unsigned hardwareThreads() {
    const unsigned count = std::thread::hardware_concurrency();
    return count == 0 ? 1u : count;
}

void sleepMilliseconds(std::uint64_t milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

}  // namespace nyxo::platform
