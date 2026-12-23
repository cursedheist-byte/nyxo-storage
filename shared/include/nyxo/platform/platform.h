#pragma once
// Platform abstraction for the few OS services the NYXO core needs.
//
// The storage engine, metadata store, chunker, TDLib client and the transfer
// logic are identical on Windows and Android; only these handful of operations
// differ. Each platform provides one implementation of this header
// (shared/platform/windows/ and shared/platform/android/), so the core sources
// are compiled unchanged on both platforms.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace nyxo::platform {

// ---- dynamic libraries ----------------------------------------------------
//
// TDLib ships as a bare shared object with no import library, so it is always
// loaded at run time. Windows uses LoadLibraryW/GetProcAddress, Android uses
// dlopen/dlsym. The handle is opaque to the caller.
using LibraryHandle = void*;

// Opens a shared library by file name (e.g. "tdjson.dll", "libtdjson.so") or
// by absolute path. Returns nullptr and fills *error with a platform message
// when the library is missing or cannot be loaded.
LibraryHandle openLibrary(const char* name, std::string* error);

// Resolves one exported symbol. Returns nullptr when the symbol is absent.
void* librarySymbol(LibraryHandle library, const char* symbol);

// Closes a library previously returned by openLibrary. Safe on nullptr.
void closeLibrary(LibraryHandle library);

// Human-readable description of the last dynamic-loader failure, used to make
// a missing TDLib build diagnosable instead of just "unavailable".
std::string lastLibraryError();

// ---- environment ----------------------------------------------------------

// Reads an environment variable. Returns an empty string when unset.
std::string environmentVariable(std::string_view name);

// ---- misc -----------------------------------------------------------------

// Number of hardware threads that can run at once, at least 1.
unsigned hardwareThreads();

// Puts the calling thread to sleep for at least `milliseconds`.
void sleepMilliseconds(std::uint64_t milliseconds);

}  // namespace nyxo::platform
