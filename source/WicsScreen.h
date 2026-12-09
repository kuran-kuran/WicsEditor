#pragma once

#include <windows.h>
#include <string_view>
#include <array>
#include <cstdint>
#include "WicsMachine.h"

std::array<uint8_t, 2048> ReadWicsCharacterFont();

void OpenWicsScreen(HWND owner, std::wstring_view source, std::string_view data = {},
    wics::Machine machine = wics::Machine::Mz80B);
