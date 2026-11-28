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

Interpreter::Interpreter(std::wstring_view source) {
    const auto tokens = EncodeMztSource(source, L"WICS");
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
    return static_cast<uint16_t>(memory[address] | (memory[static_cast<uint16_t>(address + 1)] << 8));
}

void Interpreter::Store(uint16_t address, uint16_t value, int width) {
    memory[address] = static_cast<uint8_t>(value);
    if (width == 2) memory[static_cast<uint16_t>(address + 1)] = static_cast<uint8_t>(value >> 8);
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
    case T(0x70): case T(0x71): {
        Take(op);
        if (keys.empty()) {
            // Retry blocking GET before any statement writes its result.
            if (op == T(0x70)) throw WaitForKey{};
            return 0;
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
            if (op == T(0x6A)) return Dot(a, b);
            if (op == T(0x6F)) return static_cast<uint16_t>(Signed(a) - Signed(b));
            if (!b) Error("division by zero");
            return static_cast<uint16_t>(Signed(a) % Signed(b));
        }
        Need(')');
        if (op == T(0x78)) return memory[a];
        if (op == T(0x76)) return ports[a & 255];
        if (op == T(0x73)) return static_cast<uint16_t>(std::abs(Signed(a)));
        if (op == T(0x74)) return static_cast<uint16_t>((Signed(a) > 0) - (Signed(a) < 0));
        // WICS returns the remainder after dividing the random state by a.
        return a ? std::uniform_int_distribution<uint16_t>(0, static_cast<uint16_t>(a - 1))(random) : 0;
    }
    case T(0x7B): Error("USR needs a Z80 machine-code routine");
    default: break;
    }
    if (!Letter(Peek())) Error("unsupported expression");
    int width;
    const auto address = Target(width);
    return width == 1 ? memory[address] : ReadWord(address);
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

uint8_t Interpreter::Character(int x, int y) const {
    return x >= 0 && x < Columns && y >= 0 && y < Rows ? memory[TextAddress + y * Columns + x] : 0;
}

void Interpreter::Newline() {
    column = 0;
    if (++row < Rows) return;
    auto first = memory.begin() + TextAddress;
    std::copy(first + Columns, first + Rows * Columns, first);
    std::fill_n(first + (Rows - 1) * Columns, Columns, uint8_t{32});
    row = Rows - 1;
}

void Interpreter::Put(uint8_t ch) {
    switch (ch) {
    case 0: return;
    case 1: if (++row >= Rows) row = Rows - 1; return;
    case 2: row = std::max(0, row - 1); return;
    case 3: if (++column == Columns) Newline(); return;
    case 4: column = std::max(0, column - 1); return;
    case 5: column = row = 0; return;
    case 6: std::fill_n(memory.begin() + TextAddress, Columns * Rows, uint8_t{32}); column = row = 0; return;
    case 11: return;  // The execution screen already uses 40 columns.
    case 13: Newline(); return;
    default:
        memory[TextAddress + row * Columns + column] = ch;
        if (++column == Columns) Newline();
    }
}

void Interpreter::Print() {
    while (Peek() != -1) {
        if (Take(',')) continue;
        if (Take(T(0x8C))) { Newline(); continue; }
        if (Peek() == '"') {
            for (unsigned char ch : String()) Put(ch);
            continue;
        }
        if (Take('&') || Take('!')) { Put(static_cast<uint8_t>(Expression(1, true))); continue; }
        if (Take('%')) { printWidth = std::min<int>(Expression(1, true), Columns); continue; }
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
            printWidth = 0;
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
        while (melody.size() < 255 && memory[address] != 13 && memory[address] != 0) {
            melody += static_cast<char>(memory[address++]);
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

bool Interpreter::Dot(int x, int y) const {
    return x >= 0 && x < Width && y >= 0 && y < Height && graphics[page][y * Width + x];
}

bool Interpreter::Pixel(int x, int y) const {
    if (x < 0 || x >= Width || y < 0 || y >= Height) return false;
    const auto index = y * Width + x;
    return ((visiblePages & 1) && graphics[0][index]) || ((visiblePages & 2) && graphics[1][index]);
}

void Interpreter::Draw(int x, int y, int mode) {
    if (x < 0 || x >= Width || y < 0 || y >= Height) return;
    auto& pixel = graphics[page][y * Width + x];
    if (mode == 2) pixel ^= 1;
    else pixel = mode != 0;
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
    const auto mode = put && Take(',') ? Expression() : 1;
    if (x2 < x || y2 < y) return;
    const int stride = (x2 - x + 8) / 8;
    const int firstByte = std::max(0, -x) / 8;
    for (int py = std::max(y, 0); py <= std::min(y2, Height - 1); ++py) {
        for (int px = x + firstByte * 8; px <= std::min(x2, Width - 1); px += 8) {
            const auto slot = static_cast<uint16_t>(address + (py - y) * stride + (px - x) / 8);
            uint8_t bits = put ? memory[slot] : 0;
            for (int i = 0; i < 8 && px + i <= x2; ++i) {
                // MZ-80B graphics bytes put bit 0 at the left edge.
                const auto mask = 1 << i;
                if (put) {
                    if (bits & mask) Draw(px + i, py, mode);
                } else if (Dot(px + i, py)) bits |= mask;
            }
            if (!put) memory[slot] = bits;
        }
    }
}

void Interpreter::CallNative(uint16_t address) {
    // Recognize the keyboard readers in B-DATA, LDATA and MDATA by their machine-code
    // signatures. Their effects are implemented directly in C++.
    struct KeyboardRoutine { uint16_t entry, helper, result; uint8_t selector; };
    constexpr KeyboardRoutine routines[] = {
        {0x9140, 0x9160, 0xA000, 0x12}, {0x9150, 0x9160, 0xA001, 0x13},
        {0xA0B0, 0xA0A0, 0xA0BF, 0x12}, {0xA0C0, 0xA0A0, 0xA0CF, 0x13},
        {0xB240, 0xB270, 0xB24F, 0x12}, {0xB250, 0xB270, 0xB25F, 0x14},
        {0xB260, 0xB270, 0xB26F, 0x17}
    };
    constexpr std::array<uint8_t, 10> helper{
        0xDB, 0xE8, 0xE6, 0xF0, 0xB1, 0xD3, 0xE8, 0xDB, 0xEA, 0xC9};
    for (const auto& routine : routines) {
        if (address != routine.entry) continue;
        const std::array<uint8_t, 10> entry{
            0x0E, routine.selector, 0xCD, static_cast<uint8_t>(routine.helper),
            static_cast<uint8_t>(routine.helper >> 8), 0x21,
            static_cast<uint8_t>(routine.result), static_cast<uint8_t>(routine.result >> 8),
            0x77, 0xC9};
        if (!std::equal(entry.begin(), entry.end(), memory.begin() + address)
            || !std::equal(helper.begin(), helper.end(), memory.begin() + routine.helper)) break;

        uint8_t state = 0xFF;
        switch (routine.result) {
        case 0xA000: case 0xA0BF:
            if (heldKeys['4'] || heldKeys[4]) state &= 0xEF;
            if (heldKeys['6'] || heldKeys[3]) state &= 0xBF;
            break;
        case 0xA001: case 0xA0CF:
            if (heldKeys[' ']) state &= 0xFD;
            if (routine.result == 0xA0CF && heldKeys['\t']) state &= 0xFE;
            break;
        case 0xB24F:
            if (heldKeys['1'] || heldKeys[4]) state &= 0xFD;
            if (heldKeys['2'] || heldKeys[1]) state &= 0xFB;
            if (heldKeys['3'] || heldKeys[3]) state &= 0xF7;
            if (heldKeys['5'] || heldKeys[2]) state &= 0xDF;
            break;
        case 0xB25F:
            if (heldKeys['A']) state &= 0xFD;
            break;
        case 0xB26F:
            if (heldKeys['Z']) state &= 0xFB;
            break;
        }
        ports[0xE8] = (ports[0xE8] & 0xF0) | routine.selector;
        ports[0xEA] = state;
        memory[routine.result] = state;
        return;
    }
    std::ostringstream message;
    message << "CALL $" << std::hex << std::uppercase << address
        << " needs a supported native routine. Check that its data MZT was loaded.";
    Error(message.str().c_str());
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
        else ports[address & 255] = static_cast<uint8_t>(value);
        return;
    }
    case T(0x46): case T(0x52): case T(0x53):
        if (op != T(0x53)) column = std::min<int>(Expression(), Columns - 1);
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
            if (x >= 0 && x < Columns && y >= 0 && y < Rows)
                Store(static_cast<uint16_t>(TextAddress + y * Columns + x), ch, 1);
        } else if (op == T(0x54)) {
            const auto mode = Take(',') ? Expression() : 1;
            Draw(x, y, mode);
        } else {
            Need(','); const auto x2 = Signed(Expression()); Need(','); const auto y2 = Signed(Expression());
            const auto mode = Take(',') ? Expression() : 1;
            DrawLine(x, y, x2, y2, mode);
        }
        return;
    }
    case T(0x56): case T(0x57): Block(op == T(0x56)); return;
    case T(0x58): textVisible = Expression() == 0; return;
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
            if (Take('C')) graphics[page].fill(0);
            else if (Take('F')) graphics[page].fill(1);
            else if (Take('I')) {
                const auto target = Expression();
                if (target < 1 || target > 2) Error("GRAPH I expects page 1 or 2");
                page = target - 1;
            } else if (Take('O')) {
                const auto target = Expression();
                if (target != 0 && target != 1 && target != 2 && target != 12) Error("invalid GRAPH O page");
                visiblePages = target == 12 ? 3 : target;
            } else Error("unsupported GRAPH option");
        } while (Take(',') || Peek() == 'C' || Peek() == 'F' || Peek() == 'I' || Peek() == 'O');
        return;
    case T(0x5F): {
        const int x = Signed(Expression()); Need(','); const int y = Signed(Expression()); Need(',');
        const int radius = Signed(Expression());
        const auto mode = Take(',') ? Expression() : 1;
        if (radius < 0 || radius > 4096) return;
        int a = radius, b = 0, error = 1 - a;
        while (a >= b) {
            Draw(x+a,y+b,mode); Draw(x-a,y+b,mode);
            if (b) { Draw(x+a,y-b,mode); Draw(x-a,y-b,mode); }
            if (a != b) {
                Draw(x+b,y+a,mode); Draw(x+b,y-a,mode);
                if (b) { Draw(x-b,y+a,mode); Draw(x-b,y-a,mode); }
            }
            ++b;
            if (error < 0) error += 2*b+1;
            else { --a; error += 2*(b-a)+1; }
        }
        return;
    }
    case T(0x60): {
        const int x = Signed(Expression()); Need(','); const int y = Signed(Expression());
        if (x < 0 || y < 0 || x >= Width || y >= Height || Dot(x, y)) return;
        std::vector<int> pending{y * Width + x};
        Draw(x, y, 1);
        while (!pending.empty()) {
            const auto index = pending.back(); pending.pop_back();
            const int px = index % Width, py = index / Width;
            const auto add = [&](int nx, int ny) {
                if (nx < 0 || nx >= Width || ny < 0 || ny >= Height || Dot(nx, ny)) return;
                Draw(nx, ny, 1); pending.push_back(ny * Width + nx);
            };
            add(px - 1, py); add(px + 1, py); add(px, py - 1); add(px, py + 1);
        }
        return;
    }
    default:
        if (op >= 0x100 || !Letter(op)) Error("unsupported statement");
        int width;
        const auto address = Target(width);
        Need(T(0x84));
        Store(address, Expression(), width);
    }
}

}

