#include "WicsMzt.h"

#include <array>
#include <stdexcept>
#include <map>
#include <vector>

namespace wics {
namespace {

constexpr size_t HeaderSize = 128;
constexpr size_t MaxPayloadSize = 0xFFFF;
// DumpListEditor MZ-80B text equivalents for $80 through $FF.
constexpr std::wstring_view ExtendedCharacters =
    L"┃↓↑→←♠♥♦♣┝┥┰┸╋┿╂"
    L"━￥Ⓤ●○┐┘┌└┼│─┴┬┤├"
    L"Ⓥ｡｢｣ⓌⓍｦｧｨｩｪｫｬｭｮｯ"
    L"Ⓨｱｲｳｴｵｶｷｸｹｺｻｼｽｾｿ"
    L"ﾀﾁﾂﾃﾄﾅﾆﾇﾈﾉﾊﾋﾌﾍﾎﾏ"
    L"ﾐﾑﾒﾓﾔﾕﾖﾗﾘﾙﾚﾛﾜﾝﾞﾟ"
    L"ⓏⒶⒷⒸⒹⒺⒻⒼⒽⒾⒿⓀⓁⓂⓃⓄ"
    L"⓪①②③④⑤⑥⑦⑧⑨ⓅⓆⓇⓈⓉπ";
static_assert(ExtendedCharacters.size() == 128);
constexpr std::wstring_view ControlCharacters = L"下上右左ⓗⓒ";
// LIST spellings from the WICS 80B interpreter's keyword table, $20–$8E.
constexpr std::array<std::wstring_view, 0x8F - 0x20> Tokens{
    L"RUN", L"LIST", L"DELETE", L"VLIST", {}, L"NEW", L"LOAD", L"SAVE",
    L"VERIFY", L"APPEND", L"SYSTEM", L"LIMIT", L"TEXT", L"CLR", {}, {},
    L"IF ", L" THEN ", L"FOR ", L"NEXT", L"REPEAT", L"UNTIL ", L"ON ", L"GOTO ",
    L"GOSUB ", L"RETURN", L"REM ", L"PRINT ", L"INPUT ", {}, L"STOP", L"END",
    L"MON", L"BYE", L"CALL ", L"PUSH ", L"POP ", L"OUT", L"CURSOR ", L"POKE ",
    L"STA$(", L"LINPUT ", L"'", {}, {}, {}, L" TO ", L" STEP ",
    {}, L"SPOKE", L"CURH", L"CURV", L"PLOT", L"LINE", L"PUT@", L"GET@",
    L"PRMODE ", L"BELL", L"MUSIC ", L"TEMPO ", L"SOUND", L"TIME=", L"GRAPH", L"CIRCLE",
    L"PAINT", {}, {}, {}, {}, {}, {}, {},
    L"SPEEK(", L"TIME", L"DOT(", {}, {}, L"SEARCH$(", L"CP$(", L"CPI(",
    L"GET", L"INKEY", L"MOD(", L"ABS(", L"SGN(", L"RND(", L"INP(", L"ADRS(",
    L"PEEK(", L"INC(", L"DEC(", L"USR(", {}, {}, {}, {},
    L"<=", L"=<", L">=", L"=>", L"=", L"<>", L"<", L">",
    L" OR ", L"+", L"-", L"*", L"/", L" AND ", L" XOR ",
};

constexpr auto ColorTokens = [] {
    auto result = Tokens;
    result[0x2E - 0x20] = L"RECOVER";
    result[0x4C - 0x20] = L"BOOT";
    result[0x4D - 0x20] = L"EJECT";
    result[0x61 - 0x20] = L"COLOR";
    result[0x62 - 0x20] = L"CLS";
    result[0x63 - 0x20] = L"SCROL";
    result[0x64 - 0x20] = L"FULL";
    result[0x65 - 0x20] = L"PLAY";
    result[0x66 - 0x20] = L"FAST";
    result[0x67 - 0x20] = L"REW";
    result[0x7C - 0x20] = L"SQR(";
    return result;
}();

const auto& MachineTokens(Machine machine) {
    return machine == Machine::Mz2000 ? ColorTokens : Tokens;
}

bool IsDigit(wchar_t ch) {
    return ch >= L'0' && ch <= L'9';
}

bool IsWord(wchar_t ch) {
    return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || IsDigit(ch);
}

bool IsSpace(wchar_t ch) {
    return ch == L' ' || ch == L'\t';
}

wchar_t UpperAscii(wchar_t ch) {
    return ch >= L'a' && ch <= L'z' ? ch - (L'a' - L'A') : ch;
}

bool StartsWith(std::wstring_view text, std::wstring_view token, bool exactCase) {
    if (text.size() < token.size()) return false;
    for (size_t pos = 0; pos < token.size(); ++pos) {
        if ((exactCase ? text[pos] : UpperAscii(text[pos])) != token[pos]) return false;
    }
    return true;
}

bool HasAttachedArgument(std::wstring_view spelling, std::wstring_view rest, bool statementStart) {
    const auto argument = rest.substr(spelling.size());
    if (argument.empty()) return false;
    if (spelling == L"OUT" && IsDigit(argument.front())) {
        const auto end = argument.find_first_not_of(L"0123456789 \t");
        return end != argument.npos && argument[end] == L',';
    }
    if (!statementStart) return false;
    const auto end = argument.find_first_of(L": \t");
    const auto first = argument.substr(0, end);
    if (spelling == L"NEXT") return first.find(L'=') == first.npos;
    if (spelling == L"SOUND" || spelling == L"LINE" || spelling == L"CIRCLE"
        || spelling == L"SPOKE" || spelling == L"PLOT" || spelling == L"PAINT") {
        return argument.substr(0, argument.find(L':')).find(L',') != argument.npos
            && first.find(L'=') == first.npos;
    }
    if (spelling != L"GRAPH") return false;
    auto options = first.substr(0, first.find(L','));
    while (!options.empty()) {
        const auto option = UpperAscii(options.front());
        options.remove_prefix(1);
        if (option == L'C' || option == L'F') continue;
        if (option != L'I' && option != L'O') return false;
        if (options.empty() || (options.front() != L'1' && options.front() != L'2'
            && !(option == L'O' && options.front() == L'0'))) return false;
        const auto page = options.front();
        options.remove_prefix(1);
        if (option == L'O' && page == L'1' && !options.empty() && options.front() == L'2') {
            options.remove_prefix(1);
        }
    }
    return !first.empty();
}

struct TokenMatch {
    size_t index{};
    size_t length{};
};

TokenMatch MatchToken(std::wstring_view body, size_t pos, bool comment, Machine machine) {
    const auto& tokens = MachineTokens(machine);
    const auto rest = body.substr(pos);
    const bool afterWord = pos != 0 && IsWord(body[pos - 1]);
    const auto previous = body.substr(0, pos).find_last_not_of(L" \t");
    const bool statementStart = previous == body.npos || body[previous] == L':';
    TokenMatch best;
    for (size_t index = 0; index < tokens.size(); ++index) {
        auto token = tokens[index];
        if (token.empty()) continue;

        const bool paddedLeft = token.front() == L' ';
        if (paddedLeft) token.remove_prefix(1);
        auto spelling = token;
        if (spelling.back() == L' ') spelling.remove_suffix(1);
        const bool word = IsWord(spelling.front());
        const bool branchAfterNumber = pos != 0 && IsDigit(body[pos - 1])
            && (spelling == L"GOTO" || spelling == L"GOSUB");
        if (!comment && afterWord && word && !paddedLeft && !branchAfterNumber) continue;

        // LIST uses its own spaces around word tokens. Consume that spelling
        // first, including attached commands such as OUT232 and GRAPHC.
        const auto listed = tokens[index];
        const bool wordEnds = IsWord(listed.back()) && rest.size() > listed.size()
            && IsWord(rest[listed.size()]);
        if (listed.size() > best.length && StartsWith(rest, listed, comment)
            && (comment || !wordEnds || HasAttachedArgument(spelling, rest, statementStart))) {
            best = {index, listed.size()};
        }

        // Also accept typed forms such as IF(A=1), FOR\tI and A OR B.
        if (comment || !word) continue;
        const bool joinsWord = IsWord(spelling.back()) && rest.size() > spelling.size()
            && IsWord(rest[spelling.size()]);
        if (!joinsWord && (!afterWord || !paddedLeft) && StartsWith(rest, spelling, false)) {
            size_t consumed = spelling.size();
            if (token.back() == L' ' && consumed < rest.size() && IsSpace(rest[consumed])) {
                ++consumed;
            }
            if (consumed > best.length) best = {index, consumed};
        }
    }
    return best;
}

[[noreturn]] void SourceError(size_t physicalLine, const char* description) {
    throw std::invalid_argument("Line " + std::to_string(physicalLine) + ": " + description);
}

void AppendLine(std::string& image, std::wstring_view line, size_t physicalLine, Machine machine) {
    const auto first = line.find_first_not_of(L" \t");
    if (first == std::wstring_view::npos) return;
    line.remove_prefix(first);
    unsigned number = 0;
    size_t pos = 0;
    while (pos < line.size() && IsDigit(line[pos])) {
        number = number * 10 + (line[pos++] - L'0');
        if (number > 0xFFFF) SourceError(physicalLine, "line number exceeds 65535");
    }
    if (pos == 0) SourceError(physicalLine, "missing WICS line number");
    if (pos < line.size() && IsSpace(line[pos])) ++pos;
    const auto body = line.substr(pos);
    if (body.find_first_not_of(L" \t") == std::wstring_view::npos) {
        SourceError(physicalLine, "missing statement after line number");
    }

    std::string encoded;
    bool quoted = false;
    bool comment = false;
    for (pos = 0; pos < body.size();) {
        const auto ch = body[pos];
        const auto match = quoted ? TokenMatch{} : MatchToken(body, pos, comment, machine);
        if (!quoted && !comment && machine == Machine::Mz80B && !match.length) {
            const auto colorMatch = MatchToken(body, pos, false, Machine::Mz2000);
            const auto previous = body.substr(0, pos).find_last_not_of(L" \t");
            const bool statementStart = previous == body.npos || body[previous] == L':';
            if (statementStart && colorMatch.length && Tokens[colorMatch.index].empty()) {
                auto rest = body.substr(pos + colorMatch.length);
                const auto next = rest.find_first_not_of(L" \t");
                if (next == rest.npos || rest[next] != L'=')
                    SourceError(physicalLine, "MZ-2000 instruction: select MZ-2000 / TS-2000");
            }
        }
        if (match.length != 0) {
            const auto spelling = MachineTokens(machine)[match.index];
            encoded += static_cast<char>(0x80);
            encoded += static_cast<char>(0x20 + match.index);
            comment = comment || spelling == L"REM " || spelling == L"'";
            pos += match.length;
        } else {
            if (ch == 0 || ch > 0xFF || (ch >= 0x80 && !quoted && !comment)) {
                SourceError(physicalLine, "character cannot be represented in WICS MZT");
            }
            if (ch == L'"') quoted = !quoted;
            if (ch == 0x80 && !quoted) SourceError(physicalLine, "reserved byte 80h");
            encoded += static_cast<char>(ch == L'\t' && !quoted && !comment ? L' ' :
                (quoted || comment ? ch : UpperAscii(ch)));
            ++pos;
        }
        if (encoded.size() > 253) SourceError(physicalLine, "tokenized line exceeds 253 bytes");
    }

    if (image.size() - HeaderSize + encoded.size() + 5 > MaxPayloadSize) {
        SourceError(physicalLine, "MZT payload exceeds 65535 bytes");
    }
    image += static_cast<char>(number >> 8);
    image += static_cast<char>(number & 0xFF);
    image += static_cast<char>(encoded.size() + 2);
    image += encoded;
    image += '\r';
}

}

std::wstring DecodeMztSource(std::string_view image, Machine machine) {
    const auto& tokens = MachineTokens(machine);
    const auto byte = [image](size_t index) {
        return static_cast<unsigned char>(image[index]);
    };
    if (image.size() < HeaderSize || byte(0) != 0x02) {
        throw std::runtime_error("source type");
    }
    const size_t payload = byte(0x12) | (byte(0x13) << 8);
    if (payload == 0 || image.size() != HeaderSize + payload) {
        throw std::runtime_error("payload size");
    }
    const size_t endMarker = image.size() - 1;
    if (byte(endMarker) != 0xFF) throw std::runtime_error("missing end marker");

    std::wstring result;
    for (size_t offset = HeaderSize; offset < endMarker;) {
        if (endMarker - offset < 4) throw std::runtime_error("truncated line");
        const unsigned number = (byte(offset) << 8) | byte(offset + 1);
        // The length counts from the length byte through the terminating CR.
        const size_t size = 2 + byte(offset + 2);
        if (size < 4 || size > endMarker - offset || byte(offset + size - 1) != 0x0D) {
            throw std::runtime_error("line length");
        }

        const auto digits = std::to_wstring(number);
        result.append(5 - digits.size(), L' ');
        result += digits;
        result += L' ';
        const size_t lineEnd = offset + size - 1;
        bool quoted = false;
        for (size_t pos = offset + 3; pos < lineEnd; ++pos) {
            const auto value = byte(pos);
            if (value == '"') quoted = !quoted;
            if (value == 0x80 && !quoted) {
                if (++pos == lineEnd) throw std::runtime_error("truncated token");
                const auto code = byte(pos);
                if (code < 0x20 || code >= 0x8F || tokens[code - 0x20].empty()) {
                    throw std::runtime_error("unknown token");
                }
                result += tokens[code - 0x20];
            } else {
                if (value == 0 || value == 0x0D || value == 0x0A) {
                    throw std::runtime_error("invalid text byte");
                }
                // Preserve the original byte value in Unicode, including MZ
                // control and extended character codes inside literals.
                result += static_cast<wchar_t>(value);
            }
        }
        result += L"\r\n";
        offset += size;
    }
    return result;
}

std::string EncodeMztSource(std::wstring_view text, std::wstring_view tapeName, Machine machine) {
    std::string image(HeaderSize, '\0');
    image[0] = 0x02;
    image[0x14] = static_cast<char>(SourceAddress(machine) & 255);
    image[0x15] = static_cast<char>(SourceAddress(machine) >> 8);
    if (tapeName.empty()) tapeName = L"WICS";
    const size_t nameLength = tapeName.size() < 16 ? tapeName.size() : 16;
    for (size_t index = 0; index < nameLength; ++index) {
        const auto ch = UpperAscii(tapeName[index]);
        image[index + 1] = ch >= 0x20 && ch <= 0x7E ? static_cast<char>(ch) : '_';
    }
    image[1 + nameLength] = '\r';

    size_t physicalLine = 1;
    for (size_t pos = 0; pos < text.size(); ++physicalLine) {
        const auto end = text.find_first_of(L"\r\n", pos);
        AppendLine(image, text.substr(pos, end == text.npos ? end : end - pos), physicalLine, machine);
        if (end == text.npos) break;
        pos = end + 1;
        if (text[end] == L'\r' && pos < text.size() && text[pos] == L'\n') ++pos;
    }
    image += static_cast<char>(0xFF);
    const size_t payload = image.size() - HeaderSize;
    image[0x12] = static_cast<char>(payload & 0xFF);
    image[0x13] = static_cast<char>(payload >> 8);
    return image;
}

std::wstring ToEditorCharacters(std::wstring_view text) {
    std::wstring result(text);
    for (auto& ch : result) {
        if (ch >= 1 && ch <= 6) ch = ControlCharacters[ch - 1];
        else if (ch == 0x1E) ch = L'■';
        else if (ch == 0x1F) ch = L'░';
        else if (ch == 0x7F) ch = L'↴';
        else if (ch >= 0x80 && ch <= 0xFF) ch = ExtendedCharacters[ch - 0x80];
    }
    return result;
}

std::wstring RenumberSource(std::wstring_view text, unsigned start, unsigned step, Machine machine) {
    if (start > 65535 || step == 0 || step > 65535)
        throw std::invalid_argument("START: 0-65535, STEP: 1-65535");
    struct Line { size_t first, digits, end, next; unsigned number; };
    std::vector<Line> lines;
    std::map<unsigned, unsigned> numbers;
    for (size_t pos = 0; pos < text.size();) {
        size_t end = text.find_first_of(L"\r\n", pos);
        if (end == text.npos) end = text.size();
        size_t next = end;
        if (next < text.size() && text[next++] == L'\r' && next < text.size() && text[next] == L'\n') ++next;
        size_t first = pos;
        while (first < end && IsSpace(text[first])) ++first;
        if (first != end) {
            size_t digits = first;
            unsigned number = 0;
            while (digits < end && IsDigit(text[digits])) {
                number = number * 10 + (text[digits++] - L'0');
                if (number > 65535) throw std::invalid_argument("Line number exceeds 65535");
            }
            if (digits == first) throw std::invalid_argument("Missing line number");
            if (lines.size() > (65535 - start) / step)
                throw std::invalid_argument("Renumbered line exceeds 65535");
            if (!numbers.emplace(number, start + static_cast<unsigned>(lines.size()) * step).second)
                throw std::invalid_argument("Duplicate line number");
            lines.push_back({first, digits, end, next, number});
        }
        pos = next;
    }
    if (lines.empty()) throw std::invalid_argument("No program lines");
    std::wstring result;
    size_t copied = 0;
    for (const auto& line : lines) {
        result.append(text.substr(copied, line.first - copied));
        result += std::to_wstring(numbers.at(line.number));
        const auto body = text.substr(line.digits, line.end - line.digits);
        bool quoted = false;
        size_t pos = 0;
        while (pos < body.size()) {
            if (body[pos] == L'"') { quoted = !quoted; result += body[pos++]; continue; }
            const auto match = quoted ? TokenMatch{} : MatchToken(body, pos, false, machine);
            if (!match.length) { result += body[pos++]; continue; }
            const auto token = 0x20 + match.index;
            if (token == 0x3A || token == 0x4A) { result.append(body.substr(pos)); break; }
            result.append(body.substr(pos, match.length));
            pos += match.length;
            if (token != 0x37 && token != 0x38 && token != 0x31) continue;
            for (;;) {
                while (pos < body.size() && IsSpace(body[pos])) result += body[pos++];
                if (pos == body.size() || !IsDigit(body[pos])) {
                    if (token != 0x31) throw std::invalid_argument("Branch target must be a line number");
                    break;
                }
                unsigned target = 0;
                while (pos < body.size() && IsDigit(body[pos])) {
                    target = target * 10 + (body[pos++] - L'0');
                    if (target > 65535) throw std::invalid_argument("Branch target exceeds 65535");
                }
                const auto found = numbers.find(target);
                if (found == numbers.end()) throw std::invalid_argument("Undefined target line " + std::to_string(target));
                result += std::to_wstring(found->second);
                while (pos < body.size() && IsSpace(body[pos])) result += body[pos++];
                if (pos < body.size() && body[pos] != L',' && body[pos] != L':' && body[pos] != L'\'')
                    throw std::invalid_argument("Unsupported branch expression");
                if (token == 0x31 || pos == body.size() || body[pos] != L',') break;
                result += body[pos++];
            }
        }
        copied = line.end;
    }
    result.append(text.substr(copied));
    return result;
}

std::wstring FromEditorCharacters(std::wstring_view text) {
    std::wstring result(text);
    for (auto& ch : result) {
        if (ch <= 0x7F) continue;
        if (ch == L'■') ch = 0x1E;
        else if (ch == L'░') ch = 0x1F;
        else if (ch == L'↴') ch = 0x7F;
        else if (const auto control = ControlCharacters.find(ch); control != ControlCharacters.npos) {
            ch = static_cast<wchar_t>(control + 1);
        } else if (const auto extended = ExtendedCharacters.find(ch); extended != ExtendedCharacters.npos) {
            ch = static_cast<wchar_t>(extended + 0x80);
        }
    }
    return result;
}

}
