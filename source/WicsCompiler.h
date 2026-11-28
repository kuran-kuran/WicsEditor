#pragma once

#include <string>
#include <string_view>

namespace wics {

// runtime contains the raw WICS 80B bytes for $1500 through $23FF.
std::string Compile80B(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime);

std::string Make80BObject(std::wstring_view tapeName, std::string_view runtime,
    std::string_view object);

}
