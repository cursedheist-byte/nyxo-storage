#pragma once
#include <string>
#include <string_view>

namespace nyxo {

// Returns the value of an environment variable, or an empty string when unset.
// Exists so credential lookup never relies on the deprecated getenv().
std::string envVar(std::string_view name);

}  // namespace nyxo
