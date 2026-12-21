#include "nyxo/env.h"

#include <cstdlib>

namespace nyxo {

std::string envVar(std::string_view name) {
    const std::string key(name);
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, key.c_str()) != 0 || value == nullptr) return {};
    std::string out(value, value + (length > 0 ? length - 1 : 0));
    std::free(value);
    return out;
}

}  // namespace nyxo
