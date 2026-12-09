#pragma once

namespace wics {

enum class Machine { Mz80B, Mz2000 };

constexpr const wchar_t* MachineName(Machine machine) {
    return machine == Machine::Mz2000 ? L"MZ-2000 / TS-2000" : L"MZ-80B / TS-1000";
}

constexpr unsigned SourceAddress(Machine machine) {
    return machine == Machine::Mz2000 ? 0x4800 : 0x4400;
}

}
