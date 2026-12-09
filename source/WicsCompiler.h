#pragma once

#include <string>
#include <string_view>
#include "WicsMachine.h"

namespace wics {

// Legacy reference path using original WICS bytes; the editor TS menu uses CompileTsHosted.
// runtime contains the raw WICS 80B bytes for $1500 through $23FF.
std::string Compile80B(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime);

// runtime contains Color WICS bytes for $1500 through $26FF.
std::string Compile2000(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime);

// Newly implemented library running on an already resident TS monitor.
// Generated MZT contains no original WICS runtime; load/entry are $1500.
std::string CompileTsHosted(std::wstring_view source, std::wstring_view tapeName, Machine machine);

// Independent, newly implemented Z80 library. No original runtime parameter.
std::string CompileStandalone(std::wstring_view source, std::wstring_view tapeName, Machine machine);

std::string Make80BObject(std::wstring_view tapeName, std::string_view runtime,
    std::string_view object);

}
