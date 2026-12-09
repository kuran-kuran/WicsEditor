#pragma once

#include <string>
#include <string_view>
#include "WicsMachine.h"

namespace wics {

std::string CompileCompatible80B(std::wstring_view source, std::string_view runtime,
    std::string_view importedMzt = {}, unsigned passes = 2);

std::string CompileCompatible2000(std::wstring_view source, std::string_view runtime,
    std::string_view importedMzt = {}, unsigned passes = 2);

}
