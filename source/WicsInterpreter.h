#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace wics {

class Interpreter {
public:
    static constexpr int Width = 320, Height = 200, Columns = 40, Rows = 25;
    static constexpr uint16_t TextAddress = 0xD000;
    using Plane = std::array<uint8_t, Width * Height>;
    struct Tone { double frequency; double seconds; bool effect{}; };

    explicit Interpreter(std::wstring_view source);
    void Step();
    void Key(uint8_t character);
    void SetKeyHeld(uint8_t character, bool held) { heldKeys[character] = held; }
    void ReleaseKeys() { heldKeys.fill(false); }
    void LoadData(std::string_view image);
    bool Running() const { return running; }
    bool Waiting() const { return waiting || waitingForKey; }
    std::vector<Tone> TakeAudio();
    unsigned Line() const { return line; }
    uint8_t Character(int x, int y) const;
    bool Pixel(int x, int y) const;
    bool TextVisible() const { return textVisible; }

private:
    struct Statement { unsigned line; std::string text; };
    struct Loop { uint16_t variable, limit, step; size_t start; };
    std::vector<Statement> program;
    std::map<unsigned, size_t> lines;
    std::map<std::string, uint16_t> variables;
    std::vector<Loop> loops;
    std::vector<size_t> returns, repeats;
    std::vector<uint16_t> values;
    std::vector<Tone> audio;
    std::array<uint8_t, 65536> memory{};
    std::array<Plane, 2> graphics{};
    std::array<uint8_t, 256> ports{};
    std::deque<uint8_t> keys;
    std::array<bool, 256> heldKeys{};
    std::mt19937 random{std::random_device{}()};
    std::chrono::steady_clock::time_point clock = std::chrono::steady_clock::now();
    std::string_view body;
    std::string input;
    size_t pc{}, position{};
    unsigned line{};
    int column{}, row{}, page{}, visiblePages{}, printWidth{};
    uint16_t timeBase{};
    int tempo{4}, noteLength{5};
    bool running{true}, waiting{}, waitingForKey{}, textVisible{true};

    [[noreturn]] void Error(const char* message) const;
    int Peek();
    bool Take(int item);
    void Need(int item);
    uint16_t Number(unsigned base = 10);
    std::string String();
    uint16_t Variable();
    uint16_t Target(int& width);
    uint16_t ReadWord(uint16_t address) const;
    void Store(uint16_t address, uint16_t value, int width = 2);
    uint16_t Atom();
    uint16_t Expression(int minimum = 1, bool print = false);
    void Execute();
    void Print();
    void Music();
    void Put(uint8_t character);
    void Newline();
    void Jump(unsigned target);
    void Draw(int x, int y, int mode);
    void DrawLine(int x, int y, int x2, int y2, int mode);
    bool Dot(int x, int y) const;
    void Block(bool put);
    void CallNative(uint16_t address);
    void Input(bool literal);
};

}
