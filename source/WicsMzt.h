#pragma once

#include <string>
#include <string_view>

namespace wics {

// Decodes one MZ-80B WICS source image into the original LIST format.
std::wstring DecodeMztSource(std::string_view image);

// Encodes numbered WICS text as a single MZ-80B source tape image.
std::string EncodeMztSource(std::wstring_view text, std::wstring_view tapeName);

std::wstring ToEditorCharacters(std::wstring_view text);
std::wstring FromEditorCharacters(std::wstring_view text);

}
