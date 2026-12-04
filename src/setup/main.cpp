#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum class UiLang : uint8_t {
    En = 0,
    ZhCN = 1,
    ZhTW = 2,
};

UiLang DetectUiLang() noexcept {
    const LANGID lang_id = ::GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang_id) == LANG_CHINESE) {
        const WORD sub = SUBLANGID(lang_id);
        if (sub == SUBLANG_CHINESE_TRADITIONAL ||
            sub == SUBLANG_CHINESE_HONGKONG ||
            sub == SUBLANG_CHINESE_MACAU) {
            return UiLang::ZhTW;
        }
        return UiLang::ZhCN;
    }
    return UiLang::En;
}

void WriteConsoleLine(HANDLE hOut, std::wstring_view text) noexcept {
    if (hOut == nullptr || hOut == INVALID_HANDLE_VALUE) {
        return;
    }
    std::wstring line(text);
    line += L"\r\n";

    DWORD mode = 0;
    if (::GetConsoleMode(hOut, &mode) != FALSE) {
        DWORD written = 0;
        ::WriteConsoleW(hOut, line.c_str(), static_cast<DWORD>(line.size()), &written, nullptr);
        return;
    }

    const int utf8_len = ::WideCharToMultiByte(
        CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len > 0) {
        std::string utf8(static_cast<size_t>(utf8_len), '\0');
        ::WideCharToMultiByte(
            CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), utf8.data(), utf8_len, nullptr, nullptr);
        DWORD written = 0;
        ::WriteFile(hOut, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

std::wstring GetCurrentExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2, L'\0');
    }
}

std::wstring GetParentDirectory(std::wstring_view path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring_view::npos) {
        return {};
    }
    return std::wstring(path.substr(0, pos));
}

bool FileExists(const std::wstring& path) noexcept {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring QuoteWindowsArg(std::wstring_view arg) {
    const bool needs_quotes =
        arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        return std::wstring(arg);
    }

    std::wstring out;
    out.reserve(arg.size() + 4);
    out.push_back(L'"');

    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }

    out.push_back(L'"');
    return out;
}

std::wstring ResolveNativePowerShellPath() {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::wstring root = (len > 0 && len < std::size(win_dir)) ? std::wstring(win_dir, len) : L"C:\\Windows";

    const std::wstring sysnative = root + L"\\Sysnative\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (FileExists(sysnative)) {
        return sysnative;
    }
    const std::wstring system32 = root + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (FileExists(system32)) {
        return system32;
    }
    return L"powershell.exe";
}

bool IsDedicatedConsoleWindow() noexcept {
    DWORD pids[4]{};
    const DWORD count = ::GetConsoleProcessList(pids, static_cast<DWORD>(std::size(pids)));
    return count > 0 && count <= 1;
}

void WaitForAnyKeyIfDedicatedConsole(UiLang lang, HANDLE hOut) noexcept {
    if (!IsDedicatedConsoleWindow()) {
        return;
    }

    HANDLE hIn = ::GetStdHandle(STD_INPUT_HANDLE);
    DWORD in_mode = 0;
    if (hIn == nullptr || hIn == INVALID_HANDLE_VALUE || ::GetConsoleMode(hIn, &in_mode) == FALSE) {
        return;
    }

    WriteConsoleLine(hOut, L"");
    const wchar_t* prompt =
        (lang == UiLang::ZhCN)
            ? L"按任意键关闭此窗口..."
        : (lang == UiLang::ZhTW)
            ? L"按任意鍵關閉此視窗..."
            : L"Press any key to close this window...";
    WriteConsoleLine(hOut, prompt);

    ::FlushConsoleInputBuffer(hIn);
    INPUT_RECORD rec{};
    DWORD read = 0;
    while (::ReadConsoleInputW(hIn, &rec, 1, &read) != FALSE) {
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown != FALSE) {
            const WORD vk = rec.Event.KeyEvent.wVirtualKeyCode;
            if (vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU &&
                vk != VK_LWIN && vk != VK_RWIN && vk != VK_CAPITAL) {
                break;
            }
        }
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    ::SetConsoleTitleW(L"LiteShell Setup");

    const UiLang ui_lang = DetectUiLang();
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hErr = ::GetStdHandle(STD_ERROR_HANDLE);

    const std::wstring exe_path = GetCurrentExecutablePath();
    const std::wstring exe_dir = GetParentDirectory(exe_path);
    if (exe_dir.empty()) {
        WriteConsoleLine(hErr, L"[LiteShell Setup] Failed to resolve launcher directory.");
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    const std::wstring deploy_ps1 = exe_dir + L"\\Deploy.ps1";
    if (!FileExists(deploy_ps1)) {
        const wchar_t* missing_msg =
            (ui_lang == UiLang::ZhCN)
                ? L"[错误] 未在当前目录找到 Deploy.ps1，请先完整解压发布压缩包后再运行 LiteShell.Setup.exe。"
            : (ui_lang == UiLang::ZhTW)
                ? L"[錯誤] 未在目前目錄找到 Deploy.ps1，請先完整解壓縮發佈壓縮檔後再執行 LiteShell.Setup.exe。"
                : L"[Error] Deploy.ps1 was not found next to LiteShell.Setup.exe. Please extract the full package archive first.";
        WriteConsoleLine(hErr, missing_msg);
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    const std::wstring ps_exe = ResolveNativePowerShellPath();

    std::wstring cmd_line;
    cmd_line += QuoteWindowsArg(ps_exe);
    cmd_line += L" -NoProfile -ExecutionPolicy Bypass -File ";
    cmd_line += QuoteWindowsArg(deploy_ps1);
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr) {
            cmd_line.push_back(L' ');
            cmd_line += QuoteWindowsArg(argv[i]);
        }
    }

    // Let child PowerShell handle Ctrl+C while the launcher waits for it to finish.
    ::SetConsoleCtrlHandler(nullptr, TRUE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back(L'\0');

    const BOOL created = ::CreateProcessW(
        ps_exe.c_str(),
        mutable_cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        0,
        nullptr,
        exe_dir.c_str(),
        &si,
        &pi);

    if (created == FALSE) {
        const DWORD err = ::GetLastError();
        std::wstring msg =
            (ui_lang == UiLang::ZhCN)
                ? L"[错误] 启动 PowerShell 失败，错误码: "
            : (ui_lang == UiLang::ZhTW)
                ? L"[錯誤] 啟動 PowerShell 失敗，錯誤碼: "
                : L"[Error] Failed to start Windows PowerShell. Win32 error: ";
        msg += std::to_wstring(err);
        WriteConsoleLine(hErr, msg);
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    ::WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exit_code = 0;
    if (::GetExitCodeProcess(pi.hProcess, &exit_code) == FALSE) {
        exit_code = 1;
    }

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
    return static_cast<int>(exit_code);
}
