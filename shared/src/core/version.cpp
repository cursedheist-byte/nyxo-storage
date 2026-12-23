#include "nyxo/version.h"
#include <format>
#include <string>

namespace nyxo {

std::string_view versionString() {
    static std::string s = std::format("{}.{}.{}", kVersion.major, kVersion.minor, kVersion.patch);
    return s;
}

}  // namespace nyxo
