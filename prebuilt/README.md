# Prebuilt binaries

These are build inputs produced outside this repository because building them
from source takes over an hour and needs a host-native code-generation pass:

| Path | Contents | Produced by |
| --- | --- | --- |
| `tdlib/<abi>/libtdjson.so` | TDLib's JSON API, shared library | `android/tdlib/build-tdlib.sh` |
| `openssl/<abi>/libcrypto.a`, `libssl.a`, `include/` | OpenSSL 3 for Android | KDAB `android_openssl` prebuilts |

`android/app/src/main/cpp/CMakeLists.txt` fails with an explicit message when a
file for the target ABI is missing, rather than failing at run time with a
"could not load library" error the user cannot act on.

The native libraries are **not** committed: `.gitignore` excludes binary
artifacts and the release APK is attached to a GitHub release instead. Run the
script in `android/tdlib/` to reproduce them.
