#define NOMINMAX
#include "WicsScreen.h"
#include "WicsResources.h"
#include "WicsInterpreter.h"
#include <mmsystem.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace {
constexpr wchar_t ScreenClass[] = L"WicsRunScreen";
constexpr UINT_PTR FrameTimer = 1;
constexpr UINT FrameIntervalMs = 16;
// Approximate interpreter pacing for a 4 MHz-class machine.
constexpr int StatementsPerFrame = 192;
constexpr double EffectBatchSeconds = 0.032;
constexpr int Width = wics::Interpreter::Width;
constexpr int Height = wics::Interpreter::Height;
constexpr DWORD Green = 0x0015D41A;

class AudioOutput {
public:
    ~AudioOutput() {
        Stop();
        if (device) waveOutClose(device);
    }

    bool Playing() {
        if (!prepared) return false;
        if (!(header.dwFlags & WHDR_DONE)) return true;
        ReleaseBuffer();
        if (toneIndex < sequence.size()) SubmitBuffer();
        return prepared;
    }

    void Stop() {
        if (prepared) {
            if (!(header.dwFlags & WHDR_DONE)) waveOutReset(device);
            ReleaseBuffer();
        }
        sequence.clear();
    }

    bool Completed(LPARAM buffer) const {
        return prepared && reinterpret_cast<const WAVEHDR*>(buffer) == &header
            && (header.dwFlags & WHDR_DONE);
    }

    void Play(HWND window, const std::vector<wics::Interpreter::Tone>& tones) {
        if (unavailable) return;
        if (!device) {
            WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, SampleRate, SampleRate * 2, 2, 16, 0};
            if (waveOutOpen(&device, WAVE_MAPPER, &format, reinterpret_cast<DWORD_PTR>(window),
                0, CALLBACK_WINDOW) != MMSYSERR_NOERROR) {
                unavailable = true;
                return;
            }
        }
        sequence = tones;
        toneIndex = sampleIndex = 0;
        phase = 0;
        SubmitBuffer();
    }

private:
    void ReleaseBuffer() {
        waveOutUnprepareHeader(device, &header, sizeof(header));
        prepared = false;
    }

    void SubmitBuffer() {
        constexpr size_t maxSamples = SampleRate * 8;
        samples.clear();
        while (toneIndex < sequence.size() && samples.size() < maxSamples) {
            const auto& tone = sequence[toneIndex];
            const auto length = static_cast<size_t>(tone.seconds * SampleRate);
            const double step = std::min(tone.frequency, SampleRate / 4.0) / SampleRate;
            const auto end = sampleIndex + std::min(length - sampleIndex, maxSamples - samples.size());
            for (; sampleIndex < end; ++sampleIndex) {
                const auto edge = std::min({sampleIndex, length - sampleIndex - 1, size_t{48}});
                const int level = static_cast<int>(edge) * 125;
                samples.push_back(step == 0 ? 0 : static_cast<short>(phase < 0.5 ? level : -level));
                phase += step;
                if (phase >= 1.0) phase -= 1.0;
            }
            if (sampleIndex == length) {
                ++toneIndex;
                sampleIndex = 0;
                phase = 0;
            }
        }
        if (samples.empty()) return;
        header = {};
        header.lpData = reinterpret_cast<LPSTR>(samples.data());
        header.dwBufferLength = static_cast<DWORD>(samples.size() * sizeof(short));
        if (waveOutPrepareHeader(device, &header, sizeof(header)) != MMSYSERR_NOERROR) {
            samples.clear();
            return;
        }
        prepared = true;
        if (waveOutWrite(device, &header, sizeof(header)) != MMSYSERR_NOERROR) Stop();
    }

    static constexpr DWORD SampleRate = 48000;
    HWAVEOUT device{};
    WAVEHDR header{};
    std::vector<short> samples;
    std::vector<wics::Interpreter::Tone> sequence;
    size_t toneIndex{}, sampleIndex{};
    double phase{};
    bool prepared{}, unavailable{};
};

struct Screen {
    explicit Screen(std::wstring_view source, wics::Machine machine) : interpreter(source, machine) {}
    ~Screen() {
        if (bitmap) DeleteObject(bitmap);
    }
    wics::Interpreter interpreter;
    AudioOutput audio;
    std::array<uint8_t, 768> physicalKeys{};
    std::array<bool, 768> physicalDown{};
    void Hold(size_t physical, uint8_t character) {
        const auto old = physicalKeys[physical];
        if (old == character) return;
        physicalKeys[physical] = character;
        // Main row and numpad keys may produce the same character. Releasing
        // either physical key must not release the other one.
        if (old && std::find(physicalKeys.begin(), physicalKeys.end(), old) == physicalKeys.end())
            interpreter.SetKeyHeld(old, false);
        if (character) {
            // A second physical key with the same character is a new press,
            // whereas a repeat of the same physical key returned above.
            interpreter.SetKeyHeld(character, false);
            interpreter.SetKeyHeld(character, true);
        }
    }
    void KeyDown(size_t physical, uint8_t character) {
        if (physicalDown[physical]) return;  // Repeats cannot steal priority.
        physicalDown[physical] = true;
        if (character) Hold(physical, character);
    }
    void KeyUp(size_t physical) {
        physicalDown[physical] = false;
        Hold(physical, 0);
    }
    void CharacterKey(size_t physical, uint8_t character) {
        // A delayed WM_CHAR after WM_KEYUP/focus loss must not re-press a key.
        if (physicalDown[physical]) Hold(physical, character);
    }
    void ReleaseKeyboard() {
        physicalKeys.fill(0); physicalDown.fill(false);
        interpreter.ReleaseKeys();
    }
    void TextKey(uint8_t character) {
        // Only GET/INPUT/LINPUT request buffered text. INKEY reads held keys;
        // its movement/type-repeat events must not leak into a later INPUT.
        if (interpreter.Waiting()) interpreter.Key(character);
    }
    std::array<uint8_t, 2048> font{};
    HBITMAP bitmap{};
    DWORD* pixels{};
};

std::wstring ScreenTitle(const Screen& screen, const wchar_t* state = L"") {
    return std::wstring(L"WICS 実行画面 — ") + wics::MachineName(screen.interpreter.TargetMachine()) + state;
}

DWORD ColorRGB(int index) {
    return ((index & 4) ? 0x0000FF00 : 0) | ((index & 2) ? 0x00FF0000 : 0) | ((index & 1) ? 0x000000FF : 0);
}

void Render(Screen& screen) {
    const auto& program = screen.interpreter;
    const int width = program.ScreenWidth();
    const int scale = width / (program.TextColumns() * 8);
    for (int y = 0; y < Height; ++y) {
        for (int x = 0; x < width; ++x) {
            const auto character = program.Character(x / (8 * scale), y / 8);
            const auto bits = program.TextVisible() ? screen.font[character * 8 + y % 8] : 0;
            const bool text = (bits & (128 >> ((x / scale) % 8))) != 0;
            const auto graphic = program.PixelColor(x, y);
            if (program.TargetMachine() == wics::Machine::Mz80B) {
                screen.pixels[y * width + x] = text || graphic ? Green : 0;
            } else {
                const int color = graphic && program.GraphicsPriority() ? graphic
                    : text ? program.TextColor() : graphic ? graphic : program.BackgroundColor();
                screen.pixels[y * width + x] = ColorRGB(color);
            }
        }
    }
}

std::wstring WideError(const char* message) {
    const auto length = MultiByteToWideChar(CP_UTF8, 0, message, -1, nullptr, 0);
    if (length <= 0) return L"WICSの実行中にエラーが発生しました。";
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, message, -1, result.data(), length);
    result.pop_back();
    return result;
}

size_t PhysicalKey(WPARAM key, LPARAM flags) {
    const auto scan = (static_cast<unsigned long long>(flags) >> 16) & 0x1FF;
    return scan ? static_cast<size_t>(scan) : 512 + (key & 255);
}

uint8_t HeldCharacter(WPARAM key) {
    if ((key >= '0' && key <= '9') || (key >= 'A' && key <= 'Z')) return static_cast<uint8_t>(key);
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) return static_cast<uint8_t>('0' + key - VK_NUMPAD0);
    switch (key) {
    case VK_DOWN: return 1;
    case VK_UP: return 2;
    case VK_LEFT: return 4;
    case VK_RIGHT: return 3;
    case VK_HOME: return 5;
    case VK_END: return 6;
    case VK_BACK: return 8;
    case VK_TAB: return 9;
    case VK_RETURN: return 13;
    case VK_SPACE: return ' ';
    case VK_MULTIPLY: return '*';
    case VK_ADD: return '+';
    case VK_SUBTRACT: return '-';
    case VK_DECIMAL: return '.';
    case VK_DIVIDE: return '/';
    default: return 0;  // Punctuation is resolved by the matching WM_CHAR.
    }
}

LRESULT CALLBACK ScreenProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    auto screen = reinterpret_cast<Screen*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!screen) return DefWindowProcW(window, message, wParam, lParam);
    switch (message) {
    case MM_WOM_DONE:
    case WM_TIMER:
        if (message == WM_TIMER ? wParam != FrameTimer : !screen->audio.Completed(lParam)) break;
        if (screen->audio.Playing()) return 0;
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
            std::vector<wics::Interpreter::Tone> audio;
            double effectSeconds = 0.0;
            for (int i = 0; i < StatementsPerFrame && screen->interpreter.Running(); ++i) {
                screen->interpreter.Step();
                const auto tones = screen->interpreter.TakeAudio();
                if (!tones.empty()) {
                    audio.insert(audio.end(), tones.begin(), tones.end());
                    if (!tones.front().effect) break;
                    effectSeconds += tones.front().seconds;
                    if (effectSeconds >= EffectBatchSeconds) break;
                }
                if (screen->interpreter.Waiting() || std::chrono::steady_clock::now() >= deadline) break;
            }
            if (!audio.empty()) screen->audio.Play(window, audio);
            Render(*screen);
            InvalidateRect(window, nullptr, FALSE);
            if (!screen->interpreter.Running()) {
                KillTimer(window, FrameTimer);
                SetWindowTextW(window, ScreenTitle(*screen, L" — 終了").c_str());
            }
        } catch (const std::exception& error) {
            KillTimer(window, FrameTimer);
            Render(*screen);
            InvalidateRect(window, nullptr, FALSE);
            SetWindowTextW(window, ScreenTitle(*screen, L" — エラー").c_str());
            MessageBoxW(window, WideError(error.what()).c_str(), L"WICS", MB_ICONERROR);
        }
        return 0;
    case WM_KEYDOWN:
        screen->KeyDown(PhysicalKey(wParam, lParam), HeldCharacter(wParam));
        switch (wParam) {
        case VK_ESCAPE:
            KillTimer(window, FrameTimer);
            screen->audio.Stop();
            SetWindowTextW(window, ScreenTitle(*screen, L" — 停止").c_str());
            return 0;
        case VK_DOWN: screen->TextKey(1); return 0;
        case VK_UP: screen->TextKey(2); return 0;
        case VK_RIGHT: screen->TextKey(3); return 0;
        case VK_LEFT: screen->TextKey(4); return 0;
        case VK_HOME: screen->TextKey(5); return 0;
        case VK_END: screen->TextKey(6); return 0;
        }
        break;
    case WM_KEYUP:
        screen->KeyUp(PhysicalKey(wParam, lParam));
        break;
    case WM_KILLFOCUS:
        screen->ReleaseKeyboard();
        break;
    case WM_CHAR:
        if (wParam == 8 || wParam == 9 || wParam == 13 || (wParam >= 32 && wParam <= 126)) {
            auto key = static_cast<uint8_t>(wParam);
            if (key >= 'a' && key <= 'z') key -= 'a' - 'A';
            // Scan identity also works when NumLock/Shift changes the VK or
            // character. Unicode packet input has no hold/release identity.
            if ((static_cast<unsigned long long>(lParam) >> 16) & 0x1FF)
                screen->CharacterKey(PhysicalKey(wParam, lParam), key);
            screen->TextKey(key);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        const auto dc = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);
        const auto black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        const auto width = std::min(client.right, client.bottom * Width / Height);
        const auto height = width * Height / Width;
        if (width > 0 && height > 0) {
            const auto memory = CreateCompatibleDC(dc);
            if (memory) {
                const auto previous = SelectObject(memory, screen->bitmap);
                const auto left = (client.right - width) / 2;
                const auto top = (client.bottom - height) / 2;
                const RECT margins[] = {
                    {0, 0, client.right, top},
                    {0, top + height, client.right, client.bottom},
                    {0, top, left, top + height},
                    {left + width, top, client.right, top + height}
                };
                for (const auto& margin : margins) {
                    if (!IsRectEmpty(&margin)) FillRect(dc, &margin, black);
                }
                SetStretchBltMode(dc, COLORONCOLOR);
                StretchBlt(dc, left, top, width, height, memory, 0, 0, screen->interpreter.ScreenWidth(), Height, SRCCOPY);
                SelectObject(memory, previous);
                DeleteDC(memory);
            }
        } else {
            FillRect(dc, &client, black);
        }
        EndPaint(window, &paint);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_NCDESTROY:
        KillTimer(window, FrameTimer);
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        // Ownership transfers after CreateWindowExW succeeds.
        if (GetPropW(window, L"WicsOwnsScreen")) {
            RemovePropW(window, L"WicsOwnsScreen");
            delete screen;
        }
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void ReadPngFont(std::array<uint8_t, 2048>& font) {
    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(IDR_CHARACTER_PNG), RT_RCDATA);
    const auto sizeBytes = resource ? SizeofResource(module, resource) : 0;
    const auto loaded = resource ? LoadResource(module, resource) : nullptr;
    const auto bytes = loaded ? LockResource(loaded) : nullptr;
    if (!bytes || !sizeBytes) throw std::runtime_error("内蔵font.pngを読み込めません。");
    struct ComScope {
        HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~ComScope() { if (SUCCEEDED(result)) CoUninitialize(); }
    } com;
    if (FAILED(com.result) && com.result != RPC_E_CHANGED_MODE) {
        throw std::runtime_error("PNGフォントの読み込みを初期化できません。");
    }
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    constexpr UINT size = 128;
    UINT width = 0, height = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(factory.GetAddressOf())))
        || FAILED(factory->CreateStream(stream.GetAddressOf()))
        || FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(bytes)), sizeBytes))
        || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
            WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))
        || FAILED(decoder->GetFrame(0, frame.GetAddressOf()))
        || FAILED(frame->GetSize(&width, &height)) || width != size || height != size
        || FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))
        || FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        throw std::runtime_error("font.pngを読み込めません。128×128ドットのPNGを確認してください。");
    }
    std::array<uint8_t, size * size * 4> pixels{};
    if (FAILED(converter->CopyPixels(nullptr, size * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
        throw std::runtime_error("font.pngのピクセルを読み込めません。");
    }
    for (unsigned code = 0; code < 256; ++code) {
        // The upper nibble selects a column, and the lower nibble selects a row.
        const unsigned x = (code >> 4) * 8, y = (code & 15) * 8;
        for (unsigned row = 0; row < 8; ++row) {
            uint8_t bits = 0;
            for (unsigned dot = 0; dot < 8; ++dot) {
                const auto pixel = ((y + row) * size + x + dot) * 4;
                if (pixels[pixel + 3] >= 128 &&
                    pixels[pixel] + pixels[pixel + 1] + pixels[pixel + 2] >= 384) {
                    bits |= static_cast<uint8_t>(0x80 >> dot);
                }
            }
            font[code * 8 + row] = bits;
        }
    }
}

void ReadFont(std::array<uint8_t, 2048>& font) {
    // Optional runtime-screen override. Never search the document's directory.
    wchar_t executable[32768]{};
    const auto length = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
    if (length && length < std::size(executable)) {
        const auto path = std::filesystem::path(executable).parent_path() / L"FONT.ROM";
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (file && file.tellg() == static_cast<std::streamoff>(font.size())) {
            file.seekg(0);
            file.read(reinterpret_cast<char*>(font.data()), static_cast<std::streamsize>(font.size()));
            if (file && file.gcount() == static_cast<std::streamsize>(font.size())) return;
        }
    }
    ReadPngFont(font);
}
}

std::array<uint8_t, 2048> ReadWicsCharacterFont() {
    // The editor keyboard keeps its TTF / embedded PNG display policy.
    std::array<uint8_t, 2048> font{};
    ReadPngFont(font);
    return font;
}

void OpenWicsScreen(HWND owner, std::wstring_view source, std::string_view data, wics::Machine machine) {
    try {
        auto screen = std::make_unique<Screen>(source, machine);
        ReadFont(screen->font);
        if (!data.empty()) screen->interpreter.LoadData(data);
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = screen->interpreter.ScreenWidth();
        bitmap.bmiHeader.biHeight = -Height;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        void* bits{};
        screen->bitmap = CreateDIBSection(nullptr, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!screen->bitmap) throw std::runtime_error("実行画面のビットマップを作成できません。");
        screen->pixels = static_cast<DWORD*>(bits);
        Render(*screen);

        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.lpfnWndProc = ScreenProc;
        type.hInstance = instance;
        type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_WICS_EDITOR));
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.lpszClassName = ScreenClass;
        if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            throw std::runtime_error("実行画面を登録できません。");
        }
        constexpr DWORD style = WS_OVERLAPPEDWINDOW;
        RECT bounds{0, 0, Width * 2, Height * 2};
        AdjustWindowRect(&bounds, style, FALSE);
        const auto window = CreateWindowExW(0, ScreenClass, ScreenTitle(*screen).c_str(), style,
            CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top,
            owner, nullptr, instance, screen.get());
        if (!window) throw std::runtime_error("実行画面を作成できません。");
        if (!SetPropW(window, L"WicsOwnsScreen", reinterpret_cast<HANDLE>(1))) {
            DestroyWindow(window);
            throw std::runtime_error("実行画面を初期化できません。");
        }
        screen.release();
        if (!SetTimer(window, FrameTimer, FrameIntervalMs, nullptr)) {
            DestroyWindow(window);
            throw std::runtime_error("実行タイマーを開始できません。");
        }
        ShowWindow(window, SW_SHOWNORMAL);
        SetFocus(window);
    } catch (const std::exception& error) {
        MessageBoxW(owner, WideError(error.what()).c_str(), L"WICS", MB_ICONERROR);
    }
}
