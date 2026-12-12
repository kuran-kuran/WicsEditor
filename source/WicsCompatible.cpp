#include "WicsCompatible.h"
#include "WicsCompiler.h"
#include "WicsMzt.h"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace wics {
namespace {


constexpr unsigned Limit = 0xD000;
constexpr size_t Header = 128;
constexpr int Token(int code) { return 0x100 + code; }
bool Digit(int ch) { return ch >= '0' && ch <= '9'; }
bool Letter(int ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'); }
unsigned Byte(std::string_view bytes, size_t pos) {
    return static_cast<unsigned char>(bytes[pos]);
}

enum class Kind { Constant, Variable, ByteIndex, WordIndex, Unary, Binary, Function };
struct Expr {
    Kind kind;
    unsigned value;
    std::unique_ptr<Expr> left, right, third;
    std::string text;
};
using Node = std::unique_ptr<Expr>;
Node Make(Kind kind, unsigned value, Node left = {}, Node right = {}) {
    return std::make_unique<Expr>(Expr{kind, value, std::move(left), std::move(right)});
}

struct Fixup {
    size_t offset;
    unsigned index;
    unsigned sourceLine;
};

class CompatibleCompiler {
public:
    explicit CompatibleCompiler(Machine target = Machine::Mz80B, unsigned passes = 2)
        : machine(target), fourPass(passes == 4) {}
    std::string Compile(std::string_view text);

private:
    Machine machine;
    bool fourPass;
    unsigned Origin() const { return machine == Machine::Mz2000 ? 0x2700 : 0x2400; }
    std::string code;
    std::string_view body;
    size_t position{};
    unsigned line{};
    std::map<unsigned, unsigned> lines;
    std::map<std::string, unsigned> variables;
    unsigned slots{};
    unsigned repeats{};
    int cachedVariable{-1};
    struct Loop { unsigned variable, limit, step, start; bool explicitStep, constantLimit; };
    std::vector<Loop> loops;
    std::vector<Fixup> variableFixups, branchFixups;
    struct CodeReference { size_t offset, target; bool relative; };
    std::vector<CodeReference> codeReferences;

    [[noreturn]] void Error(const char* message) const {
        throw std::invalid_argument("WICS " + std::to_string(line) + ": " + message);
    }
    unsigned Address() const { return Origin() + static_cast<unsigned>(code.size()); }
    void Emit(std::initializer_list<unsigned> bytes) {
        for (const auto byte : bytes) code += static_cast<char>(byte);
        if (Address() > Limit) Error("WICSCOMP object exceeds the memory allocation.");
    }
    void Word(unsigned value) { Emit({value & 255, value >> 8}); }
    void Instruction(unsigned opcode, unsigned value) { Emit({opcode}); Word(value); }
    void Call(unsigned target) { Instruction(0xCD, target); cachedVariable = -1; }
    void Patch(size_t pos, unsigned address) {
        code[pos] = static_cast<char>(address & 255);
        code[pos + 1] = static_cast<char>(address >> 8);
    }
    void Fix(std::vector<Fixup>& list, unsigned target) {
        list.push_back({code.size(), target, line});
        Word(0);
    }
    void Branch(unsigned opcode);
    void Variable(unsigned opcode, unsigned slot) { Emit({opcode}); Fix(variableFixups, slot); }
    void Store(unsigned slot) { Variable(0x22, slot); cachedVariable = static_cast<int>(slot); }

    int Peek();
    bool Accept(int item);
    void Expect(int item);
    unsigned Number(unsigned radix);
    unsigned Name();
    Node Parse(int minimum = 1, bool print = false);
    Node Atom();
    Node Index(unsigned variable);
    void IndexAddress(const Expr& expr, bool allowCached);
    void IntoHl(const Expr& expr, bool allowCached = false);
    void IntoDe(const Expr& expr);
    void Pair(const Expr& left, const Expr& right, bool allowCached);
    void Print();
    void If();
    void Statements();
    void Statement();
};

int CompatibleCompiler::Peek() {
    while (position < body.size() && (body[position] == ' ' || body[position] == '\t')) ++position;
    if (position == body.size()) return -1;
    if (Byte(body, position) != 0x80) return Byte(body, position);
    if (position + 1 >= body.size()) Error("Truncated token.");
    return Token(Byte(body, position + 1));
}

bool CompatibleCompiler::Accept(int item) {
    if (Peek() != item) return false;
    position += item >= 0x100 ? 2 : 1;
    return true;
}

void CompatibleCompiler::Expect(int item) {
    if (!Accept(item)) Error("Expected an operand or delimiter.");
}

unsigned CompatibleCompiler::Number(unsigned radix) {
    Peek();
    const auto start = position;
    unsigned value = 0;
    while (position < body.size()) {
        const auto ch = Byte(body, position);
        const auto digit = Digit(ch) ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : 16;
        if (digit >= radix) break;
        value = value * radix + digit;
        if (value > 65535) Error("Number out of range.");
        ++position;
    }
    if (position == start) Error("Expected a number.");
    return value;
}

std::string_view Identifier(std::string_view body, size_t& position) {
    const auto start = position++;
    while (position < body.size() && (Letter(body[position]) || Digit(body[position]))) ++position;
    return body.substr(start, position - start);
}

unsigned CompatibleCompiler::Name() {
    if (!Letter(Peek())) Error("Expected a variable.");
    const auto [entry, inserted] = variables.emplace(Identifier(body, position), slots);
    if (inserted) ++slots;
    return entry->second;
}

Node CompatibleCompiler::Atom() {
    if (Accept(Token(0x8A))) {
        auto value = Atom();
        if (value->kind == Kind::Constant) {
            value->value = (0x10000 - value->value) & 0xFFFF;
            return value;
        }
        return Make(Kind::Unary, 0, std::move(value));
    }
    if (Accept('(')) { auto value = Parse(); Expect(')'); return value; }
    if (Accept('$')) return Make(Kind::Constant, Number(16));
    if (Digit(Peek())) return Make(Kind::Constant, Number(10));
    if (Accept('"')) {
        if (position + 1 >= body.size() || body[position + 1] != '"') Error("Expected a single character.");
        const auto value = Byte(body, position);
        position += 2;
        return Make(Kind::Constant, value);
    }
    const int item = Peek();
    switch (item) {
    case Token(0x69): case Token(0x70): case Token(0x71):
        Accept(item);
        return Make(Kind::Function, item);
    case Token(0x73): case Token(0x74): case Token(0x75): case Token(0x76): case Token(0x78): case Token(0x7C): {
        Accept(item);
        auto arg = Parse();
        Expect(')');
        return Make(Kind::Function, item, std::move(arg));
    }
    case Token(0x6E): {
        Accept(item); auto first=Parse(); Expect(','); auto second=Parse(); Expect(','); auto third=Parse(); Expect(')');
        auto result=Make(Kind::Function,item,std::move(first),std::move(second)); result->third=std::move(third); return result;
    }
    case Token(0x6F): {
        Accept(item); auto address=Parse(); Expect(','); Expect('"'); const auto end=body.find('"',position);
        if (end==body.npos || end-position+1>127) Error("Invalid CPI string.");
        auto result=Make(Kind::Function,item,std::move(address)); result->text=std::string(body.substr(position,end-position));
        position=end+1; Expect(')'); return result;
    }
    case Token(0x77): case Token(0x79): case Token(0x7A): {
        Accept(item); const auto variable=Name(); Expect(')');
        return Make(Kind::Function,item,Make(Kind::Variable,variable));
    }
    case Token(0x72): case Token(0x68): case Token(0x6A): case Token(0x7B): {
        Accept(item);
        auto left = Parse();
        Expect(',');
        auto right = Parse();
        Expect(')');
        return Make(Kind::Function, item, std::move(left), std::move(right));
    }
    }
    if (Letter(item)) return Index(Name());
    Error("Expression is not implemented in native 2-pass mode.");
}

Node CompatibleCompiler::Index(unsigned variable) {
    const bool word = Accept('(');
    if (!word && !Accept('[')) return Make(Kind::Variable, variable);
    auto offset = Parse();
    Expect(word ? ')' : ']');
    return Make(word ? Kind::WordIndex : Kind::ByteIndex, variable, std::move(offset));
}

void CompatibleCompiler::IndexAddress(const Expr& expr, bool allowCached) {
    const auto base = Make(Kind::Variable, expr.value);
    const auto& index = *expr.left;
    const bool word = expr.kind == Kind::WordIndex;
    if (index.kind == Kind::Constant) {
        const auto offset = (index.value * (word ? 2 : 1)) & 0xFFFF;
        if (offset <= 3) {
            IntoHl(*base, allowCached);
            for (unsigned i = 0; i < offset; ++i) Emit({0x23});
        } else {
            Pair(*base, *Make(Kind::Constant, offset), allowCached);
            Emit({0x19});
        }
    } else {
        Pair(*base, index, allowCached);
        Emit({0x19});
        if (word) Emit({0x19});
    }
    cachedVariable = -1;
}

int Priority(int op) {
    if (op >= Token(0x80) && op <= Token(0x87)) return 1;
    if (op >= Token(0x88) && op <= Token(0x8A)) return 2;
    if (op >= Token(0x8B) && op <= Token(0x8E)) return 3;
    return 0;
}

Node CompatibleCompiler::Parse(int minimum, bool print) {
    auto left = Atom();
    for (int op = Peek(); Priority(op) >= minimum; op = Peek()) {
        if (print && op == Token(0x8C)) break;
        Accept(op);
        auto right = Parse(Priority(op) + 1, print);
        left = Make(Kind::Binary, op, std::move(left), std::move(right));
    }
    return left;
}

void CompatibleCompiler::IntoDe(const Expr& expr) {
    if (expr.kind == Kind::Constant) Instruction(0x11, expr.value);
    else if (expr.kind == Kind::Variable) { Emit({0xED, 0x5B}); Fix(variableFixups, expr.value); }
    else { IntoHl(expr); Emit({0xEB}); cachedVariable = -1; }
}

void CompatibleCompiler::Pair(const Expr& left, const Expr& right, bool allowCached) {
    IntoHl(left, allowCached);
    if (right.kind == Kind::Constant || right.kind == Kind::Variable) IntoDe(right);
    else { Emit({0xE5}); IntoDe(right); Emit({0xE1}); cachedVariable = -1; }
}

void CompatibleCompiler::IntoHl(const Expr& expr, bool allowCached) {
    switch (expr.kind) {
    case Kind::Constant: Instruction(0x21, expr.value); break;
    case Kind::Variable:
        if (!allowCached || cachedVariable != static_cast<int>(expr.value)) Variable(0x2A, expr.value);
        return;
    case Kind::ByteIndex: case Kind::WordIndex:
        IndexAddress(expr, allowCached);
        if (expr.kind == Kind::ByteIndex) Emit({0x6E, 0x26, 0});
        else Emit({0x7E, 0x23, 0x66, 0x6F});
        break;
    case Kind::Unary: IntoHl(*expr.left, allowCached); Call(0x15FF); break;
    case Kind::Function:
        switch (expr.value) {
        case Token(0x69): Call(0x1542); break;
        case Token(0x70): Call(0x1524); break;
        case Token(0x71): Call(0x1527); break;
        case Token(0x72):
            if (machine == Machine::Mz2000 && expr.right->kind==Kind::Constant
                && expr.right->value && !(expr.right->value & (expr.right->value-1))) {
                Pair(*expr.left,*Make(Kind::Constant,expr.right->value-1),allowCached); Call(0x15C0);
            } else { Pair(*expr.left, *expr.right, allowCached); Call(0x1682); }
            break;
        case Token(0x68): case Token(0x6A):
            IntoHl(*expr.left); Instruction(0x22,0x15AC);
            IntoHl(*expr.right); Instruction(0x22,0x15AE);
            Call(static_cast<int>(expr.value)==Token(0x68)?0x153F:0x1530); break;
        case Token(0x74): IntoHl(*expr.left); Call(0x1607); break;
        case Token(0x76): IntoHl(*expr.left); Emit({0x4D,0xED,0x68,0x26,0}); break;
        case Token(0x77): Variable(0x21,expr.left->value); break;
        case Token(0x79): case Token(0x7A):
            IntoHl(*expr.left); Emit({static_cast<int>(expr.value)==Token(0x79)?0x23u:0x2Bu}); Store(expr.left->value); break;
        case Token(0x73): IntoHl(*expr.left, allowCached); Call(0x15FB); break;
        case Token(0x75): IntoHl(*expr.left, allowCached); Call(0x16BB); break;
        case Token(0x6E):
            IntoHl(*expr.left); Instruction(0x22,0x15AC);
            IntoHl(*expr.right); Instruction(0x22,0x15AE);
            IntoHl(*expr.third); Instruction(0x22,0x15A8);
            Call(machine == Machine::Mz2000 ? 0x1551 : 0x1548); break;
        case Token(0x6F): {
            IntoHl(*expr.left); Emit({0x18,static_cast<unsigned>(expr.text.size()+1)});
            const auto start=code.size();
            for (unsigned char ch : expr.text) Emit({ch});
            Emit({0}); Instruction(0x11,Origin()+static_cast<unsigned>(start));
            codeReferences.push_back({code.size()-2,start,false}); Call(0x1548); break;
        }
        case Token(0x7B): {
            Pair(*expr.left,*expr.right,false);
            Instruction(0x01,Address()+7); const auto operand=code.size()-2;
            Emit({0xC5,0xE5,0xEB,0xC9}); codeReferences.push_back({operand,code.size(),false}); break;
        }
        case Token(0x7C): IntoHl(*expr.left); Call(0x156C); break;
        case Token(0x78): IntoHl(*expr.left, allowCached); Emit({0x6E, 0x26, 0}); break;
        }
        break;
    case Kind::Binary: {
        const auto& left = *expr.left;
        const auto& right = *expr.right;
        const auto op = static_cast<int>(expr.value);
        const bool immediate = right.kind == Kind::Constant;
        if (immediate && (op == Token(0x89) || op == Token(0x8A)) && right.value <= 3) {
            IntoHl(left, allowCached);
            for (unsigned i = 0; i < right.value; ++i) Emit({op == Token(0x89) ? 0x23u : 0x2Bu});
        } else if (immediate && op == Token(0x8B) && (right.value == 2 || right.value == 3)) {
            IntoHl(left, allowCached);
            if (right.value == 3) Emit({0x5D, 0x54});
            if (right.value == 3) {
                if (machine == Machine::Mz2000) Emit({0x29, 0x19});
                else Emit({0x19, 0x19});
            }
            else Emit({0x29});
        } else if (machine == Machine::Mz2000 && immediate && op == Token(0x8B)
            && right.value && !(right.value & (right.value - 1))) {
            IntoHl(left, allowCached);
            for (auto n = right.value; n > 1; n >>= 1) Emit({0x29});
        } else if (immediate && op == Token(0x8C) && right.value == 2) {
            IntoHl(left, allowCached);
            Emit({0xCB, 0x2C, 0xCB, 0x1D});
        } else if (immediate && op == Token(0x8A)) {
            IntoHl(left, allowCached);
            Instruction(0x11, (0x10000 - right.value) & 0xFFFF);
            Emit({0x19});
        } else {
            Pair(left, right, allowCached);
            switch (op) {
            case Token(0x89): Emit({0x19}); break;
            case Token(0x8A): Emit({0xB7, 0xED, 0x52}); break;
            case Token(0x8B): Call(0x1687); break;
            case Token(0x8C): Call(0x1631); break;
            case Token(0x88): Call(0x15C7); break;
            case Token(0x8D): Call(0x15C0); break;
            case Token(0x8E): Call(0x15CE); break;
            case Token(0x80): case Token(0x81): Call(0x15E7); break;
            case Token(0x82): case Token(0x83): Call(0x15F2); break;
            case Token(0x84): Call(0x15D5); break;
            case Token(0x85): Call(0x15DE); break;
            case Token(0x86): Call(0x15E8); break;
            case Token(0x87): Call(0x15F1); break;
            default: Error("This operator is not implemented in native 2-pass mode.");
            }
        }
        break;
    }
    }
    cachedVariable = -1;
}

void CompatibleCompiler::If() {
    const auto test = Parse();
    const auto op = static_cast<int>(test->value);
    const bool then = Accept(Token(0x31));
    unsigned skip = 0x28; // JR Z for a normal boolean expression.
    if (test->kind == Kind::Binary && (op == Token(0x84) || op == Token(0x85))) {
        const auto& right = *test->right;
        if (right.kind == Kind::Constant && right.value < 256 && test->left->kind == Kind::ByteIndex) {
            IndexAddress(*test->left,true); Emit({0x7E});
            if (right.value==0) Emit({0xB7}); else Emit({0xFE,right.value});
        } else if (right.kind == Kind::Constant && right.value == 0) {
            IntoHl(*test->left, true);
            Emit({0x7D, 0xB4});
        } else if (right.kind == Kind::Constant && right.value < 256) {
            IntoHl(*test->left, true);
            Emit({0x7D, 0xD6, right.value, 0xB4});
        } else {
            Pair(*test->left, right, true);
            Emit({0xB7, 0xED, 0x52});
        }
        skip = op == Token(0x84) ? 0x20 : 0x28;
    } else if (test->kind == Kind::ByteIndex) {
        IndexAddress(*test,true); Emit({0x7E,0xB7});
    } else {
        IntoHl(*test, true);
        Emit({0x7D, 0xB4});
    }
    if (Accept(Token(0x37))) {
        if (then) {
            Emit({skip, 3}); const auto offset = code.size() - 1;
            Branch(0xC3); codeReferences.push_back({offset, code.size(), true});
        }
        else Branch(skip == 0x20 ? 0xCA : 0xC2);
        return;
    }
    if (!then && Accept(Token(0x39))) {
        Emit({skip == 0x20 ? 0xC8u : 0xC0u});
        cachedVariable = -1;
        return;
    }
    if (Peek() == -1) Error("IF requires a statement.");
    Emit({skip, 0});
    const auto offset = code.size() - 1;
    cachedVariable = -1;
    Statements();
    const auto distance = code.size() - offset - 1;
    if (distance > 127) Error("IF body exceeds the native 2-pass branch range.");
    code[offset] = static_cast<char>(distance);
    codeReferences.push_back({offset, code.size(), true});
    cachedVariable = -1;
}

void CompatibleCompiler::Branch(unsigned opcode) {
    Emit({opcode});
    Fix(branchFixups, Number(10));
    cachedVariable = -1;
}

void CompatibleCompiler::Print() {
    while (Peek() != -1 && Peek() != ':') {
        if (Accept(',')) continue;
        if (Accept(Token(0x8C))) { Call(0x1509); continue; }
        if (Accept('"')) {
            const auto end = body.find('"', position);
            if (end == body.npos) Error("Unterminated string.");
            Call(0x151E);
            for (; position < end; ++position) Emit({Byte(body, position)});
            ++position;
            Emit({0});
            continue;
        }
        unsigned routine = 0x150F;
        if (Accept('&')) routine = 0x150C;
        else if (Accept('!')) routine = 0x151B;
        else if (Accept(Token(0x89))) routine = 0x1512;
        else if (Accept('#')) {
            const auto width = Number(10);
            if (width != 2 && width != 4) Error("Expected #2 or #4.");
            routine = width == 2 ? 0x1518 : 0x1515;
        } else if (Accept('%')) {
            IntoHl(*Parse(1, true));
            Instruction(0x22, 0x15A4);
            continue;
        }
        IntoHl(*Parse(1, true), true);
        Call(routine);
    }
}

void CompatibleCompiler::Statement() {
    const int item = Peek();
    switch (item) {
    case '!':
        Accept('!'); Expect('(');
        while (!Accept(')')) {
            if (Accept('V')) {
                Expect('.');
                Fix(variableFixups, Name());
            } else {
                const auto byte = Number(16);
                if (byte > 255) Error("Inline machine-code byte is out of range.");
                Emit({byte});
            }
        }
        // Machine code can modify any variable, including a cached value.
        cachedVariable = -1;
        return;
    case Token(0x2D): case Token(0x2E): Accept(item); return;
    case Token(0x3A): case Token(0x4A): position = body.size(); return;
    case Token(0x3B): Accept(item); Print(); return;
    case Token(0x30): Accept(item); If(); return;
    case Token(0x37): Accept(item); Branch(0xC3); return;
    case Token(0x38): Accept(item); Branch(0xCD); return;
    case Token(0x36): {
        Accept(item); IntoHl(*Parse());
        const bool subroutine = Accept(Token(0x38));
        if (!subroutine) Expect(Token(0x37));
        Emit({0x7C,0xB7,0x20,0});
        const auto skip = code.size()-1;
        size_t returnAddress = 0;
        if (subroutine) { Instruction(0x11,0); returnAddress=code.size()-2; Emit({0xD5}); }
        do { Emit({0x2D}); Branch(0xCA); } while (Accept(','));
        if (subroutine) Emit({0xC9});
        code[skip] = static_cast<char>(code.size()-skip-1);
        codeReferences.push_back({skip,code.size(),true});
        if (subroutine) codeReferences.push_back({returnAddress,code.size(),false});
        cachedVariable=-1; return;
    }
    case Token(0x39): Accept(item); Emit({0xC9}); cachedVariable = -1; return;
    case Token(0x34):
        Accept(item);
        ++repeats;
        { const auto target = code.size() + 3;
          Call(Address() + 3); codeReferences.push_back({code.size()-2, target, false}); }
        return;
    case Token(0x35):
        Accept(item);
        if (repeats == 0) Error("UNTIL without REPEAT.");
        --repeats;
        IntoHl(*Parse(), true);
        Emit({0x7C,0xB5,0xE1,0x20,0x02,0xE5,0xE9});
        return;
    case Token(0x3E): case Token(0x3F): case Token(0x40): Accept(item); Call(0x1506); return;
    case Token(0x41): Accept(item); Call(0); return;
    case Token(0x42): {
        Accept(item);
        const auto target = Parse();
        if (target->kind == Kind::Constant) Call(target->value);
        else {
            IntoHl(*target); Instruction(0x01,Address()+5);
            const auto operand=code.size()-2; Emit({0xC5,0xE9});
            codeReferences.push_back({operand,code.size(),false}); cachedVariable=-1;
        }
        return;
    }
    case Token(0x32): {
        Accept(item);
        const auto variable = Name();
        Expect(Token(0x84));
        IntoHl(*Parse());
        Store(variable);
        Expect(Token(0x4E));
        const auto bound = Parse();
        const bool constantLimit = machine == Machine::Mz2000 && bound->kind == Kind::Constant;
        const unsigned limit = constantLimit ? bound->value : slots++;
        if (!constantLimit) { IntoHl(*bound); Store(limit); }
        const bool explicitStep = Accept(Token(0x4F));
        unsigned step = 0;
        if (explicitStep) {
            const auto value = Parse();
            step = slots++;
            IntoHl(*value);
            Store(step);
        }
        loops.push_back({variable, limit, step, Address(), explicitStep, constantLimit});
        cachedVariable = -1;
        return;
    }
    case Token(0x33): {
        Accept(item);
        if (loops.empty()) Error("NEXT without FOR.");
        const auto loop = loops.back();
        if (Letter(Peek()) && Name() != loop.variable) Error("NEXT variable differs from FOR.");
        Variable(0x2A, loop.variable);
        if (loop.explicitStep) {
            Emit({0xED, 0x5B});
            Fix(variableFixups, loop.step);
            Emit({0x19});
        } else Emit({0x23});
        Store(loop.variable);
        Emit({0xEB});
        if (loop.constantLimit) Instruction(0x21, loop.limit);
        else Variable(0x2A, loop.limit);
        Emit({0xB7, 0xED, 0x52});
        Instruction(0xF2, loop.start);
        codeReferences.push_back({code.size()-2, loop.start-Origin(), false});
        loops.pop_back();
        cachedVariable = -1;
        return;
    }
    case Token(0x43):
        Accept(item); do { IntoHl(*Parse()); Call(0x1614); } while (Accept(',')); return;
    case Token(0x44):
        Accept(item); do { const auto variable=Name(); Call(0x1626); Store(variable); } while (Accept(',')); return;
    case Token(0x45): case Token(0x46): case Token(0x47): {
        Accept(item);
        const auto left = Parse();
        Expect(',');
        const auto right = Parse();
        Pair(*left, *right, true);
        if (item == Token(0x45)) Emit({0x4D, 0xED, 0x59});
        else if (item == Token(0x46)) { Emit({0x63}); Instruction(0x22, 0x0003); }
        else Emit({0x73});
        cachedVariable = -1;
        return;
    }
    case Token(0x58): case Token(0x5B): case Token(0x5D):
        Accept(item);
        IntoHl(*Parse());
        if (item == Token(0x58)) Emit({0x7D, 0x32, 0x36, 0x00});
        else if (item == Token(0x5B)) Emit({0x7D, 0xEF, 0x18});
        else Emit({0xEB, 0xEF, 0x15});
        cachedVariable = -1;
        return;
    case Token(0x59): Accept(item); Emit({0xEF, 0x17}); cachedVariable = -1; return;
    case Token(0x5A): {
        Accept(item);
        Expect('"');
        const auto end = body.find('"', position);
        if (end == body.npos || end - position + 1 > 127) Error("Invalid MUSIC string.");
        Emit({0x18, static_cast<unsigned>(end - position + 1)});
        const auto start = Address();
        for (; position < end; ++position) Emit({Byte(body, position)});
        ++position;
        Emit({0x0D});
        Instruction(0x11, start);
        codeReferences.push_back({code.size()-2, start-Origin(), false});
        Emit({0xEF, 0x14});
        cachedVariable = -1;
        return;
    }
    case Token(0x5E): {
        Accept(item);
        do {
            const int option = Peek();
            if (option != 'C' && option != 'F' && option != 'I' && option != 'O') Error("Expected a GRAPH option.");
            ++position;
            if (option == 'C' || option == 'F') Call(option == 'C' ? 0x1554 : 0x155D);
            else {
                auto value = Parse();
                if (machine == Machine::Mz80B && option == 'O' && value->kind == Kind::Constant && value->value == 12)
                    value->value = 3;
                IntoHl(*value);
                Call(option == 'I' ? 0x1557 : 0x155A);
            }
        } while (Accept(',') || Peek()=='C' || Peek()=='F' || Peek()=='I' || Peek()=='O');
        return;
    }
    case Token(0x54): case Token(0x55): case Token(0x5F): {
        Accept(item);
        const unsigned count = item == Token(0x54) ? 2 : item == Token(0x55) ? 4 : 3;
        const unsigned start = item == Token(0x5F) ? 0x15B0 : 0x15AC;
        for (unsigned i = 0; i < count; ++i) {
            if (i) Expect(',');
            IntoHl(*Parse()); Instruction(0x22, start + 2 * i);
        }
        const bool mode = Accept(',');
        if (mode && Peek() != ',') IntoHl(*Parse());
        else Instruction(0x21, machine == Machine::Mz2000 ? 3 : 1);
        Instruction(0x22, 0x15A8);
        if (machine == Machine::Mz2000) {
            if (Accept(',')) IntoHl(*Parse());
            else Instruction(0x2A, 0x1596);
            Instruction(0x22, 0x159A);
        }
        Call(item == Token(0x54) ? 0x152A : item == Token(0x55) ? 0x1533 : 0x152D);
        return;
    }
    case Token(0x56): case Token(0x57): {
        Accept(item);
        constexpr unsigned addresses[] = {0x15AC, 0x15AE, 0x15B0, 0x15B2, 0x15B4, 0x15BE};
        const unsigned count = machine == Machine::Mz2000 ? 6 : 5;
        for (unsigned i = 0; i < count; ++i) {
            if (i) Expect(',');
            IntoHl(*Parse()); Instruction(0x22, addresses[i]);
        }
        if (item == Token(0x56)) {
            if (Accept(',')) IntoHl(*Parse());
            else Instruction(0x21, 1);
            Instruction(0x22, 0x15A8);
        }
        Call(item == Token(0x56) ? 0x1539 : 0x1536);
        return;
    }
    case Token(0x61): {
        Accept(item);
        if (Peek() != ',') { IntoHl(*Parse()); Instruction(0x22, 0x1596); }
        if (Accept(',')) { IntoHl(*Parse()); Instruction(0x22, 0x1598); }
        Call(0x1563); return;
    }
    case Token(0x62): case Token(0x64):
        Accept(item);
        if (Peek() == -1 || Peek() == ':') Instruction(0x21, 7);
        else IntoHl(*Parse());
        Instruction(0x22, 0x159A); Call(item == Token(0x62) ? 0x1566 : 0x156F); return;
    case Token(0x63):
        Accept(item); IntoHl(*Parse()); Instruction(0x22, 0x159E);
        Expect(','); IntoHl(*Parse()); Instruction(0x22, 0x15A0); Call(0x1569); return;
    case Token(0x5C): {
        Accept(item); const auto pitch = Parse(); Expect(','); const auto length = Parse();
        Pair(*pitch, *length, false); Emit({0x4B,0x42,0xEF,0x13}); cachedVariable = -1; return;
    }
    case Token(0x60): {
        Accept(item);
        IntoHl(*Parse()); Instruction(0x22, 0x15AC);
        Expect(','); IntoHl(*Parse()); Instruction(0x22, 0x15AE);
        if (machine != Machine::Mz2000) { Call(0x1560); return; }
        Expect(','); IntoHl(*Parse()); Instruction(0x22, 0x159A);
        unsigned count = 0;
        while (Accept(',')) {
            if (count == 7) Error("PAINT supports at most seven boundary colors.");
            IntoHl(*Parse()); Emit({0x26,0xFF}); Instruction(0x22, 0x158E + count++);
        }
        Emit({0x3E,count,0x32,0x8D,0x15}); Call(0x1560); return;
    }
    case Token(0x52): case Token(0x53):
        Accept(item); IntoHl(*Parse()); Emit({0x7D,0x32,item==Token(0x52)?3u:4u,0}); cachedVariable=-1; return;
    case Token(0x51):
        Accept(item); IntoHl(*Parse()); Instruction(0x22,0x15AC);
        Expect(','); IntoHl(*Parse()); Instruction(0x22,0x15AE);
        Expect(','); IntoHl(*Parse()); Instruction(0x22,0x15A8);
        if (machine == Machine::Mz2000) { Instruction(0x2A,0x1596); Instruction(0x22,0x159A); }
        Call(0x153C); return;
    case Token(0x49):
        Accept(item); IntoHl(*Parse()); Emit({0xEB,0xEF,0}); cachedVariable=-1; return;
    case Token(0x48): {
        Accept(item); IntoHl(*Parse()); Expect(','); Expect('"');
        const auto end=body.find('"',position);
        if (end==body.npos || end-position+1>127) Error("Invalid STA$ string.");
        Emit({0x18,static_cast<unsigned>(end-position+1)});
        const auto start=code.size();
        while (position<end) Emit({Byte(body,position++)});
        ++position; Emit({0}); Expect(')');
        Instruction(0x11,Origin()+static_cast<unsigned>(start));
        codeReferences.push_back({code.size()-2,start,false}); Call(0x154E); return;
    }
    case Token(0x3C):
        Accept(item);
        do { const auto variable = Name(); Call(0x1521); Store(variable); } while (Accept(','));
        cachedVariable = -1;
        return;
    }
    if (!Letter(item)) Error("Statement is not implemented in native 2-pass mode.");
    const auto destination = Index(Name());
    Expect(Token(0x84));
    const auto value = Parse();
    if (destination->kind == Kind::Variable) {
        IntoHl(*value, true);
        Store(destination->value);
    } else {
        IndexAddress(*destination, true);
        if (destination->kind == Kind::ByteIndex && value->kind == Kind::Constant) {
            Emit({0x36, value->value & 255});
        } else {
            if (value->kind == Kind::Variable || value->kind == Kind::Constant) IntoDe(*value);
            else { Emit({0xE5}); IntoDe(*value); Emit({0xE1}); }
            Emit({0x73});
            if (destination->kind == Kind::WordIndex) Emit({0x23, 0x72});
        }
    }
}

void CompatibleCompiler::Statements() {
    while (Peek() != -1) {
        if (!Accept(':')) Statement();
    }
}

std::string CompatibleCompiler::Compile(std::string_view text) {
    for (size_t pos = Header; pos + 1 < text.size();) {
        const auto number = (Byte(text, pos) << 8) | Byte(text, pos + 1);
        if (!lines.empty() && number <= line) Error("Line numbers must be strictly ascending.");
        line = number;
        lines.emplace(line, Address());
        const auto size = Byte(text, pos + 2) + 2;
        body = text.substr(pos + 3, size - 4);
        position = 0;
        cachedVariable = -1;
        Statements();
        pos += size;
    }
    if (lines.empty()) Error("No WICS source lines.");
    if (!loops.empty()) Error("FOR without NEXT.");
    if (repeats != 0) Error("REPEAT without UNTIL.");
    Instruction(0xC3, 0x1506);
    // The original pass 2 marks non-CALL line branches when ABS(target -
    // address_after_JP) < 125 on 80B, <= 125 on 2000. Passes 3 and 4 retain those decisions; they do
    // not repeatedly relax every possible branch to a fixed point.
    std::vector<size_t> shortOperands;
    for (const auto& fix : branchFixups) {
        const auto target = lines.find(fix.index);
        if (target == lines.end()) { line=fix.sourceLine; Error("Undefined target line."); }
        if (fourPass && Byte(code,fix.offset-1) != 0xCD
            && std::abs(static_cast<int>(target->second) - static_cast<int>(Origin()+fix.offset+2))
                < (machine == Machine::Mz2000 ? 126 : 125))
            shortOperands.push_back(fix.offset);
    }
    const auto mapped = [&](size_t offset) {
        return offset - static_cast<size_t>(std::count_if(shortOperands.begin(),shortOperands.end(),
            [offset](size_t operand) { return operand+1 < offset; }));
    };
    const auto originalSize = code.size();
    if (!shortOperands.empty()) {
        auto original = std::move(code); code.clear();
        for (size_t i=0;i<original.size();) {
            if (std::find(shortOperands.begin(),shortOperands.end(),i+1) != shortOperands.end()) {
                const auto opcode=Byte(original,i);
                if (opcode != 0xC3 && opcode != 0xCA && opcode != 0xC2 && opcode != 0xDA && opcode != 0xD2)
                    Error("Unsupported relative branch condition.");
                Emit({opcode==0xC3 ? 0x18u : opcode-0xA2,0}); i+=3;
            } else { Emit({Byte(original,i)}); ++i; }
        }
    }
    const auto variableStart = Address();
    if (slots * 2 > Limit-variableStart) Error("Object and variables exceed the memory allocation.");
    for (const auto& fix : variableFixups) Patch(mapped(fix.offset), variableStart+2*fix.index);
    for (const auto& fix : branchFixups) {
        const auto target=Origin()+static_cast<unsigned>(mapped(lines.at(fix.index)-Origin()));
        if (std::find(shortOperands.begin(),shortOperands.end(),fix.offset) != shortOperands.end()) {
            const int distance=static_cast<int>(target)-static_cast<int>(Origin()+mapped(fix.offset)+1);
            if (distance < -128 || distance > 127) Error("4-pass branch exceeds JR range.");
            code[mapped(fix.offset)] = static_cast<char>(distance);
        } else Patch(mapped(fix.offset),target);
    }
    for (const auto& fix : codeReferences) {
        if (fix.target > originalSize) Error("Invalid internal code reference.");
        if (fix.relative) {
            const int distance=static_cast<int>(mapped(fix.target))-static_cast<int>(mapped(fix.offset)+1);
            if (distance < -128 || distance > 127) Error("Internal JR branch exceeds range.");
            code[mapped(fix.offset)]=static_cast<char>(distance);
        } else Patch(mapped(fix.offset),Origin()+static_cast<unsigned>(mapped(fix.target)));
    }
    code.append(slots * 2, '\0');
    return code;
}

}

std::string CompileCompatible80B(std::wstring_view source, std::string_view runtime,
    std::string_view importedMzt, unsigned passes) {
    if (passes != 2 && passes != 4) throw std::invalid_argument("Expected 2 or 4 passes.");
    const auto rebuilt = importedMzt.empty() || DecodeMztSource(importedMzt) != source
        ? EncodeMztSource(source, L"WICS") : std::string{};
    const auto tokens = rebuilt.empty() ? importedMzt : std::string_view(rebuilt);
    return Make80BObject(L"WICS", runtime, CompatibleCompiler(Machine::Mz80B, passes).Compile(tokens));
}

std::string CompileCompatible2000(std::wstring_view source, std::string_view runtime,
    std::string_view importedMzt, unsigned passes) {
    if (runtime.size() != 0x1200 || runtime.substr(0, 3) != "\xC3\xF2\x16"
        || runtime.substr(0x1F2,14) != std::string_view("\xAF\x32\x36\x00\x31\xFC\x22\xFD\x21\xFE\x26\xC3\x00\x27",14))
        throw std::invalid_argument("Unrecognized Color WICS runtime.");
    if (passes != 2 && passes != 4) throw std::invalid_argument("Expected 2 or 4 passes.");
    const auto rebuilt = importedMzt.empty() || DecodeMztSource(importedMzt, Machine::Mz2000) != source
        ? EncodeMztSource(source, L"WICS", Machine::Mz2000) : std::string{};
    const auto tokens = rebuilt.empty() ? importedMzt : std::string_view(rebuilt);
    auto object = CompatibleCompiler(Machine::Mz2000, passes).Compile(tokens);
    auto result = EncodeMztSource({}, L"WICS", Machine::Mz2000);
    result.resize(128);
    result[0] = 1;
    const auto put = [&](size_t offset, unsigned value) {
        result[offset] = static_cast<char>(value); result[offset+1] = static_cast<char>(value >> 8);
    };
    put(0x12, static_cast<unsigned>(runtime.size() + object.size()));
    put(0x14, 0x1500); put(0x16, 0x1500);
    result += runtime; result += object;
    return result;
}

}
