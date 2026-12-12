#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <optional>
#include "WicsCompiler.h"
#include "WicsMzt.h"
#include "WicsResources.h"
#include "WicsBuildOptions.h"
#if WICS_ENABLE_WICSCOMP
#include "WicsCompatible.h"
#endif
#include "WicsScreen.h"

namespace {

constexpr int MaxDocumentSize = 4 * 1024 * 1024;
constexpr int CharacterButtonBase = 2000;
constexpr int KeyboardColumns = 36, KeyboardRows = 7, KeyHeight = 30;
constexpr int KeyboardHeight = KeyboardRows * KeyHeight + 8;
constexpr wchar_t MztFilter[] = L"WICS ソース MZT (*.mzt)\0*.mzt\0";
constexpr wchar_t DataFilter[] = L"データ MZT (*.mzt)\0*.mzt\0";
constexpr wchar_t ObjectFilter[] = L"WICS 実行用 MZT (*.mzt)\0*.mzt\0";
enum Command {
    NewFile = 100, OpenDocument, SaveFile, SaveAs, Exit, Undo, Cut, Copy, Paste,
    SelectAll, CompileMzt, CompileCompatible, RunSource, RunWithData, ToggleMzFont, RenumberLines,
    SelectMz80B, SelectMz2000, CompileCompatible4, CompileStandalone, FindTextCommand, FindNext, FindPrevious, ExtractRuntime
};

const UINT FindMessage = RegisterWindowMessageW(FINDMSGSTRINGW);

struct Editor {
    HWND window{};
    HWND text{};
    HWND status{};
    HWND findWindow{};
    FINDREPLACEW findDialog{};
    std::array<wchar_t, 256> findText{};
    DWORD findOptions{FR_DOWN};
    HFONT font{};
    HFONT keyNumberFont{};
    HFONT keyGlyphFont{};
    bool mzFontInstalled{}, useMzFont{};
    wics::Machine machine{wics::Machine::Mz80B};
    wics::Machine importedMachine{wics::Machine::Mz80B};
    std::array<HWND, 256> characterButtons{};
    std::array<uint8_t, 2048> characterFont{};
    bool characterFontLoaded{};
    std::filesystem::path path;
    std::string importedMzt;
    bool dirty{};
#if WICS_ENABLE_WICSCOMP
    std::array<bool, 2> compatibleRuntimeAvailable{};
#endif

};

int CALLBACK FindEditorFont(const LOGFONTW* font, const TEXTMETRICW*, DWORD,
    LPARAM found) {
    if (lstrcmpiW(font->lfFaceName, L"MZ80B-FONT") != 0) return 1;
    *reinterpret_cast<bool*>(found) = true;
    return 0;
}

bool IsMzFontInstalled(HWND window) {
    bool installed = false;
    LOGFONTW query{};
    query.lfCharSet = DEFAULT_CHARSET;
    lstrcpynW(query.lfFaceName, L"MZ80B-FONT", LF_FACESIZE);
    if (const HDC dc = GetDC(window)) {
        EnumFontFamiliesExW(dc, &query, FindEditorFont,
            reinterpret_cast<LPARAM>(&installed), 0);
        ReleaseDC(window, dc);
    }
    return installed;
}

HFONT CreateEditorFont(bool useMzFont) {
    return CreateFontW(-18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
        FIXED_PITCH | FF_MODERN, useMzFont ? L"MZ80B-FONT" : L"ＭＳ ゴシック");
}

void CreateCharacterKeyboard(Editor& editor, HINSTANCE instance) {
    if (editor.mzFontInstalled) {
        // The TTF has a 1:2 advance/em ratio; request a square 16px cell
        // to match the 8x8 PNG glyphs enlarged by two.
        editor.keyGlyphFont = CreateFontW(-16, 16, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY,
            FIXED_PITCH | FF_MODERN, L"MZ80B-FONT");
    }
    editor.keyNumberFont = CreateFontW(-10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    try {
        editor.characterFont = ReadWicsCharacterFont();
        editor.characterFontLoaded = true;
    } catch (const std::exception&) {
        MessageBoxW(editor.window,
            L"ソフトキーボードの内蔵フォントを読み込めません。",
            L"WICS", MB_ICONWARNING);
    }
    for (int code = 1; code <= 255; ++code) {
        if (code > 6 && code < 30) continue;
        editor.characterButtons[code] = CreateWindowExW(0, L"BUTTON", nullptr,
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 0, 0, editor.window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(CharacterButtonBase + code)),
            instance, nullptr);
    }
}

void DrawCharacterButton(const Editor& editor, const DRAWITEMSTRUCT& item) {
    const int code = static_cast<int>(item.CtlID) - CharacterButtonBase;
    RECT rect = item.rcItem;
    FillRect(item.hDC, &rect, GetSysColorBrush(COLOR_BTNFACE));
    DrawEdge(item.hDC, &rect, (item.itemState & ODS_SELECTED) ? EDGE_SUNKEN : EDGE_RAISED,
        BF_RECT);
    const int offset = (item.itemState & ODS_SELECTED) ? 1 : 0;
    const int left = (rect.left + rect.right - 16) / 2 + offset;
    const int top = rect.top + 2 + offset;
    bool drawnWithTtf = false;
    if (editor.keyGlyphFont) {
        const wchar_t raw = static_cast<wchar_t>(code);
        const auto character = wics::ToEditorCharacters(std::wstring_view(&raw, 1));
        const auto oldFont = SelectObject(item.hDC, editor.keyGlyphFont);
        WORD glyph = 0xFFFF;
        if (GetGlyphIndicesW(item.hDC, character.data(), 1, &glyph,
                GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR && glyph != 0xFFFF) {
            SetBkMode(item.hDC, TRANSPARENT);
            SetTextColor(item.hDC, GetSysColor(COLOR_BTNTEXT));
            RECT symbol{rect.left + offset, top, rect.right + offset, top + 16};
            DrawTextW(item.hDC, character.data(), 1, &symbol,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            drawnWithTtf = true;
        }
        SelectObject(item.hDC, oldFont);
    }
    if (!drawnWithTtf && editor.characterFontLoaded) {
        for (int y = 0; y < 8; ++y) {
            const auto bits = editor.characterFont[code * 8 + y];
            for (int x = 0; x < 8; ++x) {
                if (!(bits & (0x80 >> x))) continue;
                RECT dot{left + x * 2, top + y * 2, left + x * 2 + 2, top + y * 2 + 2};
                FillRect(item.hDC, &dot, GetSysColorBrush(COLOR_BTNTEXT));
            }
        }
    }
    const auto previous = SelectObject(item.hDC, editor.keyNumberFont
        ? editor.keyNumberFont : GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, GetSysColor(COLOR_BTNTEXT));
    RECT label{rect.left + offset, rect.top + 18 + offset, rect.right + offset, rect.bottom};
    const auto number = std::to_wstring(code);
    DrawTextW(item.hDC, number.c_str(), -1, &label, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    SelectObject(item.hDC, previous);
    if (item.itemState & ODS_FOCUS) {
        InflateRect(&rect, -3, -3);
        DrawFocusRect(item.hDC, &rect);
    }
}

void Refresh(Editor& editor) {
    std::wstring title = editor.path.empty() ? L"無題" : editor.path.filename().wstring();
    if (editor.dirty) title += L" *";
    title += L" - WICSエディタ " WICS_VERSION_TEXT L" — ";
    title += wics::MachineName(editor.machine);
    SetWindowTextW(editor.window, title.c_str());

    DWORD position = 0;
    SendMessageW(editor.text, EM_GETSEL, 0, reinterpret_cast<LPARAM>(&position));
    const auto line = SendMessageW(editor.text, EM_LINEFROMCHAR, position, 0);
    const auto start = SendMessageW(editor.text, EM_LINEINDEX, line, 0);
    const std::wstring status = std::wstring(wics::MachineName(editor.machine)) + L"    |    WICS MZT    |    "
        + std::to_wstring(line + 1) + L" 行  " + std::to_wstring(position - start + 1) + L" 桁";
    SendMessageW(editor.status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(status.c_str()));
    const HMENU menu = GetMenu(editor.window);
    CheckMenuRadioItem(menu, SelectMz80B, SelectMz2000,
        editor.machine == wics::Machine::Mz2000 ? SelectMz2000 : SelectMz80B, MF_BYCOMMAND);
    const HMENU file = GetSubMenu(menu, 0);
    const HMENU compile = GetSubMenu(file, 3);
    const bool mono = editor.machine == wics::Machine::Mz80B;
    ModifyMenuW(file, 3, MF_BYPOSITION | MF_POPUP | MF_ENABLED,
        reinterpret_cast<UINT_PTR>(compile), L"コンパイル(&B)");
    ModifyMenuW(compile, CompileMzt, MF_BYCOMMAND | MF_STRING,
        CompileMzt, mono ? L"TS-1000利用型（独自ランタイム・試験版）(&T)…" : L"TS-2000利用型（独自ランタイム・試験版）(&T)…");
    ModifyMenuW(compile, CompileStandalone, MF_BYCOMMAND | MF_STRING,
        CompileStandalone, mono ? L"TS-1000非依存（試験版）(&N)…"
                                : L"TS-2000非依存（試験版）(&N)…");
    EnableMenuItem(compile, CompileMzt, MF_BYCOMMAND | MF_ENABLED);
#if WICS_ENABLE_WICSCOMP
    const auto state = editor.compatibleRuntimeAvailable[mono ? 0 : 1] ? MF_ENABLED : MF_GRAYED;
    EnableMenuItem(compile, CompileCompatible, MF_BYCOMMAND | state);
    EnableMenuItem(compile, CompileCompatible4, MF_BYCOMMAND | state);
#endif
    DrawMenuBar(editor.window);
}

std::string ReadFileBytes(const std::filesystem::path& path, std::streamoff maxBytes) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0 || size > maxBytes) throw std::runtime_error("size");
    std::string bytes(static_cast<size_t>(size), '\0');
    file.seekg(0);
    if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("read");
    }
    return bytes;
}

#if WICS_ENABLE_WICSCOMP
std::filesystem::path ExecutableDirectory() {
    std::wstring executable(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) throw std::runtime_error("Executable path unavailable.");
    executable.resize(length);
    return std::filesystem::path(executable).parent_path();
}
const wchar_t* CompatibilityRuntimeName(wics::Machine machine) {
    return machine == wics::Machine::Mz80B ? L"Wics80B.bin" : L"Wics2000.bin";
}
bool RecognizeCompatibleRuntime(std::string_view bytes, wics::Machine machine) {
    const bool mono = machine == wics::Machine::Mz80B;
    return bytes.size() == (mono ? 0xF00u : 0x1200u)
        && bytes.substr(0, 3) == (mono ? "\xC3\xF3\x16" : "\xC3\xF2\x16")
        && bytes.substr(mono ? 0x1F3 : 0x1F2, 14) == (mono
            ? std::string_view("\xAF\x32\x36\x00\x31\xFC\x1F\xFD\x21\xFE\x23\xC3\x00\x24", 14)
            : std::string_view("\xAF\x32\x36\x00\x31\xFC\x22\xFD\x21\xFE\x26\xC3\x00\x27", 14));
}
std::string ReadCompatibleRuntime(wics::Machine machine, std::filesystem::path directory = {}) {
    const bool useLegacyLocation = directory.empty();
    if (directory.empty()) directory = ExecutableDirectory();
    auto path = directory / CompatibilityRuntimeName(machine);
    if (useLegacyLocation && !std::filesystem::exists(path))
        path = directory / L"compat-runtime" / CompatibilityRuntimeName(machine);
    auto bytes = ReadFileBytes(path, machine == wics::Machine::Mz80B ? 0xF00 : 0x1200);
    if (!RecognizeCompatibleRuntime(bytes, machine))
        throw std::runtime_error("Unrecognized WICS runtime. Extract it from a supported interpreter MZT.");
    return bytes;
}
void UpdateCompatibilityRuntimeStatus(Editor& editor) {
    for (const auto machine : {wics::Machine::Mz80B, wics::Machine::Mz2000}) {
        const auto index = machine == wics::Machine::Mz80B ? 0 : 1;
        try { ReadCompatibleRuntime(machine); editor.compatibleRuntimeAvailable[index] = true; }
        catch (const std::exception&) { editor.compatibleRuntimeAvailable[index] = false; }
    }
}
struct ExtractedCompatibilityRuntime {
    wics::Machine machine;
    std::string bytes;
};
ExtractedCompatibilityRuntime ExtractCompatibilityRuntime(std::string_view mzt) {
    std::optional<ExtractedCompatibilityRuntime> found;
    const auto word = [&](size_t at) {
        return static_cast<unsigned char>(mzt[at]) | (static_cast<unsigned char>(mzt[at + 1]) << 8);
    };
    size_t offset = 0;
    while (offset < mzt.size()) {
        if (mzt.size() - offset < 128) throw std::invalid_argument("Incomplete MZT header.");
        const unsigned size = word(offset + 18), load = word(offset + 20);
        if (size > mzt.size() - offset - 128 || load + size > 0x10000u)
            throw std::invalid_argument("Incomplete or invalid MZT block.");
        if (static_cast<unsigned char>(mzt[offset]) == 1 && load <= 0x1500) {
            for (const auto machine : {wics::Machine::Mz80B, wics::Machine::Mz2000}) {
                const auto length = machine == wics::Machine::Mz80B ? 0xF00u : 0x1200u;
                const auto skip = 0x1500u - load;
                if (skip <= size && length <= size - skip) {
                    const auto bytes = mzt.substr(offset + 128 + skip, length);
                    if (RecognizeCompatibleRuntime(bytes, machine)) {
                        if (found && (found->machine != machine || found->bytes != bytes))
                            throw std::invalid_argument("Multiple different runtimes found in this MZT.");
                        found = ExtractedCompatibilityRuntime{machine, std::string(bytes)};
                    }
                }
            }
        }
        offset += 128 + size;
    }
    if (!found) throw std::invalid_argument("No supported WICS runtime found. Use a WICS interpreter MZT, not a program or compiler MZT.");
    return *found;
}
#endif

std::wstring ReadEditorText(HWND text) {
    const int length = GetWindowTextLengthW(text);
    std::wstring content(length + 1, L'\0');
    content.resize(GetWindowTextW(text, content.data(), length + 1));
    return content;
}

std::optional<size_t> FindTextPosition(std::wstring_view text, std::wstring_view term,
    size_t selectionStart, size_t selectionEnd, bool down, DWORD options) {
    if (term.empty() || term.size() > text.size()) return std::nullopt;
    const auto word = [](wchar_t ch) { return IsCharAlphaNumericW(ch) || ch == L'_'; };
    const auto search = [&](size_t begin, size_t end) -> std::optional<size_t> {
        while (end >= begin && end - begin >= term.size()) {
            const int offset = FindStringOrdinal(down ? FIND_FROMSTART : FIND_FROMEND,
                text.data() + begin, static_cast<int>(end - begin), term.data(),
                static_cast<int>(term.size()), !(options & FR_MATCHCASE));
            if (offset < 0) return std::nullopt;
            const size_t at = begin + offset;
            if (!(options & FR_WHOLEWORD)
                || ((at == 0 || !word(text[at - 1]))
                    && (at + term.size() == text.size() || !word(text[at + term.size()]))))
                return at;
            if (down) begin = at + 1;
            else end = at + term.size() - 1;
        }
        return std::nullopt;
    };
    const auto found = down ? search(std::min(selectionEnd, text.size()), text.size())
        : search(0, std::min(selectionStart, text.size()));
    return found ? found : search(0, text.size());  // Wrap around the document.
}

bool SearchEditor(Editor& editor, bool down) {
    const auto text = ReadEditorText(editor.text);
    DWORD start = 0, end = 0;
    SendMessageW(editor.text, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
    const std::wstring_view term(editor.findText.data());
    const auto found = FindTextPosition(text, term, start, end, down, editor.findOptions);
    if (!found) {
        MessageBoxW(editor.findWindow ? editor.findWindow : editor.window,
            L"指定した文字列が見つかりません。", L"検索", MB_OK | MB_ICONINFORMATION);
        return false;
    }
    SendMessageW(editor.text, EM_SETSEL, *found, *found + term.size());
    SendMessageW(editor.text, EM_SCROLLCARET, 0, 0);
    Refresh(editor);
    return true;
}

void OpenFindDialog(Editor& editor) {
    if (IsWindow(editor.findWindow)) {
        SetForegroundWindow(editor.findWindow);
        return;
    }
    const auto text = ReadEditorText(editor.text);
    DWORD start = 0, end = 0;
    SendMessageW(editor.text, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
    if (end > start && end <= text.size() && end - start < editor.findText.size()) {
        const auto selected = text.substr(start, end - start);
        if (selected.find_first_of(L"\r\n") == std::wstring::npos)
            lstrcpynW(editor.findText.data(), selected.c_str(), static_cast<int>(editor.findText.size()));
    }
    editor.findDialog = {};
    editor.findDialog.lStructSize = sizeof(editor.findDialog);
    editor.findDialog.hwndOwner = editor.window;
    editor.findDialog.Flags = editor.findOptions;
    editor.findDialog.lpstrFindWhat = editor.findText.data();
    editor.findDialog.wFindWhatLen = static_cast<WORD>(editor.findText.size());
    editor.findWindow = FindTextW(&editor.findDialog);
    if (!editor.findWindow && CommDlgExtendedError())
        MessageBoxW(editor.window, L"検索ダイアログを開けませんでした。", L"検索", MB_OK | MB_ICONERROR);
}
INT_PTR CALLBACK RenumberDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        SetDlgItemInt(dialog, IDC_RENUMBER_START, 10, FALSE);
        SetDlgItemInt(dialog, IDC_RENUMBER_STEP, 10, FALSE);
        SendDlgItemMessageW(dialog, IDC_RENUMBER_START, EM_SETLIMITTEXT, 5, 0);
        SendDlgItemMessageW(dialog, IDC_RENUMBER_STEP, EM_SETLIMITTEXT, 5, 0);
        return TRUE;
    }
    if (message == WM_COMMAND) {
        if (LOWORD(wParam) == IDCANCEL) { EndDialog(dialog, IDCANCEL); return TRUE; }
        if (LOWORD(wParam) == IDOK) {
            BOOL startValid{}, stepValid{};
            const UINT start = GetDlgItemInt(dialog, IDC_RENUMBER_START, &startValid, FALSE);
            const UINT step = GetDlgItemInt(dialog, IDC_RENUMBER_STEP, &stepValid, FALSE);
            if (!startValid || !stepValid || start > 65535 || step == 0 || step > 65535) {
                MessageBoxW(dialog, L"STARTは0～65535、STEPは1～65535で指定してください。",
                    L"WICS", MB_ICONWARNING);
                return TRUE;
            }
            auto& editor = *reinterpret_cast<Editor*>(GetWindowLongPtrW(dialog, DWLP_USER));
            try {
                const auto original = ReadEditorText(editor.text);
                const auto text = wics::RenumberSource(original, start, step, editor.machine);
                if (text != original) {
                    SendMessageW(editor.text, EM_SETSEL, 0, -1);
                    SendMessageW(editor.text, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(text.c_str()));
                    SendMessageW(editor.text, EM_SETSEL, 0, 0);
                    SendMessageW(editor.text, EM_SCROLLCARET, 0, 0);
                }
                EndDialog(dialog, IDOK);
            } catch (const std::exception& error) {
                const std::string detail = error.what();
                const std::wstring text = L"リナンバーできません。元のソースは変更されていません。\n\n"
                    + std::wstring(detail.begin(), detail.end());
                MessageBoxW(dialog, text.c_str(), L"WICS", MB_ICONWARNING);
            }
            return TRUE;
        }
    }
    return FALSE;
}

void WriteFileBytes(const std::filesystem::path& path, std::string_view bytes) {
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(path.parent_path().c_str(), L"wcs", 0, temporary)) {
        throw std::runtime_error("temporary file");
    }
    try {
        std::ofstream file(std::filesystem::path{temporary}, std::ios::binary | std::ios::trunc);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        if (!file || !MoveFileExW(temporary, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::runtime_error("save");
        }
    } catch (...) {
        DeleteFileW(temporary);
        throw;
    }
}

bool IsMztPath(const std::filesystem::path& path) {
    return CompareStringOrdinal(path.extension().c_str(), -1, L".mzt", -1, TRUE) == CSTR_EQUAL;
}

std::wstring_view ObjectSuffix(wics::Machine machine, Command mode) {
    if (machine == wics::Machine::Mz2000) {
        if (mode == CompileCompatible) return L"-2000P2";
        if (mode == CompileCompatible4) return L"-2000P4";
        return mode == CompileStandalone ? L"-2000" : L"-2000T";
    }
    if (mode == CompileCompatible) return L"-80B2";
    if (mode == CompileCompatible4) return L"-80B4";
    return mode == CompileStandalone ? L"-80B" : L"-80BT";
}

std::wstring_view ExistingObjectSuffix(std::wstring_view stem) {
    for (const auto suffix : {L"-2000P2", L"-2000P4", L"-2000T", L"-2000",
        L"-80BT", L"-80B2", L"-80B4", L"-80B"}) {
        const auto length = static_cast<size_t>(lstrlenW(suffix));
        if (stem.size() >= length && CompareStringOrdinal(stem.data() + stem.size() - length,
            static_cast<int>(length), suffix, static_cast<int>(length), TRUE) == CSTR_EQUAL)
            return stem.substr(stem.size() - length);
    }
    return {};
}

std::wstring ShortObjectName(std::wstring_view stem) {
    if (stem.size() <= 16) return std::wstring(stem);
    const auto suffix = ExistingObjectSuffix(stem);
    return std::wstring(stem.substr(0, 16 - suffix.size())) + std::wstring(suffix);
}

std::wstring SuggestedObjectName(const Editor& editor, Command mode) {
    auto stem = editor.path.empty() ? std::wstring(L"WICS") : editor.path.stem().wstring();
    stem.resize(stem.size() - ExistingObjectSuffix(stem).size());
    if (stem.empty()) stem = L"WICS";
    return ShortObjectName(stem + std::wstring(ObjectSuffix(editor.machine, mode))) + L".mzt";
}

std::filesystem::path ChooseFile(const Editor& editor, bool save, const wchar_t* filter = MztFilter,
    const wchar_t* title = nullptr, Command mode = CompileStandalone) {
    wchar_t buffer[MAX_PATH]{};
    if (save && filter == ObjectFilter) {
        const auto suggestion = SuggestedObjectName(editor, mode);
        lstrcpynW(buffer, suggestion.c_str(), MAX_PATH);
    } else if (save && !editor.path.empty()) {
        auto suggestion = editor.path.filename();
        if (filter == MztFilter) suggestion.replace_extension(L".mzt");
        lstrcpynW(buffer, suggestion.c_str(), MAX_PATH);
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = editor.window;
    dialog.lpstrFilter = filter;
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrDefExt = L"mzt";
    dialog.lpstrTitle = title;
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST
        | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog)) return buffer;
    if (CommDlgExtendedError()) {
        MessageBoxW(editor.window, L"ファイル選択ダイアログを開けませんでした。", L"WICS エディタ", MB_ICONERROR);
    }
    return {};
}

bool Save(Editor& editor, bool saveAs = false) {
    auto target = saveAs || editor.path.empty() ? ChooseFile(editor, true) : editor.path;
    if (target.empty()) return false;
    if (!IsMztPath(target)) {
        MessageBoxW(editor.window, L"保存先の拡張子に .mzt を指定してください。", L"WICS エディタ", MB_ICONERROR);
        return false;
    }
    try {
        const auto source = wics::FromEditorCharacters(ReadEditorText(editor.text));
        const auto validated = wics::EncodeMztSource(source, target.stem().wstring(), editor.machine);
        if (target != editor.path || editor.importedMzt.empty() || editor.importedMachine != editor.machine
            || wics::DecodeMztSource(editor.importedMzt, editor.machine) != source) {
            auto image = validated;
            WriteFileBytes(target, image);
            editor.importedMzt = std::move(image);
            editor.importedMachine = editor.machine;
        } else {
            WriteFileBytes(target, editor.importedMzt);
        }
    } catch (const std::invalid_argument& error) {
        const std::string_view detail = error.what();
        const std::wstring message = L"MZT形式に変換できない行があります。\n\n"
            + std::wstring(detail.begin(), detail.end());
        MessageBoxW(editor.window, message.c_str(), L"WICS エディタ", MB_ICONERROR);
        return false;
    } catch (const std::exception&) {
        MessageBoxW(editor.window, L"MZTファイルを保存できませんでした。", L"WICS エディタ", MB_ICONERROR);
        return false;
    }
    editor.path = std::move(target);
    editor.dirty = false;
    Refresh(editor);
    return true;
}

bool CanClose(Editor& editor) {
    if (!editor.dirty) return true;
    const int result = MessageBoxW(editor.window, L"変更を保存しますか？", L"WICS エディタ",
        MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1);
    return result == IDNO || (result == IDYES && Save(editor));
}

bool SetDocument(Editor& editor, const std::wstring& content, std::filesystem::path path) {
    if (!SetWindowTextW(editor.text, content.c_str())) return false;
    editor.path = std::move(path);
    editor.importedMzt.clear();
    editor.dirty = false;
    SendMessageW(editor.text, EM_EMPTYUNDOBUFFER, 0, 0);
    SendMessageW(editor.text, EM_SETSEL, 0, 0);
    Refresh(editor);
    return true;
}

void Open(Editor& editor, const std::filesystem::path& path) {
    if (path.empty()) return;
    if (!IsMztPath(path)) {
        MessageBoxW(editor.window, L"WICSソースMZT（.mzt）を選んでください。", L"WICS エディタ", MB_ICONERROR);
        return;
    }
    if (!CanClose(editor)) return;
    std::wstring content;
    std::string image;
    auto detectedMachine = editor.machine;
    try {
        image = ReadFileBytes(path, 128 + 0xFFFF);
        if (image.size() >= 128 && static_cast<unsigned char>(image[0]) == 2) {
            const unsigned load = static_cast<unsigned char>(image[20])
                | (static_cast<unsigned char>(image[21]) << 8);
            if (load == 0x4800) detectedMachine = wics::Machine::Mz2000;
            else if (load == 0x4400) detectedMachine = wics::Machine::Mz80B;
        }
        content = wics::ToEditorCharacters(wics::DecodeMztSource(image, detectedMachine));
    } catch (const std::exception&) {
        MessageBoxW(editor.window,
            L"WICSソースMZTを読み込めませんでした。機種メニュー・ソース形式・データ長・命令トークンを確認してください。",
            L"WICS エディタ", MB_ICONERROR);
        return;
    }
    if (!SetDocument(editor, content, path)) {
        MessageBoxW(editor.window, L"読み込んだソースを編集欄に表示できませんでした。",
            L"WICS エディタ", MB_ICONERROR);
        return;
    }
    const auto previousMachine = editor.machine;
    editor.machine = detectedMachine;
    editor.importedMzt = std::move(image);
    editor.importedMachine = detectedMachine;
    Refresh(editor);
    if (previousMachine != detectedMachine) {
        const auto message = std::wstring(L"ソースMZTのヘッダーに合わせて、機種を ")
            + wics::MachineName(detectedMachine) + L" に自動で切り替えました。";
        MessageBoxW(editor.window, message.c_str(), L"機種の自動切り替え", MB_OK | MB_ICONINFORMATION);
    }
}

void OpenDrop(Editor& editor, HDROP drop) {
    const auto count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::wstring path;
    if (count == 1) {
        const auto length = DragQueryFileW(drop, 0, nullptr, 0);
        path.resize(length + 1);
        path.resize(DragQueryFileW(drop, 0, path.data(), length + 1));
    }
    DragFinish(drop);
    const std::filesystem::path file(path);
    if (!IsMztPath(file)) {
        MessageBoxW(editor.window, L"WICSソースMZTを1ファイルずつドロップしてください。",
            L"WICS エディタ", MB_ICONINFORMATION);
        return;
    }
    Open(editor, file);
}

void Compile(Editor& editor, Command mode = CompileMzt) {
    try {
        const auto text = wics::FromEditorCharacters(ReadEditorText(editor.text));
        // Validate the program before opening the save dialog.
        std::string image;
        if (mode == CompileStandalone) {
            image = wics::CompileStandalone(text, L"WICS", editor.machine);
        } else if (mode == CompileMzt) {
            image = wics::CompileTsHosted(text, L"WICS", editor.machine);
        } else {
#if WICS_ENABLE_WICSCOMP
            const auto runtime = ReadCompatibleRuntime(editor.machine);
            const unsigned passes = mode == CompileCompatible4 ? 4 : 2;
            image = editor.machine == wics::Machine::Mz2000
                ? wics::CompileCompatible2000(text, runtime, editor.importedMzt, passes)
                : wics::CompileCompatible80B(text, runtime, editor.importedMzt, passes);
#else
            throw std::invalid_argument("WICSCOMP compatibility is disabled in this build.");
#endif
        }
        const std::wstring title = std::wstring(wics::MachineName(editor.machine))
            + (mode == CompileStandalone ? L" TS非依存 実行用 MZT を保存" : mode == CompileMzt ? L" TS利用型・独自ランタイム MZT を保存" : L" 実行用 MZT を保存");
        const auto path = ChooseFile(editor, true, ObjectFilter, title.c_str(), mode);
        if (path.empty()) return;
        if (!IsMztPath(path)) {
            throw std::invalid_argument("Use the .mzt extension.");
        }
        std::error_code equivalentError;
        if (!editor.path.empty() && (path == editor.path ||
            std::filesystem::equivalent(path, editor.path, equivalentError))) {
            MessageBoxW(editor.window, L"実行用MZTは、開いているソースMZTと別のファイルに保存してください。",
                L"WICS エディタ", MB_ICONERROR);
            return;
        }
        // Use the same tape-name encoding as source saving without rebuilding
        // the binary or mutating the editor's document.
        const auto header = wics::EncodeMztSource({}, ShortObjectName(path.stem().wstring()));
        image.replace(1, 17, header, 1, 17);
        WriteFileBytes(path, image);
    } catch (const std::invalid_argument& error) {
        const std::string_view detail = error.what();
        const std::wstring message = std::wstring(wics::MachineName(editor.machine)) + L"用にコンパイルできませんでした。\n\n"
            + std::wstring(detail.begin(), detail.end());
        MessageBoxW(editor.window, message.c_str(), L"WICS エディタ", MB_ICONERROR);
    } catch (const std::exception&) {
        MessageBoxW(editor.window, L"ランタイムの読み込み、または実行用MZTの保存に失敗しました。",
            L"WICS エディタ", MB_ICONERROR);
    }
}

#if WICS_ENABLE_WICSCOMP
void ExtractRuntimeFile(Editor& editor) {
    const auto path = ChooseFile(editor, false, DataFilter, L"ランタイムを取り出すWICS本体MZTを選択");
    if (path.empty()) return;
    try {
        const auto extracted = ExtractCompatibilityRuntime(ReadFileBytes(path, MaxDocumentSize));
        const auto destination = ExecutableDirectory() / CompatibilityRuntimeName(extracted.machine);
        if (std::filesystem::exists(destination)) {
            bool identical = false;
            try { identical = ReadFileBytes(destination, 0x1200) == extracted.bytes; }
            catch (const std::exception&) {}
            if (!identical && MessageBoxW(editor.window,
                    (destination.wstring() + L"\n\n既存のランタイムを上書きしますか？").c_str(),
                    L"WICS エディタ", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
        }
        WriteFileBytes(destination, extracted.bytes);
        UpdateCompatibilityRuntimeStatus(editor);
        Refresh(editor);
        const auto message = std::wstring(wics::MachineName(extracted.machine))
            + L"用のランタイムを保存しました。\n\n" + destination.wstring();
        MessageBoxW(editor.window, message.c_str(), L"WICS エディタ", MB_OK | MB_ICONINFORMATION);
    } catch (const std::exception&) {
        MessageBoxW(editor.window,
            L"ランタイムを取り出せませんでした。対応するWICS本体のMZTか確認してください。\n"
            L"現在はMZ-80B版とColor WICS 2.0の既知の構成に対応しています。\n"
            L"EXEと同じフォルダーへの書き込み権限も確認してください。",
            L"WICS エディタ", MB_ICONERROR);
    }
}
#endif

wchar_t AltCharacter(WPARAM key, bool shift) {
    if (key >= 'A' && key <= 'Z') return static_cast<wchar_t>(L'Ⓐ' + key - 'A');
    if (key == '0') return L'⓪';
    if (key >= '1' && key <= '9') return static_cast<wchar_t>(L'①' + key - '1');
    switch (key) {
    case VK_DOWN: return L'下';
    case VK_UP: return L'上';
    case VK_RIGHT: return L'右';
    case VK_LEFT: return L'左';
    case VK_HOME: return L'ⓗ';
    case VK_END: return L'ⓒ';
    case VK_SPACE: return shift ? L'░' : L'■';
    default: return 0;
    }
}

HMENU CreateEditorMenu() {
    const HMENU menu = CreateMenu();
    const HMENU file = CreatePopupMenu();
    const HMENU edit = CreatePopupMenu();
    const HMENU compile = CreatePopupMenu();
    const HMENU run = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, NewFile, L"新規(&N)\tCtrl+N");
    AppendMenuW(file, MF_STRING, OpenDocument, L"開く(&O)…\tCtrl+O");
    AppendMenuW(file, MF_STRING, SaveFile, L"保存(&S)\tCtrl+S");
    AppendMenuW(compile, MF_STRING, CompileMzt, L"TS-1000利用型（独自ランタイム・試験版）(&T)…");
    AppendMenuW(compile, MF_STRING, CompileStandalone, L"TS-1000非依存（試験版）(&N)…");
#if WICS_ENABLE_WICSCOMP
    AppendMenuW(compile, MF_STRING | MF_GRAYED, CompileCompatible, L"WICSCOMP互換 2パス（試験版）(&2)…");
    AppendMenuW(compile, MF_STRING | MF_GRAYED, CompileCompatible4, L"WICSCOMP互換 4パス（試験版）(&4)…");
    AppendMenuW(compile, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(compile, MF_STRING, ExtractRuntime, L"ランタイム取り出し(&R)…");
#endif
    AppendMenuW(file, MF_POPUP, reinterpret_cast<UINT_PTR>(compile), L"コンパイル(&B)");
    AppendMenuW(file, MF_STRING, Exit, L"終了(&X)");
    AppendMenuW(edit, MF_STRING, Undo, L"元に戻す(&U)\tCtrl+Z");
    AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(edit, MF_STRING, Cut, L"切り取り(&T)\tCtrl+X");
    AppendMenuW(edit, MF_STRING, Copy, L"コピー(&C)\tCtrl+C");
    AppendMenuW(edit, MF_STRING, Paste, L"貼り付け(&P)\tCtrl+V");
    AppendMenuW(edit, MF_STRING, SelectAll, L"すべて選択(&A)\tCtrl+A");
    AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(edit, MF_STRING, FindTextCommand, L"検索(&F)…\tCtrl+F");
    AppendMenuW(edit, MF_STRING, FindNext, L"次を検索(&N)\tF3");
    AppendMenuW(edit, MF_STRING, FindPrevious, L"前を検索(&V)\tShift+F3");
    AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(edit, MF_STRING, RenumberLines, L"行番号のリナンバー(&R)…");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(file), L"ファイル(&F)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(edit), L"編集(&E)");
    const HMENU view = CreatePopupMenu();
    AppendMenuW(view, MF_STRING, ToggleMzFont, L"MZ80Bフォントを使用(&M)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(view), L"表示(&V)");
    const HMENU machine = CreatePopupMenu();
    AppendMenuW(machine, MF_STRING | MF_CHECKED, SelectMz80B, L"MZ-80B / TS-1000(&B)");
    AppendMenuW(machine, MF_STRING, SelectMz2000, L"MZ-2000 / TS-2000(&2)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(machine), L"機種(&M)");
    AppendMenuW(run, MF_STRING, RunSource, L"ソースを実行(&R)\tF5");
    AppendMenuW(run, MF_STRING, RunWithData, L"データMZTを読み込んで実行(&D)…");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(run), L"実行(&R)");
    return menu;
}

LRESULT CALLBACK TextSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR, DWORD_PTR data) {
    if (message == WM_DROPFILES) {
        OpenDrop(*reinterpret_cast<Editor*>(data), reinterpret_cast<HDROP>(wParam));
        return 0;
    }
    const LRESULT result = DefSubclassProc(window, message, wParam, lParam);
    if (message == WM_KEYUP || message == WM_LBUTTONUP ||
        (message == WM_MOUSEMOVE && (wParam & MK_LBUTTON))) {
        Refresh(*reinterpret_cast<Editor*>(data));
    }
    return result;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto editor = static_cast<Editor*>(create->lpCreateParams);
        editor->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
    }
    auto editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!editor) return DefWindowProcW(window, message, wParam, lParam);
    if (FindMessage && message == FindMessage) {
        const auto find = reinterpret_cast<const FINDREPLACEW*>(lParam);
        if (find->Flags & FR_DIALOGTERM) editor->findWindow = nullptr;
        else if (find->Flags & FR_FINDNEXT) {
            editor->findOptions = find->Flags & (FR_DOWN | FR_MATCHCASE | FR_WHOLEWORD);
            SearchEditor(*editor, (find->Flags & FR_DOWN) != 0);
        }
        return 0;
    }
    switch (message) {
    case WM_CREATE: {
        const auto instance = reinterpret_cast<CREATESTRUCTW*>(lParam)->hInstance;
        editor->status = CreateWindowExW(0, STATUSCLASSNAMEW, nullptr, WS_CHILD | WS_VISIBLE,
            0, 0, 0, 0, window, nullptr, instance, nullptr);
        editor->text = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | WS_HSCROLL |
            ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_NOHIDESEL,
            0, 0, 0, 0, window, nullptr, instance, nullptr);
        if (!editor->text || !editor->status) return -1;
        editor->mzFontInstalled = IsMzFontInstalled(window);
        editor->useMzFont = editor->mzFontInstalled;
        editor->font = CreateEditorFont(editor->useMzFont);
        EnableMenuItem(GetMenu(window), ToggleMzFont,
            MF_BYCOMMAND | (editor->mzFontInstalled ? MF_ENABLED : MF_GRAYED));
        CheckMenuItem(GetMenu(window), ToggleMzFont,
            MF_BYCOMMAND | (editor->useMzFont ? MF_CHECKED : MF_UNCHECKED));
        CreateCharacterKeyboard(*editor, instance);
#if WICS_ENABLE_WICSCOMP
        UpdateCompatibilityRuntimeStatus(*editor);
#endif
        SendMessageW(editor->text, WM_SETFONT, reinterpret_cast<WPARAM>(editor->font), TRUE);
        SendMessageW(editor->text, EM_SETLIMITTEXT, MaxDocumentSize, 0);
        SetWindowSubclass(editor->text, TextSubclass, 1, reinterpret_cast<DWORD_PTR>(editor));
        DragAcceptFiles(window, TRUE);
        DragAcceptFiles(editor->text, TRUE);
        Refresh(*editor);
        return 0;
    }
    case WM_SIZE: {
        SendMessageW(editor->status, WM_SIZE, 0, 0);
        RECT status{};
        GetWindowRect(editor->status, &status);
        const int width = LOWORD(lParam);
        const int keyboardTop = (std::max)(0, static_cast<int>(HIWORD(lParam)
            - (status.bottom - status.top)) - KeyboardHeight);
        MoveWindow(editor->text, 0, 0, width, keyboardTop, TRUE);
        int index = 0;
        for (const auto button : editor->characterButtons) {
            if (!button) continue;
            const int column = index % KeyboardColumns, row = index / KeyboardColumns;
            const int left = column * width / KeyboardColumns;
            const int right = (column + 1) * width / KeyboardColumns;
            MoveWindow(button, left, keyboardTop + 4 + row * KeyHeight,
                right - left, KeyHeight, TRUE);
            ++index;
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const auto limits = reinterpret_cast<MINMAXINFO*>(lParam);
        limits->ptMinTrackSize.x = 800;
        limits->ptMinTrackSize.y = 560;
        return 0;
    }
    case WM_DRAWITEM: {
        const auto item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item && item->CtlID > CharacterButtonBase && item->CtlID <= CharacterButtonBase + 255) {
            DrawCharacterButton(*editor, *item);
            return TRUE;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
    case WM_SETFOCUS:
        SetFocus(editor->text);
        return 0;
    case WM_DROPFILES:
        OpenDrop(*editor, reinterpret_cast<HDROP>(wParam));
        return 0;
    case WM_COMMAND:
        if (LOWORD(wParam) > CharacterButtonBase && LOWORD(wParam) <= CharacterButtonBase + 255
            && HIWORD(wParam) == BN_CLICKED) {
            const int code = LOWORD(wParam) - CharacterButtonBase;
            if (editor->characterButtons[code]) {
                const wchar_t character = static_cast<wchar_t>(code);
                const auto input = wics::ToEditorCharacters(std::wstring_view(&character, 1));
                SendMessageW(editor->text, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(input.c_str()));
                SetFocus(editor->text);
                SendMessageW(editor->text, EM_SCROLLCARET, 0, 0);
                Refresh(*editor);
            }
            return 0;
        }
        if (lParam && reinterpret_cast<HWND>(lParam) == editor->text) {
            if (HIWORD(wParam) == EN_CHANGE) {
                editor->dirty = true;
                Refresh(*editor);
            }
            return 0;
        }
        switch (LOWORD(wParam)) {
        case SelectMz80B:
        case SelectMz2000: {
            const auto machine = LOWORD(wParam) == SelectMz2000 ? wics::Machine::Mz2000 : wics::Machine::Mz80B;
            if (editor->machine != machine) {
                editor->machine = machine;
                if (!ReadEditorText(editor->text).empty()) editor->dirty = true;
            }
            break;
        }
        case FindTextCommand: OpenFindDialog(*editor); return 0;
        case FindNext:
        case FindPrevious:
            if (!editor->findText[0]) OpenFindDialog(*editor);
            else SearchEditor(*editor, LOWORD(wParam) == FindNext);
            return 0;
        case RenumberLines:
            DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_RENUMBER),
                window, RenumberDialog, reinterpret_cast<LPARAM>(editor));
            break;
        case ToggleMzFont:
            if (editor->mzFontInstalled) {
                const bool useMzFont = !editor->useMzFont;
                if (const HFONT font = CreateEditorFont(useMzFont)) {
                    SendMessageW(editor->text, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
                    if (editor->font) DeleteObject(editor->font);
                    editor->font = font;
                    editor->useMzFont = useMzFont;
                    CheckMenuItem(GetMenu(window), ToggleMzFont,
                        MF_BYCOMMAND | (useMzFont ? MF_CHECKED : MF_UNCHECKED));
                }
            }
            break;
        case RunSource:
        case RunWithData: {
            const auto source = wics::FromEditorCharacters(ReadEditorText(editor->text));
            if (source.find_first_not_of(L" \t\r\n") == std::wstring::npos) {
                MessageBoxW(window,
                    L"実行するWICSソースがありません。先に「ファイル」→「開く」で"
                    L"プログラムのソースを開いてください。バルーンボンバーのソースは BBBWS.mzt です。",
                    L"WICS", MB_ICONINFORMATION);
                return 0;
            }
            if (LOWORD(wParam) == RunSource) {
                OpenWicsScreen(window, source, {}, editor->machine);
                return 0;
            }
            const auto path = ChooseFile(*editor, false, DataFilter, L"実行前に読み込むデータMZT");
            if (path.empty()) return 0;
            try {
                const auto data = ReadFileBytes(path, 128 + 0xFFFF);
                OpenWicsScreen(window, source, data, editor->machine);
            } catch (const std::exception&) {
                MessageBoxW(window, L"データMZTを読み込めませんでした。", L"WICS", MB_ICONERROR);
            }
            return 0;
        }
        case NewFile: if (CanClose(*editor)) SetDocument(*editor, {}, {}); break;
        case OpenDocument: Open(*editor, ChooseFile(*editor, false)); break;
        case CompileMzt: Compile(*editor); break;
        case CompileStandalone: Compile(*editor, CompileStandalone); break;
#if WICS_ENABLE_WICSCOMP
        case ExtractRuntime: ExtractRuntimeFile(*editor); break;
        case CompileCompatible: Compile(*editor, CompileCompatible); break;
        case CompileCompatible4: Compile(*editor, CompileCompatible4); break;
#endif
        case SaveFile: Save(*editor); break;
        case SaveAs: Save(*editor, true); break;
        case Exit: SendMessageW(window, WM_CLOSE, 0, 0); return 0;
        case Undo: SendMessageW(editor->text, WM_UNDO, 0, 0); break;
        case Cut: SendMessageW(editor->text, WM_CUT, 0, 0); break;
        case Copy: SendMessageW(editor->text, WM_COPY, 0, 0); break;
        case Paste: SendMessageW(editor->text, WM_PASTE, 0, 0); break;
        case SelectAll: SendMessageW(editor->text, EM_SETSEL, 0, -1); break;
        }
        SetFocus(editor->text);
        Refresh(*editor);
        return 0;
    case WM_CLOSE:
        if (CanClose(*editor)) DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        if (IsWindow(editor->findWindow)) DestroyWindow(editor->findWindow);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_WICS_EDITOR),
        IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_WICS_EDITOR),
        IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    windowClass.lpszClassName = L"WicsEditor";
    if (!RegisterClassExW(&windowClass)) return 1;

    Editor editor;
    HMENU menu = CreateEditorMenu();
    const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"WICS エディタ",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 900, 800,
        nullptr, menu, instance, &editor);
    if (!window) {
        DestroyMenu(menu);
        if (editor.font) DeleteObject(editor.font);
        if (editor.keyGlyphFont) DeleteObject(editor.keyGlyphFont);
        if (editor.keyNumberFont) DeleteObject(editor.keyNumberFont);
        return 1;
    }
    ACCEL keys[] = {
        {FVIRTKEY | FCONTROL, 'N', NewFile}, {FVIRTKEY | FCONTROL, 'O', OpenDocument},
        {FVIRTKEY | FCONTROL, 'S', SaveFile}, {FVIRTKEY | FCONTROL | FSHIFT, 'S', SaveAs},
        {FVIRTKEY | FCONTROL, 'A', SelectAll}, {FVIRTKEY, VK_F5, RunSource},
        {FVIRTKEY | FCONTROL, 'F', FindTextCommand},
        {FVIRTKEY, VK_F3, FindNext}, {FVIRTKEY | FSHIFT, VK_F3, FindPrevious}
    };
    const HACCEL accelerators = CreateAcceleratorTableW(keys, ARRAYSIZE(keys));
    ShowWindow(window, show);
    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (IsWindow(editor.findWindow) && IsDialogMessageW(editor.findWindow, &message)) continue;
        if (message.hwnd == editor.text && message.message == WM_SYSKEYDOWN
            && (message.lParam & (1L << 29)) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            const wchar_t input[] = {AltCharacter(message.wParam, (GetKeyState(VK_SHIFT) & 0x8000) != 0), 0};
            if (input[0]) {
                SendMessageW(editor.text, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(input));
                continue;
            }
        }
        const bool editorMessage = message.hwnd == window || IsChild(window, message.hwnd)
            || (IsWindow(editor.findWindow) && (message.hwnd == editor.findWindow
                || IsChild(editor.findWindow, message.hwnd)));
        if (!editorMessage || !accelerators || !TranslateAcceleratorW(window, accelerators, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (accelerators) DestroyAcceleratorTable(accelerators);
    if (editor.font) DeleteObject(editor.font);
    if (editor.keyGlyphFont) DeleteObject(editor.keyGlyphFont);
    if (editor.keyNumberFont) DeleteObject(editor.keyNumberFont);
    return result == -1 ? 1 : static_cast<int>(message.wParam);
}

