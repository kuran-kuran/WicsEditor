#pragma once

#include <windows.h>
#include <string_view>

void OpenWicsScreen(HWND owner, std::wstring_view source, std::string_view data = {});
