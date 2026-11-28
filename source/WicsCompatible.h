#pragma once

#include <string>
#include <string_view>

namespace wics {

std::string CompileCompatible80B(std::wstring_view source, std::string_view runtime,
    std::string_view importedMzt = {});

}
