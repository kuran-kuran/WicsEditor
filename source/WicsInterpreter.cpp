#define CHIPS_IMPL
#include "WicsZ80.h"
#undef CHIPS_IMPL
#include "WicsInterpreter.h"
#include "WicsMzt.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace wics {
namespace {

constexpr int T(int code) { return 0x100 + code; }
uint8_t Byte(std::string_view bytes, size_t i) { return static_cast<uint8_t>(bytes[i]); }
bool Digit(int ch) { return ch >= '0' && ch <= '9'; }
bool Letter(int ch) { return ch >= 'A' && ch <= 'Z'; }
int Signed(uint16_t n) { return n < 0x8000 ? n : static_cast<int>(n) - 65536; }
struct WaitForKey {};

int Precedence(int op) {
    if (op >= T(0x80) && op <= T(0x87)) return 1;
    if (op >= T(0x88) && op <= T(0x8A)) return 2;
    if (op >= T(0x8B) && op <= T(0x8E)) return 3;
    return 0;
}

}

Interpreter::Interpreter(std::wstring_view source, Machine target) : machine(target) {
    z80_init(&nativeCpu);
    nativeCpu.iy = machine == Machine::Mz80B ? 0x23FE : 0x26FE;
    for (auto& plane : graphics) plane.resize(16384 * 8);
    if (machine == Machine::Mz2000) {
        columns = 80;
        textMemory.fill(0);
        ports[0xE8] = 0x60;
        ports[0xF5] = 7;
        ports[0xF7] = 1;
        memory[0x4E] = 7;
    }
    const auto tokens = EncodeMztSource(source, L"WICS", machine);
    std::fill_n(memory.begin() + TextAddress, Columns * Rows, uint8_t{32});
    for (size_t offset = 128; offset + 1 < tokens.size();) {
        const unsigned number = (Byte(tokens, offset) << 8) | Byte(tokens, offset + 1);
        const auto size = Byte(tokens, offset + 2) + 2;
        const auto text = std::string_view(tokens).substr(offset + 3, size - 4);
        if (!lines.emplace(number, program.size()).second ||
            (!program.empty() && number <= program.back().line)) {
            line = number;
            Error("line numbers must be in ascending order");
        }
        bool quoted = false;
        size_t start = 0;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '"') quoted = !quoted;
            if (quoted) continue;
            if (Byte(text, i) == 0x80 && i + 1 < text.size()) {
                const auto token = Byte(text, ++i);
                if (token == 0x3A || token == 0x4A) break;
            } else if (text[i] == ':') {
                program.push_back({number, std::string(text.substr(start, i - start))});
                start = i + 1;
            }
        }
        program.push_back({number, std::string(text.substr(start))});
        offset += size;
    }
    if (program.empty()) Error("no program lines");
}

void Interpreter::Error(const char* message) const {
    throw std::runtime_error("WICS " + std::to_string(line) + " - " + message);
}

void Interpreter::Step() {
    if (!running) return;
    if (nativeActive) { ContinueNative(); return; }
    if (waitingForKey && keys.empty()) return;
    waitingForKey = false;
    if (pc == program.size()) { running = false; return; }
    const auto current = pc++;
    line = program[current].line;
    body = program[current].text;
    position = 0;
    if (Peek() == -1) return;
    try { Execute(); }
    catch (const WaitForKey&) { waitingForKey = true; pc = current; return; }
    if (waiting) pc = current;
}

void Interpreter::Key(uint8_t character) {
    if (keys.size() < 64) keys.push_back(character);
}

void Interpreter::SetKeyHeld(uint8_t character, bool held) {
    if (!character || heldKeys[character] == held) return;  // Ignore OS repeat.
    heldKeys[character] = held;
    heldOrder.erase(std::remove(heldOrder.begin(), heldOrder.end(), character), heldOrder.end());
    if (held) heldOrder.push_back(character);
}

std::vector<Interpreter::Tone> Interpreter::TakeAudio() {
    return std::exchange(audio, {});
}

void Interpreter::LoadData(std::string_view image) {
    if (image.size() < 128 || Byte(image, 0) != 1) {
        throw std::invalid_argument("expected a binary MZT data block");
    }
    const unsigned size = Byte(image, 18) | (Byte(image, 19) << 8);
    const unsigned address = Byte(image, 20) | (Byte(image, 21) << 8);
    if (size == 0 || size > image.size() - 128 || size > memory.size() - address) {
        throw std::invalid_argument("MZT data block is incomplete or outside memory");
    }
    std::copy_n(image.begin() + 128, size, memory.begin() + address);
}

int Interpreter::Peek() {
    while (position < body.size() && (body[position] == ' ' || body[position] == '\t')) ++position;
    if (position == body.size()) return -1;
    const auto ch = Byte(body, position);
    return ch == 0x80 && position + 1 < body.size() ? T(Byte(body, position + 1)) : ch;
}

bool Interpreter::Take(int item) {
    if (Peek() != item) return false;
    position += item >= 0x100 ? 2 : 1;
    return true;
}

void Interpreter::Need(int item) {
    if (!Take(item)) Error("missing operand or delimiter");
}

uint16_t Interpreter::Number(unsigned base) {
    Peek();
    const auto start = position;
    unsigned n = 0;
    while (position < body.size()) {
        const auto ch = Byte(body, position);
        const unsigned digit = Digit(ch) ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : 16;
        if (digit >= base) break;
        n = n * base + digit;
        if (n > 65535) Error("number out of range");
        ++position;
    }
    if (position == start) Error("expected a number");
    return static_cast<uint16_t>(n);
}

std::string Interpreter::String() {
    Need('"');
    const auto end = body.find('"', position);
    if (end == body.npos) Error("unterminated string");
    std::string result(body.substr(position, end - position));
    position = end + 1;
    return result;
}

uint16_t Interpreter::Variable() {
    if (!Letter(Peek())) Error("expected a variable");
    const auto start = position++;
    while (position < body.size() && (Letter(body[position]) || Digit(body[position]))) ++position;
    const std::string name(body.substr(start, position - start));
    if (const auto found = variables.find(name); found != variables.end()) return found->second;
    if (variables.size() == 0x1000) Error("too many variables");
    const auto address = static_cast<uint16_t>(0x2000 + variables.size() * 2);
    variables.emplace(name, address);
    return address;
}

uint16_t Interpreter::ReadWord(uint16_t address) const {
    return static_cast<uint16_t>(ReadByte(address) | (ReadByte(static_cast<uint16_t>(address + 1)) << 8));
}

void Interpreter::Store(uint16_t address, uint16_t value, int width) {
    WriteByte(address, static_cast<uint8_t>(value));
    if (width == 2) WriteByte(static_cast<uint16_t>(address + 1), static_cast<uint8_t>(value >> 8));
}

uint16_t Interpreter::Target(int& width) {
    const auto variable = Variable();
    width = 2;
    const bool word = Take('(');
    if (!word && !Take('[')) return variable;
    if (!word) width = 1;
    const auto index = Expression();
    Need(word ? ')' : ']');
    return static_cast<uint16_t>(ReadWord(variable) + width * index);
}

uint16_t Interpreter::Atom() {
    if (Take(T(0x89))) return Atom();
    if (Take(T(0x8A))) return static_cast<uint16_t>(-Atom());
    if (Take('(')) { const auto n = Expression(); Need(')'); return n; }
    if (Take('$')) return Number(16);
    if (Digit(Peek())) return Number();
    if (Peek() == '"') {
        const auto s = String();
        if (s.size() != 1) Error("expected one character");
        return Byte(s, 0);
    }
    const auto op = Peek();
    switch (op) {
    case T(0x69): {
        Take(op);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - clock).count();
        return static_cast<uint16_t>(timeBase + ms / 1000);
    }
    case T(0x71):
        Take(op);
        return heldOrder.empty() ? 0 : heldOrder.back();
    case T(0x70): {
        Take(op);
        if (keys.empty()) {
            // Retry blocking GET before any statement writes its result.
            throw WaitForKey{};
        }
        const auto key = keys.front(); keys.pop_front(); return key;
    }
    case T(0x77): case T(0x79): case T(0x7A): {
        Take(op);
        const auto address = Variable();
        Need(')');
        if (op == T(0x77)) return address;
        const auto value = static_cast<uint16_t>(ReadWord(address) + (op == T(0x79) ? 1 : -1));
        Store(address, value); return value;
    }
    case T(0x72): case T(0x73): case T(0x74): case T(0x75): case T(0x76):
    case T(0x78): case T(0x68): case T(0x6A): case T(0x6F): {
        Take(op);
        const auto a = Expression();
        if (op == T(0x72) || op == T(0x68) || op == T(0x6A) || op == T(0x6F)) {
            Need(','); const auto b = Expression(); Need(')');
            if (op == T(0x68)) return Character(a, b);
            if (op == T(0x6A)) return static_cast<uint16_t>(Dot(a, b));
            if (op == T(0x6F)) return static_cast<uint16_t>(Signed(a) - Signed(b));
            if (!b) Error("division by zero");
            return static_cast<uint16_t>(Signed(a) % Signed(b));
        }
        Need(')');
        if (op == T(0x78)) return ReadByte(a);
        if (op == T(0x76)) return InputPort(static_cast<uint8_t>(a));
        if (op == T(0x73)) return static_cast<uint16_t>(std::abs(Signed(a)));
        if (op == T(0x74)) return static_cast<uint16_t>((Signed(a) > 0) - (Signed(a) < 0));
        // WICS returns the remainder after dividing the random state by a.
        return a ? std::uniform_int_distribution<uint16_t>(0, static_cast<uint16_t>(a - 1))(random) : 0;
    }
    case T(0x7C): {
        Take(op);
        const auto value = Expression(); Need(')');
        return static_cast<uint16_t>(std::sqrt(static_cast<double>(value)));
    }
    case T(0x7B): {
        Take(op); const auto address = Expression(); Need(',');
        const auto argument = Expression(); Need(')');
        return UserNative(address, argument);
    }
    default: break;
    }
    if (!Letter(Peek())) Error("unsupported expression");
    int width;
    const auto address = Target(width);
    return width == 1 ? ReadByte(address) : ReadWord(address);
}

uint16_t Interpreter::Expression(int minimum, bool print) {
    auto a = Atom();
    for (int op = Peek(); Precedence(op) >= minimum; op = Peek()) {
        if (print && op == T(0x8C)) break;
        Take(op);
        const auto b = Expression(Precedence(op) + 1, print);
        switch (op) {
        case T(0x80): case T(0x81): a = Signed(a) <= Signed(b); break;
        case T(0x82): case T(0x83): a = Signed(a) >= Signed(b); break;
        case T(0x84): a = a == b; break;
        case T(0x85): a = a != b; break;
        case T(0x86): a = Signed(a) < Signed(b); break;
        case T(0x87): a = Signed(a) > Signed(b); break;
        case T(0x88): a |= b; break;
        case T(0x89): a = static_cast<uint16_t>(a + b); break;
        case T(0x8A): a = static_cast<uint16_t>(a - b); break;
        case T(0x8B): a = static_cast<uint16_t>(static_cast<uint32_t>(a) * b); break;
        case T(0x8C):
            if (!b) Error("division by zero");
            a = static_cast<uint16_t>(Signed(a) / Signed(b)); break;
        case T(0x8D): a &= b; break;
        case T(0x8E): a ^= b; break;
        }
    }
    return a;
}

uint8_t Interpreter::ReadByte(uint16_t address) const {
    if (machine != Machine::Mz2000) return memory[address];
    if (address == 3) return static_cast<uint8_t>(column);
    if (address == 4) return static_cast<uint8_t>(row);
    if (address == 0x13) return static_cast<uint8_t>(columns - 1);
    if (ports[0xE8] & 0x80) {
        if (ports[0xE8] & 0x40) {
            if (address >= 0xD000 && address < 0xD800) return textMemory[address - 0xD000];
        } else if (address >= 0xC000) {
            const int selected = ports[0xF7] & 3;
            if (!selected) return 0xFF;
            uint8_t bits = 0;
            for (int bit = 0; bit < 8; ++bit)
                bits |= graphics[selected - 1][(address - 0xC000) * 8 + bit] << bit;
            return bits;
        }
    }
    return memory[address];
}

void Interpreter::WriteByte(uint16_t address, uint8_t value) {
    if (machine == Machine::Mz2000) {
        if (address == 3) column = std::min<int>(value, columns - 1);
        if (address == 4) row = std::min<int>(value, Rows - 1);
        if (ports[0xE8] & 0x80) {
            if (ports[0xE8] & 0x40) {
                if (address >= 0xD000 && address < 0xD800) {
                    textMemory[address - 0xD000] = value; return;
                }
            } else if (address >= 0xC000) {
                const int selected = ports[0xF7] & 3;
                if (selected) for (int bit = 0; bit < 8; ++bit)
                    graphics[selected - 1][(address - 0xC000) * 8 + bit] = (value >> bit) & 1;
                return;
            }
        }
    }
    memory[address] = value;
}

void Interpreter::SetColumns(int count) {
    columns = count;
    column = std::min(column, columns - 1);
    if (machine == Machine::Mz2000) {
        if (count == 80) ports[0xE8] |= 0x20;
        else ports[0xE8] &= ~0x20;
    }
}

void Interpreter::OutputPort(uint8_t address, uint8_t value) {
    ports[address] = value;
    if (machine != Machine::Mz2000) return;
    switch (address) {
    case 0xE8: SetColumns((value & 0x20) ? 80 : 40); break;
    case 0xF4: background = value & 7; break;
    case 0xF5: foreground = value & 15; break;
    case 0xF6: visiblePages = value & 15; break;
    case 0xF7: page = (value & 3) ? (value & 3) - 1 : 0; break;
    }
}

uint8_t Interpreter::Character(int x, int y) const {
    if (x < 0 || x >= columns || y < 0 || y >= Rows) return 0;
    return machine == Machine::Mz2000 ? textMemory[y * columns + x]
        : memory[TextAddress + y * columns + x];
}

void Interpreter::ScrollText(bool down) {
    auto first = machine == Machine::Mz2000 ? textMemory.data() : memory.data() + TextAddress;
    first += windowTop * columns;
    const int length = (windowBottom - windowTop) * columns;
    if (down) {
        std::copy_backward(first, first + length - columns, first + length);
        std::fill_n(first, columns, machine == Machine::Mz2000 ? uint8_t{0} : uint8_t{32});
    } else {
        std::copy(first + columns, first + length, first);
        std::fill_n(first + length - columns, columns, machine == Machine::Mz2000 ? uint8_t{0} : uint8_t{32});
    }
}

void Interpreter::Newline() {
    column = 0;
    if (++row < windowBottom) return;
    ScrollText(false);
    row = windowBottom - 1;
}

void Interpreter::Put(uint8_t ch) {
    auto first = machine == Machine::Mz2000 ? textMemory.data() : memory.data() + TextAddress;
    switch (ch) {
    case 0: return;
    case 1: if (++row >= windowBottom) { ScrollText(false); row = windowBottom - 1; } return;
    case 2: row = std::max(windowTop, row - 1); return;
    case 3: if (++column == columns) Newline(); return;
    case 4:
        if (column) --column;
        else if (row > windowTop) { --row; column = columns - 1; }
        return;
    case 5: column = 0; row = windowTop; return;
    case 6:
        std::fill_n(first + windowTop * columns, (windowBottom - windowTop) * columns, machine == Machine::Mz2000 ? uint8_t{0} : uint8_t{32});
        column = 0; row = windowTop; return;
    case 10:
        if (machine != Machine::Mz2000) break;
        std::fill_n(first, columns * Rows, uint8_t{0}); column = row = 0; return;
    case 11: if (machine == Machine::Mz2000) SetColumns(40); return;
    case 12: if (machine == Machine::Mz2000) { SetColumns(80); return; } break;
    case 13: Newline(); return;
    case 14:
        if (machine == Machine::Mz2000) {
            // TS also advances at column zero if the previous cell is occupied.
            if (column || (row > windowTop && first[row * columns - 1] != 0)) Newline();
            return;
        }
        break;
    case 18:
        if (machine == Machine::Mz2000) {
            constexpr double period = (30.0 + 13.0 * 96) / 1000000.0;
            audio.push_back({1.0 / period, 48 * period, true}); return;
        }
        break;
    case 19: if (machine == Machine::Mz2000) { ScrollText(false); return; } break;
    case 20: if (machine == Machine::Mz2000) { ScrollText(true); return; } break;
    case 22:
        if (machine == Machine::Mz2000) {
            memory[0x4E] = memory[0x4E] == 7 ? 0 : static_cast<uint8_t>(memory[0x4E] + 1);
            OutputPort(0xF5, memory[0x4E]); return;
        }
        break;
    case 24:
        if (machine == Machine::Mz2000) {
            memory[0x4D] = memory[0x4D] == 7 ? 0 : static_cast<uint8_t>(memory[0x4D] + 1);
            OutputPort(0xF4, memory[0x4D]); return;
        }
        break;
    default: break;
    }
    first[row * columns + column] = ch;
    if (++column == columns) Newline();
}

void Interpreter::Print() {
    while (Peek() != -1) {
        if (Take(',')) continue;
        if (Take(T(0x8C))) { Newline(); continue; }
        if (Peek() == '"') {
            for (unsigned char ch : String()) Put(ch);
            continue;
        }
        if (Take('&')) { Put(static_cast<uint8_t>(Expression(1, true))); continue; }
        if (Take('!')) {
            auto address = Expression(1, true);
            for (unsigned length = 0; length < 65536; ++length, ++address) {
                const auto ch = ReadByte(address);
                if (ch == 13) break;
                Put(ch);
            }
            continue;
        }
        if (Take('%')) { printWidth = std::min<int>(Expression(1, true), columns); continue; }
        std::ostringstream number;
        if (Take('#')) {
            const auto width = Number();
            if (width != 2 && width != 4) Error("PRINT expects #2 or #4");
            const auto value = Expression(1, true);
            number << std::hex << std::uppercase << std::setfill('0') << std::setw(width)
                << (width == 2 ? value & 255 : value);
        } else {
            const bool positive = Take(T(0x89));
            const auto value = Expression(1, true);
            number << std::setw(printWidth) << (positive ? value : Signed(value));
        }
        for (unsigned char ch : number.str()) Put(ch);
    }
}

void Interpreter::Music() {
    std::string melody;
    if (Peek() == '"') {
        melody = String();
    } else {
        auto address = Expression();
        while (melody.size() < 255 && ReadByte(address) != 13 && ReadByte(address) != 0) {
            melody += static_cast<char>(ReadByte(address++));
        }
    }
    // BeepMusic's Sharp music format, with durations scaled for WICS playback.
    constexpr int notes[] = {69, 71, 60, 62, 64, 65, 67};
    constexpr double lengths[] = {1./32, 1./16, 1./12, 1./8, 1./6, 1./4, 1./3, 1./2, 2./3, 1.};
    constexpr double durationScale = 1.025; // ls.mzt title at TEMPO 7: about 6.5 s.
    int octave = 0, sharp = 0, note = -1;
    bool pending = false;
    const auto flush = [&] {
        if (!pending) return;
        const double frequency = note < 0 ? 0.0 : 440.0 * std::pow(2.0, (note - 69) / 12.0);
        audio.push_back({frequency, durationScale * lengths[noteLength] * (8 - tempo)});
        pending = false;
    };
    for (char ch : melody) {
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        if (ch == '+' || ch == '-' || ch == '#') {
            flush();
            if (ch == '#') sharp = 1;
            else octave = ch == '+' ? 1 : -1;
        } else if ((ch >= 'A' && ch <= 'G') || ch == 'R') {
            flush();
            note = ch == 'R' ? -1 : notes[ch - 'A'] + 12 * octave + sharp;
            pending = true;
            octave = sharp = 0;
        } else if (Digit(ch)) {
            noteLength = ch - '0';
            flush();
        }
    }
    flush();
}

int Interpreter::ColorAt(int x, int y) const {
    if (x < 0 || x >= ScreenWidth() || y < 0 || y >= Height) return 8;
    const int index = y * ScreenWidth() + x;
    if (machine == Machine::Mz80B) return graphics[page][index];
    return graphics[0][index] | (graphics[1][index] << 1) | (graphics[2][index] << 2);
}

int Interpreter::Dot(int x, int y) const {
    const auto color = ColorAt(x, y);
    return machine == Machine::Mz2000 ? color : color == 1;
}

uint8_t Interpreter::PixelColor(int x, int y) const {
    if (x < 0 || x >= ScreenWidth() || y < 0 || y >= Height) return 0;
    const auto index = y * ScreenWidth() + x;
    if (machine == Machine::Mz2000) return static_cast<uint8_t>(ColorAt(x, y) & visiblePages & 7);
    return ((visiblePages & 1) && graphics[0][index]) || ((visiblePages & 2) && graphics[1][index]) ? 7 : 0;
}

bool Interpreter::Pixel(int x, int y) const { return PixelColor(x, y) != 0; }

void Interpreter::Draw(int x, int y, int mode) {
    if (x < 0 || x >= ScreenWidth() || y < 0 || y >= Height) return;
    const int index = y * ScreenWidth() + x;
    if (machine == Machine::Mz2000) {
        if (mode < 0 || mode > 3) Error("drawing mode must be 0-3");
        for (int plane = 0; plane < 3; ++plane) {
            auto& pixel = graphics[plane][index];
            const int bit = (drawColor >> plane) & 1;
            if (mode == 3) pixel = static_cast<uint8_t>(bit);
            else if (bit) {
                if (mode == 2) pixel ^= 1;
                else pixel = mode != 0;
            }
        }
    } else {
        auto& pixel = graphics[page][index];
        if (mode == 2) pixel ^= 1;
        else pixel = mode != 0;
    }
}

void Interpreter::ReadDrawingOptions(int& mode, int defaultMode) {
    mode = defaultMode;
    drawColor = foreground & 7;
    if (Take(',')) {
        if (Peek() != ',') mode = Expression();
        if (machine == Machine::Mz2000 && Take(',')) drawColor = Expression() & 7;
    }
    if (machine == Machine::Mz2000 && (mode < 0 || mode > 3)) Error("drawing mode must be 0-3");
}

void Interpreter::DrawLine(int x, int y, int x2, int y2, int mode) {
    const int dx = std::abs(x2 - x), dy = -std::abs(y2 - y);
    const int sx = x < x2 ? 1 : -1, sy = y < y2 ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        Draw(x, y, mode);
        if (x == x2 && y == y2) break;
        const int twice = 2 * error;
        if (twice >= dy) { error += dy; x += sx; }
        if (twice <= dx) { error += dx; y += sy; }
    }
}

void Interpreter::Block(bool put) {
    const int x = Signed(Expression()); Need(',');
    const int y = Signed(Expression()); Need(',');
    const int x2 = Signed(Expression()); Need(',');
    const int y2 = Signed(Expression()); Need(',');
    const auto address = Expression();
    int targetPage = page;
    if (machine == Machine::Mz2000) {
        Need(','); const auto selected = Expression();
        if (selected < 1 || selected > 3) Error("PUT@/GET@ expects page 1-3");
        targetPage = selected - 1;
    }
    const auto mode = put && Take(',') ? Expression() : 1;
    if (machine == Machine::Mz2000 && mode > 2) Error("PUT@ mode must be 0-2");
    if (x2 < x || y2 < y) return;
    const int stride = (x2 - x + 8) / 8;
    const int firstByte = std::max(0, -x) / 8;
    for (int py = std::max(y, 0); py <= std::min(y2, Height - 1); ++py) {
        for (int px = x + firstByte * 8; px <= std::min(x2, ScreenWidth() - 1); px += 8) {
            const auto slot = static_cast<uint16_t>(address + (py - y) * stride + (px - x) / 8);
            uint8_t bits = put ? ReadByte(slot) : 0;
            for (int i = 0; i < 8 && px + i <= x2; ++i) {
                if (px + i < 0 || px + i >= ScreenWidth()) continue;
                const auto mask = 1 << i;
                auto& pixel = graphics[targetPage][py * ScreenWidth() + px + i];
                if (put) {
                    if (bits & mask) {
                        if (mode == 2) pixel ^= 1;
                        else pixel = mode != 0;
                    }
                } else if (pixel) bits |= mask;
            }
            if (!put) WriteByte(slot, bits);
        }
    }
}

void Interpreter::Paint() {
    const int x = Signed(Expression()); Need(','); const int y = Signed(Expression());
    const int width = ScreenWidth();
    if (machine == Machine::Mz80B) {
        if (x < 0 || y < 0 || x >= width || y >= Height || Dot(x, y)) return;
        std::vector<int> pending{y * width + x};
        Draw(x, y, 1);
        while (!pending.empty()) {
            const auto index = pending.back(); pending.pop_back();
            const int px = index % width, py = index / width;
            const auto add = [&](int nx, int ny) {
                if (nx < 0 || nx >= width || ny < 0 || ny >= Height || Dot(nx, ny)) return;
                Draw(nx, ny, 1); pending.push_back(ny * width + nx);
            };
            add(px-1,py); add(px+1,py); add(px,py-1); add(px,py+1);
        }
        return;
    }
    Need(','); const auto fill = Expression();
    if (fill > 255 || (fill & 15) > 8 || (fill >> 4) > 8)
        Error("PAINT expects color 0-7 (8 for black in a mixed color)");
    std::array<bool, 8> boundaries{};
    int count = 0;
    while (Take(',')) {
        const auto color = Expression();
        if (color > 7 || ++count > 7) Error("PAINT expects up to seven boundary colors 0-7");
        boundaries[color] = true;
    }
    if (!count) for (int i = 1; i < 8; ++i) boundaries[i] = true;
    const int first = (fill & 15) & 7, second = ((fill >> 4) & 15) & 7;
    boundaries[first] = true;
    if (fill >> 4) boundaries[second] = true;
    if (x < 0 || y < 0 || x >= width || y >= Height || boundaries[ColorAt(x,y)]) return;
    std::vector<uint8_t> seen(width * Height);
    std::vector<int> pending{y * width + x};
    seen[pending.back()] = 1;
    while (!pending.empty()) {
        const int index = pending.back(); pending.pop_back();
        const int px = index % width, py = index / width;
        drawColor = (fill >> 4) && ((px + py) & 1) ? second : first;
        Draw(px, py, 3);
        const auto add = [&](int nx, int ny) {
            if (nx < 0 || nx >= width || ny < 0 || ny >= Height) return;
            const int next = ny * width + nx;
            if (seen[next] || boundaries[ColorAt(nx,ny)]) return;
            seen[next] = 1; pending.push_back(next);
        };
        add(px-1,py); add(px+1,py); add(px,py-1); add(px,py+1);
    }
}

uint8_t Interpreter::InputPort(uint8_t address) const {
    if (address != 0xEA) return ports[address];
    // Common MZ-80B/2000 active-low keyboard matrix. Windows character input
    // aliases top-row and numpad digits, as in the existing input routing.
    constexpr uint8_t matrix[11][8] = {
        {0,0,0,0,0,0,0,0}, {0,0,'8','9','*','+','-','/'},
        {'0','1','2','3','4','5','6','7'}, {9,32,13,2,1,4,3,0},
        {'/','A','B','C','D','E','F','G'}, {'H','I','J','K','L','M','N','O'},
        {'P','Q','R','S','T','U','V','W'}, {'X','Y','Z','^',92,'?','.',','},
        {'0','1','2','3','4','5','6','7'}, {'8','9',':',';','-','@','[',0},
        {']',0,5,8,0,0,0,0}
    };
    const auto selected = ports[0xE8] & 15;
    uint8_t value = 0xFF;
    if (selected < 11) for (unsigned bit = 0; bit < 8; ++bit)
        if (matrix[selected][bit] && heldKeys[matrix[selected][bit]])
            value &= static_cast<uint8_t>(~(1u << bit));
    // Preserve the previous left/right convenience aliases for old games.
    if (selected == 2) {
        if (heldKeys[4]) value &= 0xEF;
        if (heldKeys[3]) value &= 0xBF;
    }
    return value;
}

void Interpreter::FinishNative() {
    if (nativeReturnFrame) {
        memory[0x1FFA] = static_cast<uint8_t>(nativeSavedStack);
        memory[0x1FFB] = static_cast<uint8_t>(nativeSavedStack >> 8);
    }
    nativeCpu.sp = 0x1FFC;
    nativeReturnFrame = false;
    nativeActive = false;
    nativeCode.clear();
}

void Interpreter::BeginNative(uint16_t address, bool inlineBlock) {
    nativeInline = inlineBlock;
    nativeCpu.sp = 0x1FFC;
    nativeReturnFrame = !inlineBlock;
    if (nativeReturnFrame) {
        nativeSavedStack = static_cast<uint16_t>(memory[0x1FFA] | memory[0x1FFB] << 8);
        // A virtual CALL frame, removed when RET fetches the sentinel.
        memory[0x1FFA] = memory[0x1FFB] = 0xFF;
        nativeCpu.sp = 0x1FFA;
    }
    nativePins = z80_prefetch(&nativeCpu, address);
    nativeActive = true;
    ContinueNative();
}

void Interpreter::ContinueNative() {
    constexpr uint16_t inlineBase = 0x4000;
    try {
        // Bound each slice so a polling loop yields to Windows and key events.
        for (unsigned tick = 0; tick < 4096 && nativeActive; ++tick) {
            nativePins = z80_tick(&nativeCpu, nativePins);
            const auto address = Z80_GET_ADDR(nativePins);
            if (nativePins & Z80_HALT) Error("Z80 HALT cannot resume without interrupts");
            if (nativePins & Z80_MREQ) {
                if (nativePins & Z80_RD) {
                    if ((nativePins & Z80_M1) && !nativeCpu.prefix_active) {
                        if (nativeReturnFrame && address == 0xFFFF && nativeCpu.sp == 0x1FFC) {
                            FinishNative(); return;
                        }
                        if (nativeInline && address == inlineBase + nativeCode.size()) {
                            if (nativeCpu.sp != 0x1FFC) Error("Unbalanced Z80 stack in inline code");
                            FinishNative(); return;
                        }
                        if (nativeInline && address >= inlineBase && address < inlineBase + 1024
                                && address - inlineBase >= nativeCode.size())
                            Error("Z80 inline code ends inside an instruction or jumps past its end");
                    }
                    const auto data = nativeInline && address >= inlineBase
                        && address - inlineBase < nativeCode.size()
                        ? nativeCode[address - inlineBase] : ReadByte(address);
                    Z80_SET_DATA(nativePins, data);
                } else if (nativePins & Z80_WR) {
                    const auto data = Z80_GET_DATA(nativePins);
                    if (nativeInline && address >= inlineBase && address - inlineBase < nativeCode.size())
                        nativeCode[address - inlineBase] = data;
                    else WriteByte(address, data);
                }
            } else if (nativePins & Z80_IORQ) {
                const auto port = static_cast<uint8_t>(address);
                if (port != 0xE8 && port != 0xE9 && port != 0xEA && port != 0xEB) {
                    std::ostringstream message;
                    message << "Z80 I/O port $" << std::hex << std::uppercase << unsigned(port)
                        << " is not supported yet (keyboard I/O only)";
                    Error(message.str().c_str());
                }
                if (nativePins & Z80_RD) { Z80_SET_DATA(nativePins, InputPort(port)); }
                else if (nativePins & Z80_WR) {
                    const auto data = Z80_GET_DATA(nativePins);
                    if (port == 0xE8 && ((data ^ ports[0xE8]) & 0xC0))
                        Error("Z80 video bank switching is not supported yet");
                    OutputPort(port, data);
                }
            }
        }
    } catch (...) { FinishNative(); throw; }
}

void Interpreter::CallNative(uint16_t address) {
    nativeCpu.hl = address;
    BeginNative(address);
}

uint16_t Interpreter::UserNative(uint16_t address, uint16_t argument) {
    nativeCpu.de = address;
    nativeCpu.hl = argument;
    BeginNative(address);
    // USR is evaluated within an expression: it must return before evaluation
    // continues. CALL/inline polling can yield across normal interpreter Steps.
    for (unsigned slice = 0; nativeActive && slice < 255; ++slice) ContinueNative();
    if (nativeActive) { FinishNative(); Error("Z80 USR did not return within its execution budget"); }
    return nativeCpu.hl;
}

void Interpreter::InlineNative() {
    Need('(');
    nativeCode.clear();
    while (!Take(')')) {
        if (Take('V')) {
            Need('.'); const auto address = Variable();
            nativeCode.push_back(static_cast<uint8_t>(address));
            nativeCode.push_back(static_cast<uint8_t>(address >> 8));
        } else {
            const auto byte = Number(16);
            if (byte > 255) Error("Inline machine-code byte is out of range");
            nativeCode.push_back(static_cast<uint8_t>(byte));
        }
        if (nativeCode.size() > 1024) Error("Inline machine code is too long");
    }
    if (!nativeCode.empty()) BeginNative(0x4000, true);
}

void Interpreter::Jump(unsigned target) {
    const auto found = lines.find(target);
    if (found == lines.end()) Error("undefined target line");
    pc = found->second;
}

void Interpreter::Input(bool literal) {
    const auto address = literal ? Expression() : Variable();
    if (!waiting) { Put('?'); Put(' '); }
    waiting = true;
    while (!keys.empty()) {
        const auto ch = keys.front();
        keys.pop_front();
        if (ch == 13) {
            Newline();
            waiting = false;
            if (literal) {
                for (size_t i = 0; i < input.size(); ++i) {
                    Store(static_cast<uint16_t>(address + i), Byte(input, i), 1);
                }
                Store(static_cast<uint16_t>(address + input.size()), 13, 1);
            } else {
                try {
                    size_t end = 0;
                    const auto number = std::stoi(input, &end);
                    if (end != input.size() || number < -32768 || number > 65535) {
                        throw std::invalid_argument("invalid number");
                    }
                    Store(address, static_cast<uint16_t>(number));
                }
                catch (const std::exception&) { Error("invalid numeric input"); }
            }
            input.clear();
            return;
        }
        if (ch == 8 && !input.empty()) {
            input.pop_back(); Put(4); Put(' '); Put(4);
        } else if (ch >= 32 && input.size() < 80) {
            input += static_cast<char>(ch); Put(ch);
        }
    }
}

void Interpreter::Execute() {
    for (;;) {
        const auto op = Peek();
        if (op != T(0x30)) break;
        Take(op);
        const auto condition = Expression();
        Take(T(0x31));
        if (!condition) {
            while (pc < program.size() && program[pc].line == line) ++pc;
            return;
        }
        if (Digit(Peek())) { Jump(Number()); return; }
    }
    const auto op = Peek();
    if (op >= 0x100) Take(op);
    switch (op) {
    case '!': Take('!'); InlineNative(); return;
    case -1: case T(0x3A): case T(0x4A): return;
    case T(0x2D):
        for (const auto& variable : variables) Store(variable.second, 0);
        values.clear(); return;
    case T(0x3B): Print(); return;
    case T(0x3C): Input(false); return;
    case T(0x49): Input(true); return;
    case T(0x37): case T(0x38):
        if (op == T(0x38)) returns.push_back(pc);
        Jump(Number()); return;
    case T(0x36): {
        const auto index = Expression();
        const bool gosub = Take(T(0x38));
        if (!gosub) Need(T(0x37));
        unsigned current = 0;
        do {
            const auto target = Number();
            if (++current == index) {
                if (gosub) returns.push_back(pc);
                Jump(target); return;
            }
        } while (Take(','));
        return;
    }
    case T(0x39):
        if (returns.empty()) Error("RETURN without GOSUB");
        pc = returns.back(); returns.pop_back(); return;
    case T(0x32): {
        const auto address = Variable();
        Need(T(0x84)); Store(address, Expression());
        Need(T(0x4E)); const auto limit = Expression();
        const auto step = Take(T(0x4F)) ? Expression() : uint16_t{1};
        if (!loops.empty() && loops.back().start == pc) loops.pop_back();
        loops.push_back({address, limit, step, pc}); return;
    }
    case T(0x33): {
        if (loops.empty()) Error("NEXT without FOR");
        const auto loop = loops.back();
        if (Letter(Peek()) && Variable() != loop.variable) Error("NEXT variable differs from FOR");
        const auto next = static_cast<uint16_t>(ReadWord(loop.variable) + loop.step);
        Store(loop.variable, next);
        if (Signed(loop.step) < 0 ? Signed(next) >= Signed(loop.limit) : Signed(next) <= Signed(loop.limit))
            pc = loop.start;
        else loops.pop_back();
        return;
    }
    case T(0x34):
        if (repeats.empty() || repeats.back() != pc) repeats.push_back(pc);
        return;
    case T(0x35): {
        if (repeats.empty()) Error("UNTIL without REPEAT");
        if (Expression()) repeats.pop_back(); else pc = repeats.back();
        return;
    }
    case T(0x3E): case T(0x3F): case T(0x40): case T(0x41):
        running = false; return;
    case T(0x42): CallNative(Expression()); return;
    case T(0x43):
        do { if (values.size() == 511) Error("PUSH overflow"); values.push_back(Expression()); } while (Take(','));
        return;
    case T(0x44):
        do {
            if (values.empty()) Error("POP without PUSH");
            Store(Variable(), values.back()); values.pop_back();
        } while (Take(','));
        return;
    case T(0x45): case T(0x47): {
        const auto address = Expression(); Need(','); const auto value = Expression();
        if (op == T(0x47)) Store(address, value, 1);
        else OutputPort(static_cast<uint8_t>(address), static_cast<uint8_t>(value));
        return;
    }
    case T(0x46): case T(0x52): case T(0x53):
        if (op != T(0x53)) column = std::min<int>(Expression(), columns - 1);
        if (op == T(0x46)) Need(',');
        if (op != T(0x52)) row = std::min<int>(Expression(), Rows - 1);
        return;
    case T(0x48): {
        const auto address = Expression(); Need(',');
        const auto text = String(); Need(')');
        for (size_t i = 0; i < text.size(); ++i) Store(static_cast<uint16_t>(address + i), Byte(text, i), 1);
        Store(static_cast<uint16_t>(address + text.size()), 13, 1);
        return;
    }
    case T(0x51): case T(0x54): case T(0x55): {
        const auto x = Signed(Expression()); Need(','); const auto y = Signed(Expression());
        if (op == T(0x51)) {
            Need(','); const auto ch = Expression();
            if (x >= 0 && x < columns && y >= 0 && y < Rows) {
                if (machine == Machine::Mz2000) textMemory[y * columns + x] = static_cast<uint8_t>(ch);
                else Store(static_cast<uint16_t>(TextAddress + y * columns + x), ch, 1);
            }
        } else if (op == T(0x54)) {
            int mode; ReadDrawingOptions(mode, machine == Machine::Mz2000 ? 3 : 1);
            Draw(x, y, mode);
        } else {
            Need(','); const auto x2 = Signed(Expression()); Need(','); const auto y2 = Signed(Expression());
            int mode; ReadDrawingOptions(mode, machine == Machine::Mz2000 ? 3 : 1);
            if (machine == Machine::Mz80B || (x >= 0 && x < ScreenWidth() && x2 >= 0 && x2 < ScreenWidth()
                && y >= 0 && y < Height && y2 >= 0 && y2 < Height)) DrawLine(x, y, x2, y2, mode);
        }
        return;
    }
    case T(0x56): case T(0x57): Block(op == T(0x56)); return;
    case T(0x58): {
        const auto mode = Expression();
        textVisible = mode == 0 || (machine == Machine::Mz2000 && mode == 2);
        return;
    }
    case T(0x59): audio.push_back({1046.5, 0.10}); return;
    case T(0x5A): Music(); return;
    case T(0x5B): tempo = std::clamp<int>(Expression(), 1, 7); return;
    case T(0x5C): {
        const auto pitch = Expression(); Need(',');
        const auto length = Expression();
        // Measured on the MZ-80B emulator: the length counts complete periods.
        const double period = (30.0 + 13.0 * pitch) / 1000000.0;
        if (length) audio.push_back({pitch ? 1.0 / period : 0.0, length * period, true});
        return;
    }
    case T(0x5D): timeBase = Expression(); clock = std::chrono::steady_clock::now(); return;
    case T(0x5E):
        do {
            if (Take('C')) std::fill(graphics[page].begin(), graphics[page].end(), uint8_t{0});
            else if (Take('F')) std::fill(graphics[page].begin(), graphics[page].end(), uint8_t{1});
            else if (Take('I')) {
                const auto target = Expression();
                if (target < 1 || target > (machine == Machine::Mz2000 ? 3 : 2)) Error("invalid GRAPH I page");
                page = target - 1;
                if (machine == Machine::Mz2000) ports[0xF7] = static_cast<uint8_t>(target);
            } else if (Take('O')) {
                const auto target = Expression();
                if (machine == Machine::Mz2000) {
                    if (target > 15) Error("GRAPH O expects mask 0-15");
                    OutputPort(0xF6, static_cast<uint8_t>(target));
                } else {
                    if (target != 0 && target != 1 && target != 2 && target != 12) Error("invalid GRAPH O page");
                    visiblePages = target == 12 ? 3 : target;
                }
            } else Error("unsupported GRAPH option");
        } while (Take(',') || Peek() == 'C' || Peek() == 'F' || Peek() == 'I' || Peek() == 'O');
        return;
    case T(0x5F): {
        const int x = Signed(Expression()); Need(','); const int y = Signed(Expression()); Need(',');
        const int radius = Signed(Expression());
        int mode; ReadDrawingOptions(mode, machine == Machine::Mz2000 ? 3 : 1);
        if (machine == Machine::Mz2000 && mode == 2) Error("MZ-2000 CIRCLE mode 2 is not supported");
        if (radius < 0 || radius > 4096) return;
        if (radius == 0) { Draw(x, y, mode); return; }
        int a = radius, b = 0, error = 1 - a;
        const auto plot = [&](int dx, int dy) {
            Draw(x + dx, y + (machine == Machine::Mz2000 ? dy / 2 : dy), mode);
        };
        while (a >= b) {
            plot(a,b); plot(-a,b);
            if (b) { plot(a,-b); plot(-a,-b); }
            if (a != b) {
                plot(b,a); plot(b,-a);
                if (b) { plot(-b,a); plot(-b,-a); }
            }
            ++b;
            if (error < 0) error += 2*b+1;
            else { --a; error += 2*(b-a)+1; }
        }
        return;
    }
    case T(0x60): Paint(); return;
    case T(0x61): {
        if (Peek() != ',') { const auto color = Expression(); memory[0x4E] = static_cast<uint8_t>(color); OutputPort(0xF5, memory[0x4E]); }
        if (Take(',')) { const auto color = Expression(); memory[0x4D] = static_cast<uint8_t>(color); OutputPort(0xF4, memory[0x4D]); }
        return;
    }
    case T(0x62): case T(0x64): {
        const auto mask = Peek() == -1 ? 7 : Expression();
        if (mask > 7) Error("CLS/FULL expects a color mask 0-7");
        for (int plane = 0; plane < 3; ++plane) if (mask & (1 << plane))
            std::fill(graphics[plane].begin(), graphics[plane].end(), static_cast<uint8_t>(op == T(0x64)));
        return;
    }
    case T(0x63): {
        const auto top = Expression(); Need(','); const auto height = Expression();
        if (top >= 23 || height < 3 || top + height > Rows) Error("SCROL expects start row 0-22 and height at least 3 within 25 rows");
        windowTop = top; windowBottom = top + height;
        column = 0; row = windowTop;
        return;
    }
    case T(0x2E): Error("RECOVER requires the original monitor's source workspace");
    case T(0x4C): Error("BOOT requires MZ-2000 hardware");
    case T(0x4D): case T(0x65): case T(0x66): case T(0x67):
        Error("Cassette deck control is not supported in Windows execution");
    default:
        if (op >= 0x100 || !Letter(op)) Error("unsupported statement");
        int width;
        const auto address = Target(width);
        Need(T(0x84));
        Store(address, Expression(), width);
    }
}

}

