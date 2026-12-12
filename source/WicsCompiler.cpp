#include "WicsCompiler.h"
#include "WicsMzt.h"
#include "WicsStandaloneRuntime.h"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

namespace wics {
namespace {

constexpr unsigned LoadAddress = 0x1500;
constexpr unsigned CodeAddress = 0x2400;
constexpr unsigned WindowsCodeAddress = 0x2000;
constexpr unsigned ValueStackSize = CodeAddress - WindowsCodeAddress;
constexpr unsigned RamLimit = 0xD000;
constexpr unsigned HeaderSize = 128;
constexpr unsigned RuntimeSize = CodeAddress - LoadAddress;

unsigned Byte(std::string_view bytes, size_t offset) {
    return static_cast<unsigned char>(bytes[offset]);
}

void PutWord(std::string& bytes, size_t offset, unsigned value) {
    bytes[offset] = static_cast<char>(value & 0xFF);
    bytes[offset + 1] = static_cast<char>(value >> 8);
}

bool Digit(int ch) { return ch >= '0' && ch <= '9'; }
bool Letter(int ch) { return ch >= 'A' && ch <= 'Z'; }
constexpr int Token(int code) { return 0x100 + code; }

struct Reference {
    size_t offset;
    unsigned sourceLine;
};

class Compiler {
public:
    explicit Compiler(std::string_view runtime, Machine machine = Machine::Mz80B, bool independent = false, bool hosted = false)
        : runtime(runtime), machine(machine), independent(independent), hosted(hosted),
          origin(independent ? LoadAddress + static_cast<unsigned>(runtime.size())
                             : machine == Machine::Mz2000 ? 0x2300 : WindowsCodeAddress) {}
    void Run(std::string_view tokenized);
    void PatchValueStack(std::string& image);
    std::string_view Object() const { return code; }

private:
    std::string_view runtime;
    Machine machine;
    bool independent;
    bool hosted;
    unsigned origin;
    struct CodeReference { size_t offset; unsigned target; bool relative; bool shortened{}; bool keepAbsolute{}; };
    std::vector<CodeReference> codeReferences;
    void LocalPatch(size_t offset, unsigned target, bool relative = false) {
        codeReferences.push_back({offset, target, relative});
        if (!relative) PutWord(code, offset, target);
    }
    void LocalInstruction(unsigned opcode, unsigned target) {
        Instruction(opcode, target); LocalPatch(code.size() - 2, target);
    }
    void LoopBranch(unsigned opcode, unsigned target) {
        LocalInstruction(opcode, target);
        codeReferences.back().keepAbsolute = true;  // JP is 2T faster on taken loop backs.
    }
    void OptimizeLayout();
    std::string code;
    std::string_view body;
    size_t position{};
    unsigned line{};
    std::map<unsigned, unsigned> addresses;
    std::map<unsigned, std::vector<Reference>> branches;
    std::map<std::string, std::vector<size_t>> variables;
    std::vector<unsigned> repeats;
    std::vector<size_t> lineEnds;
    std::vector<std::pair<size_t, size_t>> clearRanges;
    std::vector<size_t> clearCounts;
    std::vector<size_t> pushLimits;
    std::vector<size_t> popLimits;
    size_t variableReferences{};
    std::vector<size_t> inlineVariableOperands;
    size_t cachedAt{};
    std::string cachedVariable;
    struct ForLoop {
        std::string variable;
        std::string limitSlot;
        std::string stepSlot;
        std::optional<unsigned> initial;
        std::optional<unsigned> limit;
        std::optional<unsigned> step{1};
        unsigned start{};
        bool writesVariable{};
    };
    std::vector<ForLoop> loops;
    unsigned nextLoop{};
    bool hasExplicitClear{};
    bool allowRangeProof{};

    [[noreturn]] void Error(const std::string& message) const {
        throw std::invalid_argument("WICS " + std::to_string(line) + ": " + message);
    }

    unsigned Address() const { return origin + static_cast<unsigned>(code.size()); }
    void Emit(std::initializer_list<unsigned> bytes) {
        for (auto byte : bytes) code += static_cast<char>(byte);
        if (Address() > ((independent && machine == Machine::Mz2000) ? 0xC000u : RamLimit) - (hosted ? 0x1200u : ValueStackSize)) {
            Error("object, data and value stack exceed the $CFFF allocation");
        }
    }
    void Instruction(unsigned opcode, unsigned operand) {
        if (independent) {
            if ((opcode & 0xC7) == 0xC2 || opcode == 0xC3) {
                if (operand == 0x1506) operand = StandaloneFunction(machine, opcode == 0xC3 ? 0x1506 : 0xFFFF, hosted);
                else if (opcode == 0xC3 && operand == 0) operand = StandaloneFunction(machine, 0x1506, hosted);
            }
            if (opcode == 0x22 || opcode == 0x32) {
                if (operand == 3 || operand == 4) operand += 0x157D;
                else if (operand == 0x36) operand = 0x1582;
            }
        }
        Emit({opcode, operand & 0xFF, operand >> 8});
    }
    void Load(unsigned value) { Instruction(0x21, value); }  // LD HL,nn
    void Call(unsigned address) {
        if (independent) {
            if (address == 0x154B) Error("SEARCH is not supported by the new runtime yet");
            Instruction(0xCD, StandaloneFunction(machine, address, hosted));
            return;
        }
        // These runtime entry points are JP stubs. Call the same routine directly.
        if (address >= 0x1509 && address <= (machine == Machine::Mz2000 ? 0x156Fu : 0x1560u)) {
            const auto offset = address - LoadAddress;
            if (Byte(runtime, offset) == 0xC3) {
                address = Byte(runtime, offset + 1) | (Byte(runtime, offset + 2) << 8);
            }
        }
        Instruction(0xCD, address);
    }
    void Monitor(unsigned service) {
        if (independent) Instruction(0xCD, StandaloneService(machine, service, hosted));
        else Emit({0xEF, service});
    }
    size_t Placeholder(unsigned opcode) {
        Instruction(opcode, 0);
        return code.size() - 2;
    }
    void TestHl() { Emit({0x7C, 0xB5}); }  // LD A,H / OR L
    int Peek();
    bool Accept(int item);
    void Expect(int item);
    unsigned Number(unsigned radix, unsigned maximum);
    std::string Name();
    void Variable(unsigned opcode, const std::string& name) {
        variables[name].push_back(Placeholder(opcode));
        ++variableReferences;
    }
    unsigned Expression(int minimum = 1, bool printItem = false, bool condition = false);
    std::optional<unsigned> Immediate(size_t start, size_t references) const;
    std::optional<unsigned> LoopOperand(const std::string& slot);
    int Index(const std::string& name);
    void Atom();
    void Binary(int op);
    void CompareSigned(bool reverse);
    unsigned Compare(int op);
    unsigned Condition();
    std::optional<unsigned> ProductCondition();
    void RightOperand(size_t push, std::optional<unsigned> immediate);
    std::optional<unsigned> Pair();
    void Arguments(std::initializer_list<unsigned> destinations, bool optionalMode = false, bool color = false);
    void IndirectCall();
    void LiteralAddress(unsigned terminator);
    void Clear();
    void Print();
    void Statement();
    bool AdjacentAssignments();
};

int Compiler::Peek() {
    while (position < body.size() && (body[position] == ' ' || body[position] == '\t')) ++position;
    if (position == body.size()) return -1;
    const auto value = Byte(body, position);
    return value == 0x80 ? Token(Byte(body, position + 1)) : static_cast<int>(value);
}

bool Compiler::Accept(int item) {
    if (Peek() != item) return false;
    position += item >= 0x100 ? 2 : 1;
    return true;
}

void Compiler::Expect(int item) {
    if (!Accept(item)) Error("missing operand or delimiter");
}

unsigned Compiler::Number(unsigned radix, unsigned maximum) {
    Peek();
    const auto start = position;
    unsigned value = 0;
    while (position < body.size()) {
        const int ch = Byte(body, position);
        const unsigned digit = Digit(ch) ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : 16;
        if (digit >= radix) break;
        value = value * radix + digit;
        if (value > maximum) Error("number out of range");
        ++position;
    }
    if (position == start) Error("expected a number");
    return value;
}

std::string Compiler::Name() {
    if (!Letter(Peek())) Error("expected a variable");
    const auto start = position++;
    while (position < body.size() && (Letter(body[position]) || Digit(body[position]))) ++position;
    return std::string(body.substr(start, position - start));
}

int Compiler::Index(const std::string& name) {
    const bool word = Accept('(');
    if (!word && !Accept('[')) return 0;
    const auto start = code.size();
    const auto references = variableReferences;
    Expression();
    Expect(word ? ')' : ']');
    if (const auto index = Immediate(start, references)) {
        code.resize(start);
        const auto offset = (*index * (word ? 2 : 1)) & 0xFFFF;
        Variable(0x2A, name);
        if (offset <= 3) {
            for (unsigned i = 0; i < offset; ++i) Emit({0x23});
        } else {
            Instruction(0x11, offset);
            Emit({0x19});
        }
        return word ? 2 : 1;
    }
    if (word) Emit({0x29});  // 2-byte array elements.
    Emit({0xEB});
    Variable(0x2A, name);
    Emit({0x19});
    return word ? 2 : 1;
}

void Compiler::Atom() {
    if (Accept(Token(0x89))) { Atom(); return; }
    if (Accept(Token(0x8A))) {
        if (Digit(Peek())) {
            Load((0x10000 - Number(10, 32768)) & 0xFFFF);
        } else {
            Atom();
            Emit({0xEB});  // EX DE,HL
            Load(0);
            Emit({0xB7, 0xED, 0x52});  // OR A / SBC HL,DE
        }
        return;
    }
    if (Accept('(')) { Expression(); Expect(')'); return; }
    if (Accept('$')) { Load(Number(16, 65535)); return; }
    if (Digit(Peek())) { Load(Number(10, 65535)); return; }
    if (Accept('"')) {
        if (position + 1 >= body.size() || body[position + 1] != '"') Error("expected a single character");
        Load(Byte(body, position));
        position += 2;
        return;
    }
    if (machine == Machine::Mz2000 && Accept(Token(0x7C))) {
        Expression(); Expect(')'); Call(0x156C); return;
    }
    if (Accept(Token(0x78))) {
        Expression();
        Expect(')');
        Emit({0x6E, 0x26, 0});  // LD L,(HL) / LD H,0
        return;
    }
    if (Accept(Token(0x71))) {
        Call(0x1527);  // INKEY
        return;
    }
    if (Accept(Token(0x69))) {
        Call(0x1542);  // TIME
        return;
    }
    if (Accept(Token(0x75))) {
        Expression(); Expect(')'); Call(0x16BB);  // RND
        return;
    }
    if (Accept(Token(0x73))) {
        Expression(); Expect(')'); Call(0x15FB);  // ABS
        return;
    }
    if (Accept(Token(0x74))) {
        Expression(); Expect(')'); Call(0x1607);  // SGN
        return;
    }
    if (Accept(Token(0x70))) { Call(0x1524); return; }  // GET
    if (Accept(Token(0x76))) {
        Expression(); Expect(')');
        Emit({0x4D, 0xED, 0x68, 0x26, 0});  // IN L,(C); zero extend.
        return;
    }
    if (Accept(Token(0x77))) {
        Variable(0x21, Name()); Expect(')');  // ADRS
        return;
    }
    if (Peek() == Token(0x79) || Peek() == Token(0x7A)) {
        const bool increment = Accept(Token(0x79));
        if (!increment) Expect(Token(0x7A));
        const auto name = Name(); Expect(')');
        Variable(0x2A, name);
        Emit({increment ? 0x23u : 0x2Bu});
        Variable(0x22, name);
        return;
    }
    if (Accept(Token(0x7B))) {
        Expression(); Expect(','); Emit({0xE5}); Expression(); Expect(')');
        Emit({0xD1});  // Machine-code entry in DE, argument in HL.
        const auto resume = Placeholder(0x01);
        Emit({0xC5, 0xD5, 0xC9});  // Push return and entry addresses, then transfer.
        LocalPatch(resume, Address());
        return;
    }
    if (Peek() == Token(0x68) || Peek() == Token(0x6A) || Peek() == Token(0x6D)) {
        const int function = Peek();
        Accept(function);
        const unsigned routine = function == Token(0x68) ? 0x153F
            : function == Token(0x6A) ? 0x1530 : 0x154B;
        Arguments({0x15AC, 0x15AE}); Expect(')'); Call(routine);
        return;
    }
    if (Accept(Token(0x6E))) {
        Arguments({0x15AC, 0x15AE, 0x15A8}); Expect(')'); Call(0x1551);  // CP$
        return;
    }
    if (Accept(Token(0x6F))) {
        Expression(); Expect(','); Emit({0xE5}); LiteralAddress(0); Expect(')');
        Emit({0xEB, 0xE1}); Call(0x1548);  // CPI
        return;
    }
    if (Accept(Token(0x72))) {
        Pair(); Expect(')');
        Call(0x1682);  // Signed division, then exchange DE (remainder) into HL.
        return;
    }
    if (Letter(Peek())) {
        const auto name = Name();
        switch (Index(name)) {
        case 1: Emit({0x6E, 0x26, 0}); break;
        case 2: Emit({0x5E, 0x23, 0x56, 0xEB}); break;
        default:
            if (code.size() != cachedAt || name != cachedVariable) Variable(0x2A, name);
            break;
        }
        return;
    }
    Error("unsupported expression");
}

bool SimpleArguments(std::string_view tail) {
    // A memory reference or runtime call can observe the graphics scratch
    // words. Only evaluate scalar arithmetic directly into those words.
    for (size_t i = 0; i < tail.size(); ++i) {
        const auto ch = Byte(tail, i);
        if (ch == ':' || ch == ')') break;
        if (ch == 0x80) {
            if (++i == tail.size() || Byte(tail, i) < 0x80 || Byte(tail, i) > 0x8E) return false;
        } else if (!Letter(ch) && !Digit(ch) && ch != '$' && ch != ','
            && ch != ' ' && ch != '\t') return false;
    }
    return true;
}

void Compiler::Arguments(std::initializer_list<unsigned> destinations, bool optionalMode, bool color) {
    // Keep arguments on the stack until evaluation has completed. Expressions
    // can themselves call graphics functions that use these same scratch words.
    const bool simple = SimpleArguments(body.substr(position));
    for (auto it = destinations.begin(); it != destinations.end(); ++it) {
        if (it != destinations.begin()) Expect(',');
        Expression();
        if (simple) Instruction(0x22, *it);
        else Emit({0xE5});
    }
    if (optionalMode) {
        const bool mode = Accept(',');
        if (mode && Peek() != ',') Expression();
        else Load(color ? 3 : 1);
        if (!simple && color) Emit({0xE5});
        else Instruction(0x22, 0x15A8);
        if (color) {
            if (Accept(',')) Expression();
            else Instruction(0x2A, 0x1596);
            Instruction(0x22, 0x159A);
        }
        if (!simple && color) { Emit({0xE1}); Instruction(0x22, 0x15A8); }
    }
    if (!simple) {
        for (auto it = destinations.end(); it != destinations.begin();) {
            Emit({0xE1});
            Instruction(0x22, *--it);
        }
    }
}

void Compiler::IndirectCall() {
    const auto resume = Placeholder(0x01);
    Emit({0xC5, 0xE9});  // LD BC,return / PUSH BC / JP (HL)
    LocalPatch(resume, Address());
}

void Compiler::LiteralAddress(unsigned terminator) {
    Expect('"');
    const auto end = body.find('"', position);
    if (end == body.npos) Error("unterminated string");
    const auto size = end - position + 1;
    const auto skip = size > 127 ? Placeholder(0xC3) : 0;
    if (!skip) {
        Emit({0x18, static_cast<unsigned>(size)});
        LocalPatch(code.size() - 1, Address() + static_cast<unsigned>(size), true);
    }
    const auto data = Address();
    for (; position < end; ++position) Emit({Byte(body, position)});
    ++position;
    Emit({terminator});
    if (skip) LocalPatch(skip, Address());
    Load(data); LocalPatch(code.size() - 2, data);
}

void Compiler::Clear() {
    const auto start = Placeholder(0x21);
    const auto end = Placeholder(0x11);
    clearCounts.push_back(Placeholder(0x01));
    Emit({0xAF, 0x77, 0xED, 0xB0});  // Seed a zero byte, propagate it with LDIR.
    clearRanges.emplace_back(start, end);
}

int Precedence(int op) {
    if (op >= Token(0x80) && op <= Token(0x87)) return 1;
    if (op >= Token(0x88) && op <= Token(0x8A)) return 2;
    if (op >= Token(0x8B) && op <= Token(0x8E)) return 3;
    return 0;
}

std::optional<unsigned> Compiler::Immediate(size_t start, size_t references) const {
    // An ADRS operand has the same opcode as a literal, but carries a fixup.
    if (variableReferences != references || code.size() != start + 3 || Byte(code, start) != 0x21) {
        return std::nullopt;
    }
    return Byte(code, start + 1) | (Byte(code, start + 2) << 8);
}

std::optional<unsigned> Compiler::LoopOperand(const std::string& slot) {
    const auto start = code.size();
    const auto references = variableReferences;
    Expression();
    // Explicit CLR also clears the loop's stored limit and step.
    const auto value = hasExplicitClear ? std::nullopt : Immediate(start, references);
    if (value) code.resize(start);
    else Variable(0x22, slot);
    return value;
}

std::optional<unsigned> Fold(int op, unsigned left, unsigned right) {
    const int signedLeft = static_cast<int>(left) - (left >= 0x8000 ? 65536 : 0);
    const int signedRight = static_cast<int>(right) - (right >= 0x8000 ? 65536 : 0);
    switch (op) {
    case Token(0x89): return (left + right) & 0xFFFF;
    case Token(0x8A): return (left - right) & 0xFFFF;
    case Token(0x8B): return (left * right) & 0xFFFF;
    case Token(0x88): return left | right;
    case Token(0x8D): return left & right;
    case Token(0x8E): return left ^ right;
    case Token(0x80): case Token(0x81): return signedLeft <= signedRight;
    case Token(0x82): case Token(0x83): return signedLeft >= signedRight;
    case Token(0x84): return left == right;
    case Token(0x85): return left != right;
    case Token(0x86): return signedLeft < signedRight;
    case Token(0x87): return signedLeft > signedRight;
    default: return std::nullopt;  // Keep the runtime's division semantics.
    }
}

unsigned Compiler::Expression(int minimum, bool printItem, bool condition) {
    const auto start = code.size();
    const auto startReferences = variableReferences;
    Atom();
    int op = Peek();
    while (Precedence(op) >= minimum) {
        if (printItem && op == Token(0x8C)) break;
        Accept(op);
        const auto left = Immediate(start, startReferences);
        const auto push = code.size();
        const auto rightReferences = variableReferences;
        Emit({0xE5});  // PUSH HL
        Expression(Precedence(op) + 1, printItem);
        const auto right = Immediate(push + 1, rightReferences);
        if (left && right) {
            if (const auto value = Fold(op, *left, *right)) {
                code.resize(start);
                Load(*value);
                op = Peek();
                continue;
            }
        }
        if (independent && right && op==Token(0x8C) && *right>=1 && *right<=16384
            && ((*right & (*right-1))==0)) {
            code.resize(push);
            if(*right>1) {
                unsigned shift=0;for(auto divisor=*right;divisor>1;divisor>>=1)++shift;
                Emit({0x3E,shift}); Call(0x1572);
            }
            op=Peek();continue;
        }
        if (right && (op == Token(0x89) || op == Token(0x8A)) &&
            (*right <= 3 || *right >= 0xFFFD)) {
            const int delta = (*right <= 3 ? static_cast<int>(*right) : static_cast<int>(*right) - 65536)
                * (op == Token(0x89) ? 1 : -1);
            code.resize(push);
            for (int n = 0; n < (delta < 0 ? -delta : delta); ++n) Emit({delta < 0 ? 0x2Bu : 0x23u});
            op = Peek();
            continue;
        }
        if (right && op == Token(0x8A)) {
            code.resize(push);
            Instruction(0x11, (0x10000 - *right) & 0xFFFF);
            Emit({0x19});
            op = Peek();
            continue;
        }
        if (right && op == Token(0x8B)
            && (*right == 0 || *right == 3 || *right == 5 || *right == 9 || *right == 10
                || *right == 256 || (*right <= 64 && (*right & (*right - 1)) == 0))) {
            code.resize(push);
            if (*right == 0) Load(0);
            else if (*right == 256) Emit({0x65, 0x2E, 0});  // H=L, L=0.
            else {
                const auto addsOriginal = *right == 3 || *right == 5 || *right == 9 || *right == 10;
                if (*right == 10) Emit({0x29});
                if (addsOriginal) Emit({0x5D, 0x54});  // DE=HL.
                for (unsigned factor = *right == 10 ? 5 : *right; factor > 1; factor >>= 1) Emit({0x29});
                if (addsOriginal) Emit({0x19});
            }
            op = Peek();
            continue;
        }
        if (right && (op == Token(0x88) || op == Token(0x8D) || op == Token(0x8E))) {
            std::vector<unsigned> bytes;
            for (unsigned half = 0; half < 2; ++half) {
                const unsigned value = (*right >> (half * 8)) & 255;
                const unsigned load = half ? 0x7C : 0x7D, store = half ? 0x67 : 0x6F;
                if ((op == Token(0x8D) && value == 255) || (op != Token(0x8D) && value == 0)) continue;
                if ((op == Token(0x8D) && value == 0) || (op == Token(0x88) && value == 255)) {
                    bytes.push_back(half ? 0x26 : 0x2E); bytes.push_back(value);
                } else {
                    bytes.push_back(load);
                    if (op == Token(0x8E) && value == 255) bytes.push_back(0x2F);
                    else { bytes.push_back(op == Token(0x8D) ? 0xE6 : op == Token(0x88) ? 0xF6 : 0xEE); bytes.push_back(value); }
                    bytes.push_back(store);
                }
            }
            if (bytes.size() <= 6) {
                code.resize(push);
                for (auto byte : bytes) Emit({byte});
                op = Peek(); continue;
            }
        }
        const bool finalTest = condition && Precedence(op) == 1 && Precedence(Peek()) == 0;
        if (finalTest && right && (op == Token(0x84) || op == Token(0x85))) {
            if (*right < 256 || (*right & 255) == 0) {
                code.resize(push);
                if (*right == 0) TestHl();
                else if (*right < 256) Emit({0x7D, 0xEE, *right, 0xB4});
                else Emit({0x7C, 0xEE, *right >> 8, 0xB5});
                return op == Token(0x84) ? 0xC2 : 0xCA;
            }
        }
        if (finalTest && right == std::optional<unsigned>{0}
            && (op == Token(0x86) || op == Token(0x82) || op == Token(0x83))) {
            code.resize(push);
            Emit({0x7C, 0xB7});  // Sign of H decides signed <0 / >=0.
            return op == Token(0x86) ? 0xF2 : 0xFA;  // False: JP P / JP M.
        }
        RightOperand(push, right);
        if (finalTest) return Compare(op);
        Binary(op);
        op = Peek();
    }
    return 0;
}

void Compiler::RightOperand(size_t push, std::optional<unsigned> immediate) {
    if (immediate) {
        code.resize(push);
        Instruction(0x11, *immediate);
    } else if (code.size() == push + 4 && Byte(code, push + 1) == 0x2A) {
        // Replace PUSH HL / LD HL,(nn) with LD DE,(nn), retaining the fixup offset.
        code[push] = static_cast<char>(0xED);
        code[push + 1] = 0x5B;
    } else {
        Emit({0xEB, 0xE1});  // Right in DE, left in HL.
    }
}

std::optional<unsigned> Compiler::Pair() {
    Expression();
    Expect(',');
    const auto push = code.size();
    const auto references = variableReferences;
    Emit({0xE5});
    Expression();
    const auto immediate = Immediate(push + 1, references);
    RightOperand(push, immediate);
    return immediate;
}

void Compiler::CompareSigned(bool reverse) {
    if (reverse) Emit({0xEB});
    // Bias both high bytes to make carry reflect signed ordering.
    Emit({0x7C, 0xEE, 0x80, 0x67, 0x7A, 0xEE, 0x80, 0x57, 0xB7, 0xED, 0x52});
}

unsigned Compiler::Compare(int op) {
    switch (op) {
    case Token(0x84): case Token(0x85):
        Emit({0xB7, 0xED, 0x52});
        return op == Token(0x84) ? 0xC2 : 0xCA;  // JP NZ / JP Z
    case Token(0x80): case Token(0x81):
        CompareSigned(true);
        return 0xDA;  // False if right < left.
    case Token(0x87):
        CompareSigned(true);
        return 0xD2;
    default:
        CompareSigned(false);
        return op == Token(0x86) ? 0xD2 : 0xDA;
    }
}

// Only products of pure scalar comparisons may skip later evaluation.
// Calls, indirect reads, division and non-boolean factors retain eager semantics.
std::optional<unsigned> Compiler::ProductCondition() {
    if (!independent) return std::nullopt;
    const auto originalBody = body;
    size_t cursor = position;
    std::vector<std::pair<size_t, size_t>> factors;
    const auto space = [&] { while (cursor < body.size() && (body[cursor]==' ' || body[cursor]=='\t')) ++cursor; };
    for (;;) {
        space();
        if (cursor == body.size() || body[cursor++] != '(') return std::nullopt;
        const auto begin = cursor;
        int depth = 0;
        unsigned comparisons = 0;
        bool identifier = false;
        while (cursor < body.size()) {
            const auto ch = Byte(body, cursor++);
            if (ch == ')') {
                if (!depth) break;
                --depth; identifier = false;
            } else if (ch == '(') {
                if (identifier) return std::nullopt;  // Array access.
                ++depth;
            } else if (ch == 0x80) {
                if (cursor == body.size()) return std::nullopt;
                const auto token = Byte(body, cursor++);
                if (token < 0x80 || token > 0x8E || token == 0x8C) return std::nullopt;
                if (token <= 0x87) {
                    if (depth || ++comparisons != 1) return std::nullopt;
                }
                identifier = false;
            } else if (Letter(ch) || Digit(ch)) identifier = true;
            else if (ch == '$') identifier = false;
            else if (ch != ' ' && ch != '\t') return std::nullopt;
        }
        if (cursor > body.size() || !cursor || body[cursor-1] != ')' || depth || comparisons != 1)
            return std::nullopt;
        factors.emplace_back(begin, cursor-begin-1);
        space();
        if (cursor+1 < body.size() && Byte(body,cursor)==0x80 && Byte(body,cursor+1)==0x8B) {
            cursor+=2; continue;
        }
        // A following operator changes the value of the whole expression.
        const auto next = cursor == body.size() ? -1 : Byte(body,cursor)==0x80 && cursor+1<body.size()
            ? Token(Byte(body,cursor+1)) : static_cast<int>(Byte(body,cursor));
        if (Precedence(next) || next==')' || next==']') return std::nullopt;
        break;
    }
    if (factors.size()<2) return std::nullopt;
    unsigned branch=0;
    for (size_t i=0;i<factors.size();++i) {
        body=originalBody.substr(factors[i].first,factors[i].second); position=0;
        branch=Condition();
        if (Peek()!=-1) Error("internal comparison-product parse mismatch");
        if (i+1<factors.size()) lineEnds.push_back(Placeholder(branch));
    }
    body=originalBody; position=cursor;
    return branch;
}

unsigned Compiler::Condition() {
    if (const auto branch = Expression(1, false, true)) return branch;
    TestHl();
    return 0xCA;
}

void Compiler::Binary(int op) {
    switch (op) {
    case Token(0x89): Emit({0x19}); return;                      // ADD HL,DE
    case Token(0x8A): Emit({0xB7, 0xED, 0x52}); return;          // SBC HL,DE
    case Token(0x8B): Call(0x1687); return;                      // WICS multiply
    case Token(0x8C): Call(0x1631); return;                      // WICS signed quotient
    case Token(0x88): Emit({0x7C, 0xB2, 0x67, 0x7D, 0xB3, 0x6F}); return;
    case Token(0x8D): Emit({0x7C, 0xA2, 0x67, 0x7D, 0xA3, 0x6F}); return;
    case Token(0x8E): Emit({0x7C, 0xAA, 0x67, 0x7D, 0xAB, 0x6F}); return;
    }
    CompareSigned(false);
    Load(0);  // LD preserves comparison flags.
    switch (op) {
    case Token(0x80): case Token(0x81): Emit({0x38, 0x02, 0x20, 0x01}); break;
    case Token(0x82): case Token(0x83): Emit({0x38, 0x01}); break;
    case Token(0x84): Emit({0x20, 0x01}); break;
    case Token(0x85): Emit({0x28, 0x01}); break;
    case Token(0x86): Emit({0x30, 0x01}); break;
    case Token(0x87): Emit({0x38, 0x03, 0x28, 0x01}); break;
    }
    Emit({0x23});  // INC HL produces true (1).
}

void Compiler::Print() {
    while (Peek() != -1 && Peek() != ':') {
        if (Accept(',')) continue;
        if (Accept(Token(0x8C))) { Call(0x1509); continue; }  // PRINT /
        if (Accept('"')) {
            const auto end = body.find('"', position);
            if (end == body.npos) Error("unterminated PRINT string");
            Call(0x151E);
            for (; position < end; ++position) Emit({Byte(body, position)});
            ++position;
            Emit({0});
            continue;
        }
        if (Accept('&')) { Expression(1, true); Call(0x150C); continue; }
        if (Accept('!')) { Expression(1, true); Call(0x151B); continue; }
        if (Accept('%')) { Expression(1, true); Emit({0x7D, 0x32, 0xA4, 0x15}); continue; }
        if (Accept('#')) {
            const auto width = Number(10, 4);
            if (width != 2 && width != 4) Error("PRINT expects #2 or #4");
            Expression(1, true);
            if (width == 2) { Emit({0x7D}); Monitor(0x1A); }
            else Monitor(0x19);
            continue;
        }
        const bool unsignedPrint = Accept(Token(0x89));
        // Slash at PRINT item boundaries means newline. A division used as
        // part of a PRINT item must be parenthesized.
        Expression(1, true);
        Call(unsignedPrint ? 0x1512 : 0x150F);
    }
}

// Reuse is confined to two adjacent, fully parsed assignments on one line.
// No cached value or pointer survives a call, an indirect write, or a label.
bool Compiler::AdjacentAssignments() {
    if (!independent || !Letter(Peek())) return false;
    struct Assignment { std::string destination, base, index; bool array{}, word{}; int delta{}; };
    size_t cursor=position;
    const auto space=[&] { while(cursor<body.size() && (body[cursor]==' ' || body[cursor]=='\t')) ++cursor; };
    const auto name=[&](std::string& result) {
        space(); if(cursor==body.size() || !Letter(Byte(body,cursor))) return false;
        const auto begin=cursor++;
        while(cursor<body.size() && (Letter(Byte(body,cursor)) || Digit(Byte(body,cursor)))) ++cursor;
        result=std::string(body.substr(begin,cursor-begin)); return true;
    };
    const auto token=[&](unsigned value) {
        space(); if(cursor+1>=body.size() || Byte(body,cursor)!=0x80 || Byte(body,cursor+1)!=value) return false;
        cursor+=2; return true;
    };
    const auto delta=[&](int& result) {
        space(); int sign=1;
        if(token(0x89)) sign=1;
        else if(token(0x8A)) sign=-1;
        else return true;
        space(); if(cursor==body.size() || !Digit(Byte(body,cursor))) return false;
        unsigned value=0;
        while(cursor<body.size() && Digit(Byte(body,cursor))) {
            value=value*10+Byte(body,cursor++)-'0'; if(value>3) return false;
        }
        result=sign*static_cast<int>(value); return true;
    };
    const auto assignment=[&](Assignment& item) {
        if(!name(item.destination) || !token(0x84) || !name(item.base)) return false;
        space();
        if(cursor<body.size() && (body[cursor]=='(' || body[cursor]=='[')) {
            item.array=true; item.word=body[cursor++]=='(';
            if(!name(item.index) || !delta(item.delta)) return false;
            space(); if(cursor==body.size() || body[cursor++]!=(item.word?')':']')) return false;
        } else if(!delta(item.delta)) return false;
        space(); return cursor==body.size() || body[cursor]==':';
    };
    Assignment first,second;
    if(!assignment(first) || cursor==body.size() || body[cursor++]!=':' || !assignment(second)) return false;
    if(first.base!=second.base || first.array!=second.array || first.destination==first.base) return false;
    if(first.array && (first.word!=second.word || first.index!=second.index
        || second.delta!=first.delta+1 || first.destination==first.index)) return false;
    const auto adjust=[&](int amount) {
        if(amount>=-3 && amount<=3) {
            for(int i=0;i<(amount<0?-amount:amount);++i) Emit({amount<0?0x2Bu:0x23u});
        } else { Instruction(0x11,static_cast<unsigned>(amount)&65535); Emit({0x19}); }
    };
    if(first.array) {
        // Evaluate the first address with the normal parser, preserving all fixups.
        const auto savedBody=body;
        std::string sub=first.base+(first.word?"(":"[")+first.index;
        if(first.delta) {
            sub+=static_cast<char>(0x80);sub+=static_cast<char>(first.delta<0?0x8A:0x89);
            sub+=std::to_string(first.delta<0?-first.delta:first.delta);
        }
        sub+=first.word?')':']';
        body=sub;position=first.base.size();
        Index(first.base);
        body=savedBody;
        const auto readStore=[&](const std::string& destination) {
            Emit({0x5E});  // E=(HL); preserve the address in HL.
            if(first.word) Emit({0x23,0x56});
            else Emit({0x16,0});
            Emit({0xED}); Variable(0x53,destination);  // LD (nn),DE.
        };
        readStore(first.destination);
        Emit({0x23});
        readStore(second.destination);
        cachedVariable.clear();
    } else {
        if(code.size()!=cachedAt || first.base!=cachedVariable) Variable(0x2A,first.base);
        adjust(first.delta); Variable(0x22,first.destination);
        adjust(second.delta-first.delta); Variable(0x22,second.destination);
        cachedVariable=second.destination;cachedAt=code.size();
    }
    for(auto& loop:loops) if(loop.variable==first.destination || loop.variable==second.destination) loop.writesVariable=true;
    position=cursor;
    return true;
}

void Compiler::Statement() {
    if (AdjacentAssignments()) return;
    if (!Letter(Peek())) cachedVariable.clear();
    if (Accept('!')) {
        Expect('(');
        // Inline bytes execute in place. V.name is a relocated little-endian
        // address, not a separate opcode or a value load.
        while (!Accept(')')) {
            if (Accept('V')) {
                Expect('.');
                const auto name = Name();
                const auto offset = code.size();
                variables[name].push_back(offset);
                inlineVariableOperands.push_back(offset);
                ++variableReferences;
                Emit({0, 0});
            } else {
                Emit({Number(16, 255)});
            }
        }
        // Arbitrary inline code can write variables and invalidate FOR proofs.
        for (auto& loop : loops) loop.writesVariable = true;
        cachedVariable.clear();
        return;
    }
    switch (Peek()) {
    case Token(0x2D): Expect(Token(0x2D)); Clear(); return;
    case Token(0x3A): case Token(0x4A): position = body.size(); return;
    case Token(0x3B): Accept(Token(0x3B)); Print(); return;
    case Token(0x3C):
        Expect(Token(0x3C));
        do { const auto name = Name(); Call(0x1521); Variable(0x22, name); } while (Accept(','));
        return;
    case Token(0x37): case Token(0x38): {
        const bool subroutine = Accept(Token(0x38));
        if (!subroutine) Expect(Token(0x37));
        const auto target = Number(10, 65535);
        branches[target].push_back({Placeholder(subroutine ? 0xCD : 0xC3), line});
        return;
    }
    case Token(0x36): {
        Expect(Token(0x36)); Expression();
        const bool subroutine = Accept(Token(0x38));
        if (!subroutine) Expect(Token(0x37));
        std::vector<size_t> done;
        do {
            const auto target = Number(10, 65535);
            Emit({0x2B}); TestHl();
            if (subroutine) {
                Emit({0x20, 0x06});  // JR NZ over CALL and JP.
                LocalPatch(code.size() - 1, Address() + 6, true);
                branches[target].push_back({Placeholder(0xCD), line});
                done.push_back(Placeholder(0xC3));
            } else {
                branches[target].push_back({Placeholder(0xCA), line});
            }
        } while (Accept(','));
        for (const auto offset : done) LocalPatch(offset, Address());
        return;
    }
    case Token(0x39): Expect(Token(0x39)); Emit({0xC9}); return;
    case Token(0x3E): {
        Expect(Token(0x3E));
        Call(0x151E);
        const auto message = "\rBreak in " + std::to_string(line) + "\r";
        for (unsigned char ch : message) Emit({ch});
        Emit({0});
        Instruction(0xC3, 0x1506);
        return;
    }
    case Token(0x3F): case Token(0x40):
        position += 2; Instruction(0xC3, 0x1506); return;
    case Token(0x41): Expect(Token(0x41)); Instruction(0xC3, 0); return;
    case Token(0x42): Expect(Token(0x42)); Expression(); IndirectCall(); return;
    case Token(0x43):
        Expect(Token(0x43));
        do {
            Expression();
            Emit({0xFD, 0x2B, 0xFD, 0x74, 0, 0xFD, 0x2B, 0xFD, 0x75, 0});
            Emit({0xFD, 0x7C, 0xFE, 0});
            pushLimits.push_back(code.size() - 1);
            Instruction(0xDA, 0x1506);
        } while (Accept(','));
        return;
    case Token(0x44):
        Expect(Token(0x44));
        do {
            const auto name = Name();
            Emit({0xFD, 0x7E, 0, 0xFD, 0x23, 0xFD, 0x66, 0, 0x6F, 0xFD, 0x23});
            Emit({0xFD, 0x7C, 0xFE, 0});
            popLimits.push_back(code.size() - 1);
            Instruction(0xD2, 0x1506);
            Variable(0x22, name);
        } while (Accept(','));
        return;
    case Token(0x30): {
        Expect(Token(0x30));
        const auto product = ProductCondition();
        const auto branch = product ? *product : Condition();
        Accept(Token(0x31));
        if (Peek() == -1) Error("IF requires a statement");
        const auto consequent = position;
        const bool gotoLine = Accept(Token(0x37));
        if (gotoLine || Accept(Token(0x38))) {
            const auto target = Number(10, 65535);
            if (Peek() == -1) {
                const auto taken = branch ^ 0x08;
                branches[target].push_back({Placeholder(taken + (gotoLine ? 0 : 2)), line});
                return;
            }
        } else if (Accept(Token(0x39)) && Peek() == -1) {
            Emit({(branch ^ 0x08) - 2});
            return;
        }
        position = consequent;
        lineEnds.push_back(Placeholder(branch));
        return;
    }
    case Token(0x32): {
        Expect(Token(0x32));
        const auto variable = Name();
        const auto label = std::to_string(nextLoop++);
        ForLoop loop;
        loop.variable = variable;
        for (auto& outer : loops) if (outer.variable == variable) outer.writesVariable = true;
        loop.limitSlot = "@" + label + "L";
        Expect(Token(0x84));
        const auto initialStart = code.size(), initialReferences = variableReferences;
        Expression(); loop.initial = Immediate(initialStart, initialReferences);
        Variable(0x22, variable);
        Expect(Token(0x4E)); loop.limit = LoopOperand(loop.limitSlot);
        if (Accept(Token(0x4F))) {
            loop.stepSlot = "@" + label + "S";
            loop.step = LoopOperand(loop.stepSlot);
        }
        loop.start = Address();
        loops.push_back(std::move(loop));
        return;
    }
    case Token(0x33): {
        Expect(Token(0x33));
        if (loops.empty()) Error("NEXT without FOR");
        const auto& loop = loops.back();
        if (Letter(Peek()) && Name() != loop.variable) Error("NEXT variable differs from FOR");
        Variable(0x2A, loop.variable);
        if (loop.step && *loop.step <= 3) {
            for (unsigned i = 0; i < *loop.step; ++i) Emit({0x23});
        } else if (loop.step && *loop.step >= 0xFFFD) {
            for (unsigned i = 0; i < 0x10000 - *loop.step; ++i) Emit({0x2B});
        } else {
            if (loop.step) Instruction(0x11, *loop.step);
            else {
                Emit({0xED});
                Variable(0x5B, loop.stepSlot);  // LD DE,(nn)
                Emit({0x4A});  // Keep the STEP sign in C across the bound load.
            }
            Emit({0x19});
        }
        Variable(0x22, loop.variable);
        if (loop.limit && loop.step) {
            const bool descending = (*loop.step & 0x8000) != 0;
            const unsigned bound = (*loop.limit + (descending ? 0 : 1)) & 0xFFFF;
            const int step = static_cast<int>(*loop.step) - (descending ? 65536 : 0);
            const bool nonnegative = allowRangeProof && !loop.writesVariable && loop.initial && *loop.initial < 0x8000 && *loop.limit < 0x8000
                && (descending ? static_cast<int>(std::min(*loop.initial, *loop.limit)) + step >= 0
                    : static_cast<int>(std::max(*loop.initial, *loop.limit)) + step <= 32767);
            if (nonnegative) {
                const bool byteRange = std::max(*loop.initial, *loop.limit) + (descending ? 0 : step) <= 255;
                // Proven bounds permit unsigned byte/word comparisons without
                // changing signed-WICS behavior or relying on overflow flags.
                Emit({0x7D, 0xD6, bound & 255});
                if (!byteRange) Emit({0x7C, 0xDE, bound >> 8});
                LoopBranch(descending ? 0xD2 : 0xDA, loop.start);
            } else if (!descending && *loop.limit == 0x7FFF) LoopBranch(0xC3, loop.start);
            else {
                // Lexicographic signed comparison. The second CP runs only
                // when biased high bytes match; JR NZ preserves carry.
                Emit({0x7C, 0xEE, 0x80, 0xFE, (bound >> 8) ^ 0x80, 0x20, 0x03,
                    0x7D, 0xFE, bound & 255});
                LoopBranch(descending ? 0xD2 : 0xDA, loop.start);
            }
            loops.pop_back(); return;
        }
        Emit({0xEB});
        if (loop.limit) Load(*loop.limit);
        else Variable(0x2A, loop.limitSlot);
        // A negative step reverses the bound comparison. A stored STEP can
        // change inside the loop, so inspect its current sign at NEXT.
        if (loop.step) {
            if (*loop.step & 0x8000) Emit({0xEB});
        } else {
            Emit({0xCB, 0x79, 0x28, 0x01, 0xEB});  // BIT 7,C / JR Z / EX DE,HL
        }
        // Signed subtraction is nonnegative when S == V. Most iterations
        // do not overflow, so use the sign directly on that path.
        Emit({0x7D, 0x93, 0x7C, 0x9A});  // 16-bit signed subtraction flags in A.
        LocalInstruction(0xE2, Address() + 8);  // JP PO to the ordinary sign test.
        LoopBranch(0xFA, loop.start);
        Emit({0x18, 0x03});
        LoopBranch(0xF2, loop.start);
        loops.pop_back();
        return;
    }
    case Token(0x34): Expect(Token(0x34)); repeats.push_back(Address()); return;
    case Token(0x35):
        Expect(Token(0x35));
        if (repeats.empty()) Error("UNTIL without REPEAT");
        LocalInstruction(Condition(), repeats.back()); repeats.pop_back();
        return;
    case Token(0x47): case Token(0x45): {
        const bool port = Accept(Token(0x45));
        if (!port) Expect(Token(0x47));
        const auto value = Pair();
        if (port) Emit({0x4D, 0xED, 0x59});  // OUT (C),E
        else if (value) {
            code.resize(code.size() - 3);  // Drop the immediate load into DE.
            Emit({0x36, *value & 0xFF});
        }
        else Emit({0x73});  // LD (HL),E
        return;
    }
    case Token(0x46):
        Expect(Token(0x46)); Pair();
        Emit({0x63});  // H = row, L = column
        Instruction(0x22, 0x0003);
        return;
    case Token(0x48):
        Expect(Token(0x48)); Expression(); Expect(','); Emit({0xE5}); LiteralAddress(0); Expect(')');
        Emit({0xEB, 0xE1}); Call(0x154E); return;  // STA$
    case Token(0x49):
        Expect(Token(0x49)); Expression(); Emit({0xEB}); Monitor(0); return;  // LINPUT
    case Token(0x51):
        Expect(Token(0x51)); Arguments({0x15AC, 0x15AE, 0x15A8});
        if (machine == Machine::Mz2000) { Instruction(0x2A, 0x1596); Instruction(0x22, 0x159A); }
        Call(0x153C); return;
    case Token(0x52): case Token(0x53): {
        const bool horizontal = Accept(Token(0x52));
        if (!horizontal) Expect(Token(0x53));
        Expression(); Emit({0x7D, 0xFE, horizontal ? 80u : 25u});
        Instruction(0xD2, 0x1506); Instruction(0x32, horizontal ? 3 : 4);
        return;
    }
    case Token(0x54):
        Expect(Token(0x54)); Arguments({0x15AC, 0x15AE}, true, machine == Machine::Mz2000); Call(0x152A); return;
    case Token(0x55):
        Expect(Token(0x55)); Arguments({0x15AC, 0x15AE, 0x15B0, 0x15B2}, true, machine == Machine::Mz2000); Call(0x1533); return;
    case Token(0x56):
        Expect(Token(0x56));
        if (machine == Machine::Mz2000) Arguments({0x15AC, 0x15AE, 0x15B0, 0x15B2, 0x15B4, 0x15BE}, true);
        else Arguments({0x15AC, 0x15AE, 0x15B0, 0x15B2, 0x15B4}, true); Call(0x1539); return;
    case Token(0x57):
        Expect(Token(0x57));
        if (machine == Machine::Mz2000) Arguments({0x15AC, 0x15AE, 0x15B0, 0x15B2, 0x15B4, 0x15BE});
        else Arguments({0x15AC, 0x15AE, 0x15B0, 0x15B2, 0x15B4}); Call(0x1536); return;
    case Token(0x58): {
        Expect(Token(0x58));
        const auto start = code.size(), refs = variableReferences;
        Expression();
        if (independent && Immediate(start, refs) != std::optional<unsigned>{0})
            Error("The new runtime currently supports PRMODE 0 only");
        Emit({0x7D}); Instruction(0x32, 0x36); return;
    }
    case Token(0x59):
        Expect(Token(0x59)); Monitor(0x17); return;  // TS-1000 BELL
    case Token(0x5A): {
        Expect(Token(0x5A));
        if (Peek() == '"') LiteralAddress(0x0D);
        else Expression();
        Emit({0xEB}); Monitor(0x14);  // TS-1000 MUSIC reads from DE.
        return;
    }
    case Token(0x5B):
        Expect(Token(0x5B)); Expression(); Emit({0x7D}); Monitor(0x18); return;
    case Token(0x5C):
        Expect(Token(0x5C)); Pair();
        Emit({0x42, 0x4B}); Monitor(0x13); return;  // Pitch in HL, duration in BC.
    case Token(0x5D):
        Expect(Token(0x5D)); Expression(); Emit({0xEB, 0xAF}); Monitor(0x15); return;
    case Token(0x5E): {
        Expect(Token(0x5E));
        do {
            if (Accept('C')) Call(0x1554);
            else if (Accept('F')) Call(0x155D);
            else if (Accept('I')) {
                Expression(); Call(0x1557);
            } else if (Accept('O')) {
                Expression(); Call(0x155A);
            } else Error("unsupported GRAPH option");
        } while (Accept(',') || Peek() == 'C' || Peek() == 'F' || Peek() == 'I' || Peek() == 'O');
        return;
    }
    case Token(0x5F):
        Expect(Token(0x5F)); Arguments({0x15B0, 0x15B2, 0x15B4}, true, machine == Machine::Mz2000); Call(0x152D); return;
    case Token(0x60):
        Expect(Token(0x60));
        if (machine == Machine::Mz80B) Arguments({0x15AC, 0x15AE});
        else {
            Arguments({0x15AC, 0x15AE, 0x159A});
            unsigned count = 0;
            while (Accept(',')) {
                if (count == 7) Error("PAINT supports at most seven boundary colors");
                Expression(); Emit({0x26, 0xFF}); Instruction(0x22, 0x158E + count++);
            }
            Emit({0x3E, count, 0x32, 0x8D, 0x15});
        }
        Call(0x1560); return;
    }
    if (machine == Machine::Mz2000) {
        if (Accept(Token(0x61))) {
            if (Peek() != ',') { Expression(); Instruction(0x22, 0x1596); }
            if (Accept(',')) { Expression(); Instruction(0x22, 0x1598); }
            Call(0x1563); return;
        }
        if (Peek() == Token(0x62) || Peek() == Token(0x64)) {
            const bool cls = Accept(Token(0x62));
            if (!cls) Expect(Token(0x64));
            if (Peek() == -1 || Peek() == ':') Load(7); else Expression();
            Instruction(0x22, 0x159A); Call(cls ? 0x1566 : 0x156F); return;
        }
        if (Accept(Token(0x63))) {
            Arguments({0x159E, 0x15A0}); Call(0x1569); return;
        }
    }
    if (!Letter(Peek())) Error("unsupported statement");
    const auto variable = Name();
    const int index = Index(variable);
    for (auto& loop : loops) if (index || loop.variable == variable) loop.writesVariable = true;
    const auto push = code.size();
    const auto references = variableReferences;
    if (index != 0) Emit({0xE5});  // Keep the destination across the right-hand side.
    Expect(Token(0x84));
    Expression();
    if (index == 0) {
        Variable(0x22, variable);
        cachedVariable = variable;
        cachedAt = code.size();
    }
    else {
        if (const auto value = Immediate(push + 1, references)) {
            code.resize(push);
            Emit({0x36, *value & 0xFF});
            if (index == 2) Emit({0x23, 0x36, *value >> 8});
        } else {
            RightOperand(push, std::nullopt);
            Emit({0x73});
            if (index == 2) Emit({0x23, 0x72});
        }
        cachedVariable.clear();
    }
}

void Compiler::Run(std::string_view tokenized) {
    // Initialize scalar variables on each start, including a monitor jump
    // back to $1500 after a previous run. The two bounds are fixed up at link time.
    hasExplicitClear = tokenized.substr(HeaderSize).find("\x80\x2D") != std::string_view::npos;
    // Range proofs require structured entry and no indirect writes/calls. This
    // deliberately conservative scan also rejects tokens inside quoted data.
    allowRangeProof = tokenized.substr(HeaderSize).find('!') == std::string_view::npos;
    for (unsigned unsafe : {0x2Du, 0x37u, 0x38u, 0x3Cu, 0x42u, 0x44u, 0x47u,
        0x48u, 0x49u, 0x57u, 0x77u, 0x79u, 0x7Au, 0x7Bu}) {
        const char token[] = {static_cast<char>(0x80), static_cast<char>(unsafe)};
        if (tokenized.substr(HeaderSize).find(std::string_view(token, 2)) != std::string_view::npos)
            allowRangeProof = false;
    }
    Clear();
    for (size_t offset = HeaderSize; offset + 1 < tokenized.size();) {
        const unsigned nextLine = (Byte(tokenized, offset) << 8) | Byte(tokenized, offset + 1);
        if (!addresses.empty() && nextLine <= line) {
            line = nextLine;
            Error("line numbers must be in ascending order without duplicates");
        }
        line = nextLine;
        addresses.emplace(line, Address());
        const auto size = Byte(tokenized, offset + 2) + 2;
        body = tokenized.substr(offset + 3, size - 4);
        position = 0;
        cachedVariable.clear();  // Any numbered line may be a jump target.
        while (Peek() != -1) {
            if (!Accept(':')) Statement();
        }
        for (const auto reference : lineEnds) LocalPatch(reference, Address());
        lineEnds.clear();
        offset += size;
    }
    if (addresses.empty()) Error("no program lines");
    if (!repeats.empty()) Error("REPEAT without UNTIL");
    if (!loops.empty()) Error("FOR without NEXT");
    Instruction(0xC3, 0x1506);  // Same monitor return as original compiled objects.
    for (const auto& [target, references] : branches) {
        const auto destination = addresses.find(target);
        for (const auto& reference : references) {
            if (destination == addresses.end()) {
                line = reference.sourceLine;
                Error("undefined target " + std::to_string(target));
            }
            LocalPatch(reference.offset, destination->second);
        }
    }
    const auto variableStart = Address();
    for (const auto& [name, references] : variables) {
        for (auto offset : references) {
            LocalPatch(offset, Address());
            if (std::find(inlineVariableOperands.begin(), inlineVariableOperands.end(), offset)
                    != inlineVariableOperands.end())
                codeReferences.back().keepAbsolute = true;
        }
        Emit({0, 0});
    }
    for (size_t i = 0; i < clearRanges.size(); ++i) {
        if (!variables.empty()) {
            LocalPatch(clearRanges[i].first, variableStart);
            LocalPatch(clearRanges[i].second, variableStart + 1);
            PutWord(code, clearCounts[i], Address() - variableStart - 1);
        }
    }
    OptimizeLayout();
}

// Only compiler-recorded references participate: inline text and numeric data
// must never be disassembled or guessed to contain relocatable addresses.
void Compiler::OptimizeLayout() {
    std::vector<bool> removed(code.size(), false);
    if (variables.empty()) {
        for (const auto& range : clearRanges)
            for (size_t i = range.first - 1; i < range.second + 9; ++i) removed[i] = true;
    }
    const auto relativeOpcode = [](unsigned opcode) -> unsigned {
        switch (opcode) {
        case 0xC3: return 0x18;
        case 0xC2: return 0x20;
        case 0xCA: return 0x28;
        case 0xD2: return 0x30;
        case 0xDA: return 0x38;
        default: return 0;  // CALL, JP PO/P/M have no JR equivalent.
        }
    };
    std::vector<size_t> mapped(code.size() + 1);
    const auto mapLayout = [&] {
        size_t next = 0;
        for (size_t i = 0; i < code.size(); ++i) {
            mapped[i] = next;
            if (!removed[i]) ++next;
        }
        mapped.back() = next;
    };
    bool changed;
    do {
        changed = false;
        mapLayout();
        for (auto& ref : codeReferences) {
            if (ref.relative || ref.shortened || ref.keepAbsolute || !relativeOpcode(Byte(code, ref.offset - 1))) continue;
            const size_t target = ref.target - origin;
            const auto delta = static_cast<int>(mapped.at(target))
                - static_cast<int>(mapped[ref.offset - 1] + 2) - (target > ref.offset ? 1 : 0);
            if (delta >= -128 && delta <= 127) {
                ref.shortened = true;
                removed[ref.offset + 1] = true;
                changed = true;
            }
        }
    } while (changed);
    mapLayout();
    std::string result;
    result.reserve(mapped.back());
    for (size_t i = 0; i < code.size(); ++i) if (!removed[i]) result += code[i];
    for (const auto& ref : codeReferences) {
        const auto operand = mapped[ref.offset];
        const auto target = mapped.at(ref.target - origin);
        if (ref.relative || ref.shortened) {
            const auto delta = static_cast<int>(target) - static_cast<int>(operand + 1);
            if (delta < -128 || delta > 127) Error("internal relative branch out of range");
            if (ref.shortened) result[operand - 1] = static_cast<char>(relativeOpcode(Byte(code, ref.offset - 1)));
            result[operand] = static_cast<char>(delta & 255);
        } else PutWord(result, operand, origin + static_cast<unsigned>(target));
    }
    for (auto& offset : pushLimits) offset = mapped[offset];
    for (auto& offset : popLimits) offset = mapped[offset];
    code = std::move(result);
}

void CheckRuntime(std::string_view runtime, Machine machine = Machine::Mz80B) {
    if (machine == Machine::Mz2000) {
        if (runtime.size() != 0x1200 || runtime.substr(0, 3) != "\xC3\xF2\x16"
            || runtime.substr(0x1F2, 14) != std::string_view("\xAF\x32\x36\x00\x31\xFC\x22\xFD\x21\xFE\x26\xC3\x00\x27", 14))
            throw std::invalid_argument("Unrecognized Color WICS runtime.");
        return;
    }
    constexpr std::string_view startup{"\xAF\x32\x36\x00\x31\xFC\x1F\xFD\x21\xFE\x23\xC3\x00\x24", 14};
    if (runtime.size() != RuntimeSize || runtime.substr(0, 3) != "\xC3\xF3\x16"
        || runtime.substr(0x1F3, startup.size()) != startup) {
        throw std::invalid_argument("Unrecognized WICS 80B runtime entry points.");
    }
}

void Compiler::PatchValueStack(std::string& image) {
    if (independent) {
        const auto bottom = (Address() + 255) & ~255u;
        const auto top = bottom + ValueStackSize;
        PutWord(image, StandaloneStackOperand(machine, hosted) - LoadAddress, top - 2);
        PutWord(image, StandaloneEntryOperand(machine, hosted) - LoadAddress, origin);
        if (hosted) {
            const auto limit = machine == Machine::Mz2000 ? 0xC000u : RamLimit;
            if (bottom + 0x1200 > limit) Error("TS-hosted code and private stacks/paint workspace exceed RAM");
            PutWord(image, HostedCpuStackOperand(machine) - LoadAddress, bottom + 0x800);
            PutWord(image, HostedPaintBaseOperand(machine) - LoadAddress, bottom + 0x800);
            PutWord(image, HostedPaintWrapOperand(machine) - LoadAddress, bottom + 0x800);
            image[HostedPaintEndHighOperand(machine) - LoadAddress] = static_cast<char>((bottom + 0x1200) >> 8);
        }
        for (auto offset : pushLimits) code[offset] = static_cast<char>(bottom >> 8);
        for (auto offset : popLimits) code[offset] = static_cast<char>(top >> 8);
        return;
    }
    const bool color = machine == Machine::Mz2000;
    if (runtime.substr(0x16D7 - LoadAddress, 5) != (color ? "\xFD\x21\xFE\x26\xC9" : "\xFD\x21\xFE\x23\xC9")
        || runtime.substr(0x1620 - LoadAddress, 3) != (color ? "\xFE\x23\xD0" : "\xFE\x20\xD0")) {
        throw std::invalid_argument("Unrecognized WICS 80B value stack routines.");
    }
    // Page alignment keeps the original IYH-only stack boundary checks.
    const auto bottom = (Address() + 0xFF) & ~0xFFu;
    const auto top = bottom + ValueStackSize;
    PutWord(image, 0x16D9 - LoadAddress, top - 2);  // Runtime stack reset.
    PutWord(image, (color ? 0x16FB : 0x16FC) - LoadAddress, top - 2);  // Startup LD IY,nn.
    PutWord(image, (color ? 0x16FE : 0x16FF) - LoadAddress, origin);
    image[0x1621 - LoadAddress] = static_cast<char>(bottom >> 8);
    for (auto offset : pushLimits) {
        code[offset] = static_cast<char>(bottom >> 8);
    }
    for (auto offset : popLimits) {
        code[offset] = static_cast<char>(top >> 8);
    }
}

std::string MakeTape(std::wstring_view tapeName, std::string_view runtime,
    std::string_view object) {
    auto result = EncodeMztSource({}, tapeName);
    result.resize(HeaderSize);
    result[0] = 1;
    PutWord(result, 0x12, static_cast<unsigned>(runtime.size() + object.size()));
    PutWord(result, 0x14, LoadAddress);
    PutWord(result, 0x16, LoadAddress);
    result += runtime;
    result += object;
    return result;
}

}

std::string CompileOptimized(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime, Machine machine) {
    CheckRuntime(runtime, machine);
    const unsigned origin = machine == Machine::Mz2000 ? 0x2300 : WindowsCodeAddress;
    auto image = std::string(runtime.substr(0, origin - LoadAddress));
    Compiler compiler(runtime, machine);
    const auto tokenized = EncodeMztSource(source, tapeName, machine);
    compiler.Run(tokenized);
    compiler.PatchValueStack(image);
    return MakeTape(tapeName, image, compiler.Object());
}

std::string Compile80B(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime) {
    return CompileOptimized(source, tapeName, runtime, Machine::Mz80B);
}

std::string Compile2000(std::wstring_view source, std::wstring_view tapeName,
    std::string_view runtime) {
    return CompileOptimized(source, tapeName, runtime, Machine::Mz2000);
}

std::string CompileTsHosted(std::wstring_view source, std::wstring_view tapeName, Machine machine) {
    auto image = std::string(StandaloneRuntime(machine, true));
    image.resize((image.size() + 15) & ~size_t{15}, 0);
    Compiler compiler(image, machine, true, true);
    compiler.Run(EncodeMztSource(source, tapeName, machine));
    compiler.PatchValueStack(image);
    return MakeTape(tapeName, image, compiler.Object());
}

std::string CompileStandalone(std::wstring_view source, std::wstring_view tapeName, Machine machine) {
    auto image = std::string(StandaloneRuntime(machine));
    image.resize((image.size() + 15) & ~size_t{15}, 0);
    Compiler compiler(image, machine, true);
    compiler.Run(EncodeMztSource(source, tapeName, machine));
    compiler.PatchValueStack(image);
    image += compiler.Object();
    if (image.size() + 15 > 0xFFFF)
        throw std::invalid_argument("Independent image exceeds the 65535-byte MZT payload limit.");
    // SD/IPLSelector entry at $0000 (not the standard cassette IPL path).
    // Pack after a 15-byte loader and relocate backwards to $1500 (may overlap).
    std::string loader("\xF3\x21\0\0\x11\0\0\x01\0\0\xED\xB8\xC3\0\x15", 15);
    PutWord(loader, 2, static_cast<unsigned>(loader.size() + image.size() - 1));
    PutWord(loader, 5, LoadAddress + static_cast<unsigned>(image.size()) - 1);
    PutWord(loader, 8, static_cast<unsigned>(image.size()));
    auto result = MakeTape(tapeName, loader, image);
    PutWord(result, 0x14, 0);
    PutWord(result, 0x16, 0);
    return result;
}

std::string Make80BObject(std::wstring_view tapeName, std::string_view runtime,
    std::string_view object) {
    CheckRuntime(runtime);
    if (object.empty() || object.size() > RamLimit - CodeAddress) {
        throw std::invalid_argument("Invalid MZ-80B object size.");
    }
    return MakeTape(tapeName, runtime, object);
}

}
