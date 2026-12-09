#pragma once

#include <string>
#include <string_view>
#include "WicsMachine.h"

namespace wics {

// Decodes one MZ-80B WICS source image into the original LIST format.
std::wstring DecodeMztSource(std::string_view image, Machine machine = Machine::Mz80B);

// Encodes numbered WICS text as a single MZ-80B source tape image.
std::string EncodeMztSource(std::wstring_view text, std::wstring_view tapeName,
    Machine machine = Machine::Mz80B);

std::wstring ToEditorCharacters(std::wstring_view text);
std::wstring FromEditorCharacters(std::wstring_view text);
std::wstring RenumberSource(std::wstring_view text, unsigned start, unsigned step,
    Machine machine = Machine::Mz80B);

}
