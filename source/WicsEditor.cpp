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
#include "WicsCompiler.h"
#include "WicsMzt.h"
#include "WicsCompatible.h"
#include "WicsResources.h"
#include "Wics80BRuntime.h"
#include "WicsScreen.h"

namespace {

constexpr int MaxDocumentSize = 4 * 1024 * 1024;
constexpr wchar_t MztFilter[] = L"WICS ソース MZT (*.mzt)\0*.mzt\0";
constexpr wchar_t DataFilter[] = L"データ MZT (*.mzt)\0*.mzt\0";
constexpr wchar_t ObjectFilter[] = L"MZ-80B / TS-1000 実行用 MZT (*.mzt)\0*.mzt\0";
enum Command {
    NewFile = 100, OpenDocument, SaveFile, SaveAs, Exit, Undo, Cut, Copy, Paste,
    SelectAll, CompileMzt, CompileCompatible, RunSource, RunWithData
};

struct Editor {
    HWND window{};
    HWND text{};
    HWND status{};
    HFONT font{};
    std::filesystem::path path;
    std::string importedMzt;
    bool dirty{};

};

void Refresh(Editor& editor) {
    std::wstring title = editor.path.empty() ? L"無題" : editor.path.filename().wstring();
    if (editor.dirty) title += L" *";
    title += L" - WICSエディタ " WICS_VERSION_TEXT;
    SetWindowTextW(editor.window, title.c_str());

    DWORD position = 0;
    SendMessageW(editor.text, EM_GETSEL, 0, reinterpret_cast<LPARAM>(&position));
    const auto line = SendMessageW(editor.text, EM_LINEFROMCHAR, position, 0);
    const auto start = SendMessageW(editor.text, EM_LINEINDEX, line, 0);
    const std::wstring status = L"MZ-80B    |    WICS MZT    |    "
        + std::to_wstring(line + 1) + L" 行  " + std::to_wstring(position - start + 1) + L" 桁";
    SendMessageW(editor.status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(status.c_str()));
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

std::wstring ReadEditorText(HWND text) {
    const int length = GetWindowTextLengthW(text);
    std::wstring content(length + 1, L'\0');
    content.resize(GetWindowTextW(text, content.data(), length + 1));
    return content;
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

std::filesystem::path ChooseFile(const Editor& editor, bool save, const wchar_t* filter = MztFilter,
    const wchar_t* title = nullptr) {
    wchar_t buffer[MAX_PATH]{};
    if (save && !editor.path.empty()) {
        auto suggestion = editor.path.filename();
        if (filter == MztFilter) suggestion.replace_extension(L".mzt");
        if (filter == ObjectFilter) suggestion = suggestion.stem().wstring() + L"-80B.mzt";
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
        if (target != editor.path || editor.importedMzt.empty()
            || wics::DecodeMztSource(editor.importedMzt) != source) {
            auto image = wics::EncodeMztSource(source, target.stem().wstring());
            WriteFileBytes(target, image);
            editor.importedMzt = std::move(image);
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
    try {
        image = ReadFileBytes(path, 128 + 0xFFFF);
        content = wics::ToEditorCharacters(wics::DecodeMztSource(image));
    } catch (const std::exception&) {
        MessageBoxW(editor.window,
            L"MZ-80B版WICSのソースMZTを読み込めませんでした。ソース形式・データ長・命令トークンを確認してください。",
            L"WICS エディタ", MB_ICONERROR);
        return;
    }
    if (!SetDocument(editor, content, path)) {
        MessageBoxW(editor.window, L"読み込んだソースを編集欄に表示できませんでした。",
            L"WICS エディタ", MB_ICONERROR);
        return;
    }
    editor.importedMzt = std::move(image);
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
        const auto runtime = wics::Wics80BRuntime;
        auto image = mode == CompileMzt
            ? wics::Compile80B(text, L"WICS", runtime)
            : wics::CompileCompatible80B(text, runtime, editor.importedMzt);
        const auto path = ChooseFile(editor, true, ObjectFilter, L"MZ-80B / TS-1000 実行用 MZT を保存");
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
        const auto header = wics::EncodeMztSource({}, path.stem().wstring());
        image.replace(1, 17, header, 1, 17);
        WriteFileBytes(path, image);
    } catch (const std::invalid_argument& error) {
        const std::string_view detail = error.what();
        const std::wstring message = L"MZ-80B用にコンパイルできませんでした。\n\n"
            + std::wstring(detail.begin(), detail.end());
        MessageBoxW(editor.window, message.c_str(), L"WICS エディタ", MB_ICONERROR);
    } catch (const std::exception&) {
        MessageBoxW(editor.window, L"ランタイムの読み込み、または実行用MZTの保存に失敗しました。",
            L"WICS エディタ", MB_ICONERROR);
    }
}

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
    AppendMenuW(compile, MF_STRING, CompileMzt, L"Windows版コンパイラ(&W)…");
    AppendMenuW(compile, MF_STRING, CompileCompatible, L"WICSCOMP互換 2パス（試験版）(&2)…");
    AppendMenuW(file, MF_POPUP, reinterpret_cast<UINT_PTR>(compile), L"MZ-80B / TS-1000用にコンパイル(&B)");
    AppendMenuW(file, MF_STRING, Exit, L"終了(&X)");
    AppendMenuW(edit, MF_STRING, Undo, L"元に戻す(&U)\tCtrl+Z");
    AppendMenuW(edit, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(edit, MF_STRING, Cut, L"切り取り(&T)\tCtrl+X");
    AppendMenuW(edit, MF_STRING, Copy, L"コピー(&C)\tCtrl+C");
    AppendMenuW(edit, MF_STRING, Paste, L"貼り付け(&P)\tCtrl+V");
    AppendMenuW(edit, MF_STRING, SelectAll, L"すべて選択(&A)\tCtrl+A");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(file), L"ファイル(&F)");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(edit), L"編集(&E)");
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
        editor->font = CreateFontW(-18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
            FIXED_PITCH | FF_MODERN, L"ＭＳ ゴシック");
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
        MoveWindow(editor->text, 0, 0, LOWORD(lParam),
            (std::max)(0L, HIWORD(lParam) - (status.bottom - status.top)), TRUE);
        return 0;
    }
    case WM_SETFOCUS:
        SetFocus(editor->text);
        return 0;
    case WM_DROPFILES:
        OpenDrop(*editor, reinterpret_cast<HDROP>(wParam));
        return 0;
    case WM_COMMAND:
        if (lParam && reinterpret_cast<HWND>(lParam) == editor->text) {
            if (HIWORD(wParam) == EN_CHANGE) {
                editor->dirty = true;
                Refresh(*editor);
            }
            return 0;
        }
        switch (LOWORD(wParam)) {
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
                OpenWicsScreen(window, source);
                return 0;
            }
            const auto path = ChooseFile(*editor, false, DataFilter, L"実行前に読み込むデータMZT");
            if (path.empty()) return 0;
            try {
                const auto data = ReadFileBytes(path, 128 + 0xFFFF);
                OpenWicsScreen(window, source, data);
            } catch (const std::exception&) {
                MessageBoxW(window, L"データMZTを読み込めませんでした。", L"WICS", MB_ICONERROR);
            }
            return 0;
        }
        case NewFile: if (CanClose(*editor)) SetDocument(*editor, {}, {}); break;
        case OpenDocument: Open(*editor, ChooseFile(*editor, false)); break;
        case CompileMzt: Compile(*editor); break;
        case CompileCompatible: Compile(*editor, CompileCompatible); break;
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
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    windowClass.lpszClassName = L"WicsEditor";
    if (!RegisterClassW(&windowClass)) return 1;

    Editor editor;
    HMENU menu = CreateEditorMenu();
    const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"WICS エディタ",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 900, 620,
        nullptr, menu, instance, &editor);
    if (!window) {
        DestroyMenu(menu);
        if (editor.font) DeleteObject(editor.font);
        return 1;
    }
    ACCEL keys[] = {
        {FVIRTKEY | FCONTROL, 'N', NewFile}, {FVIRTKEY | FCONTROL, 'O', OpenDocument},
        {FVIRTKEY | FCONTROL, 'S', SaveFile}, {FVIRTKEY | FCONTROL | FSHIFT, 'S', SaveAs},
        {FVIRTKEY | FCONTROL, 'A', SelectAll}, {FVIRTKEY, VK_F5, RunSource}
    };
    const HACCEL accelerators = CreateAcceleratorTableW(keys, ARRAYSIZE(keys));
    ShowWindow(window, show);
    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (message.hwnd == editor.text && message.message == WM_SYSKEYDOWN
            && (message.lParam & (1L << 29)) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            const wchar_t input[] = {AltCharacter(message.wParam, (GetKeyState(VK_SHIFT) & 0x8000) != 0), 0};
            if (input[0]) {
                SendMessageW(editor.text, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(input));
                continue;
            }
        }
        const bool editorMessage = message.hwnd == window || IsChild(window, message.hwnd);
        if (!editorMessage || !accelerators || !TranslateAcceleratorW(window, accelerators, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (accelerators) DestroyAcceleratorTable(accelerators);
    if (editor.font) DeleteObject(editor.font);
    return result == -1 ? 1 : static_cast<int>(message.wParam);
}

