#include "shell_view/FileOperationEngine.h"
#include "shell_view/PortableDeviceManager.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/GlobalMemoryGuard.h"
#include "os/system/ProcessLauncher.h"
#include "ui/controls/MessageDialogWindow.h"

#include <commctrl.h>
#include <propkey.h>
#include <shellapi.h>
#include <sherrors.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winioctl.h>

namespace liteshell::shell_view {

namespace {

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

#ifndef SYMLINK_FLAG_RELATIVE
#define SYMLINK_FLAG_RELATIVE 0x00000001
#endif

struct NtReparseDataBuffer {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union {
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG Flags;
            WCHAR PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR PathBuffer[1];
        } MountPointReparseBuffer;
        struct {
            UCHAR DataBuffer[1];
        } GenericReparseBuffer;
    };
};

static_assert(offsetof(NtReparseDataBuffer, SymbolicLinkReparseBuffer.PathBuffer) == 20);
static_assert(offsetof(NtReparseDataBuffer, MountPointReparseBuffer.PathBuffer) == 16);

std::atomic<bool> g_suppress_reparse_delete_confirm{false};

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = str[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return StartsWithIgnoreCase(a, b);
}

[[nodiscard]] bool IsProtectedVirtualNodePath(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    if (StartsWithIgnoreCase(path, L"shell:") || path.starts_with(L"::{") ||
        PortableDeviceManager::IsPortableDevicePath(path)) {
        return true;
    }
    return EqualsIgnoreCase(path, kVirtualPathRecycleBin) ||
           EqualsIgnoreCase(path, kClsidRecycleBin) ||
           EqualsIgnoreCase(path, kVirtualPathThisPc) ||
           EqualsIgnoreCase(path, kClsidThisPc) ||
           EqualsIgnoreCase(path, kVirtualPathUserFiles) ||
           EqualsIgnoreCase(path, kClsidUserFiles) ||
           EqualsIgnoreCase(path, kVirtualPathNetwork) ||
           EqualsIgnoreCase(path, kClsidNetwork) ||
           EqualsIgnoreCase(path, kVirtualPathDesktop) ||
           IsLinuxWslRootPath(path) ||
           IsUncHostRootPath(path) ||
           IsUncShareRootPath(path);
}

[[nodiscard]] std::wstring EncodeUtf16LeBase64(std::wstring_view script) {
    static constexpr wchar_t kTable[] =
        L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto* bytes = reinterpret_cast<const uint8_t*>(script.data());
    const size_t byte_len = script.size() * sizeof(wchar_t);
    std::wstring out;
    out.reserve(((byte_len + 2) / 3) * 4);

    size_t i = 0;
    while (i + 3 <= byte_len) {
        const uint32_t triple =
            (static_cast<uint32_t>(bytes[i]) << 16) |
            (static_cast<uint32_t>(bytes[i + 1]) << 8) |
            static_cast<uint32_t>(bytes[i + 2]);
        out.push_back(kTable[(triple >> 18) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12) & 0x3Fu]);
        out.push_back(kTable[(triple >> 6) & 0x3Fu]);
        out.push_back(kTable[triple & 0x3Fu]);
        i += 3;
    }

    const size_t rem = byte_len - i;
    if (rem == 1) {
        const uint32_t triple = static_cast<uint32_t>(bytes[i]) << 16;
        out.push_back(kTable[(triple >> 18) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12) & 0x3Fu]);
        out.push_back(L'=');
        out.push_back(L'=');
    } else if (rem == 2) {
        const uint32_t triple =
            (static_cast<uint32_t>(bytes[i]) << 16) |
            (static_cast<uint32_t>(bytes[i + 1]) << 8);
        out.push_back(kTable[(triple >> 18) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12) & 0x3Fu]);
        out.push_back(kTable[(triple >> 6) & 0x3Fu]);
        out.push_back(L'=');
    }
    return out;
}

[[nodiscard]] bool HasUnsafeElevatedPathChars(std::wstring_view s) noexcept {
    for (const wchar_t ch : s) {
        if (ch == L'"' || ch == L'\r' || ch == L'\n' || ch == L'\0') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring EscapePowerShellSingleQuoted(std::wstring_view raw) {
    std::wstring escaped;
    escaped.reserve(raw.size() + 4);
    for (const wchar_t ch : raw) {
        // Windows PowerShell 5.1 treats ASCII '\'' and Unicode smart quotes U+2018..U+201B
        // as single-quote string delimiters; doubling them escapes them verbatim.
        if (ch == L'\'' || (ch >= 0x2018 && ch <= 0x201B)) {
            escaped.push_back(ch);
            escaped.push_back(ch);
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

[[nodiscard]] bool RunElevatedPowerShellScriptSync(std::wstring_view ps_script, HWND owner_hwnd) {
    const std::wstring encoded = EncodeUtf16LeBase64(ps_script);
    const std::wstring params =
        L"-NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " + encoded;

    wchar_t sys_dir[MAX_PATH]{};
    std::wstring ps_exe = L"powershell.exe";
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len > 0 && sys_len < MAX_PATH) {
        ps_exe = std::wstring(sys_dir, sys_len) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) ? owner_hwnd : nullptr;
    sei.lpVerb = L"runas";
    sei.lpFile = ps_exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!::ShellExecuteExW(&sei)) {
        return false;
    }
    DWORD exit_code = 1;
    if (sei.hProcess != nullptr) {
        ::WaitForSingleObject(sei.hProcess, 30000);
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
        ::CloseHandle(sei.hProcess);
    }
    return exit_code == 0;
}

[[nodiscard]] std::wstring NormalizeNtReparseTargetToWin32(
    std::wstring_view subst_name,
    std::wstring_view print_name,
    bool is_relative_symlink,
    bool& out_is_volume_mount) {
    out_is_volume_mount = false;
    if (is_relative_symlink) {
        return !print_name.empty() ? std::wstring(print_name) : std::wstring(subst_name);
    }

    if (StartsWithIgnoreCase(subst_name, L"\\??\\Volume{") ||
        StartsWithIgnoreCase(subst_name, L"\\\\?\\Volume{")) {
        out_is_volume_mount = true;
        std::wstring vol = L"\\\\?\\" + std::wstring(subst_name.substr(4));
        if (!vol.ends_with(L'\\')) {
            vol.push_back(L'\\');
        }
        return vol;
    }

    if (StartsWithIgnoreCase(subst_name, L"\\??\\UNC\\")) {
        return L"\\\\" + std::wstring(subst_name.substr(8));
    }
    if (StartsWithIgnoreCase(subst_name, L"\\??\\")) {
        return std::wstring(subst_name.substr(4));
    }
    if (!print_name.empty()) {
        return std::wstring(print_name);
    }
    return std::wstring(subst_name);
}

// Inspects whether clean_path itself (without following links) is IO_REPARSE_TAG_SYMLINK or
// IO_REPARSE_TAG_MOUNT_POINT. Excludes OneDrive/cloud placeholders, Dedup, WOF, etc.
[[nodiscard]] bool TryInspectTargetReparseLink(
    const std::wstring& clean_path,
    ReparseLinkSnapshot& out_snap) {
    out_snap = {};
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(clean_path);
    const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }

    HANDLE h = ::CreateFileW(
        ext_path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag_info, sizeof(tag_info))) {
        ::CloseHandle(h);
        return false;
    }

    if ((tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
        (tag_info.ReparseTag != IO_REPARSE_TAG_SYMLINK &&
         tag_info.ReparseTag != IO_REPARSE_TAG_MOUNT_POINT)) {
        ::CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> raw_buf(MAXIMUM_REPARSE_DATA_BUFFER_SIZE, 0);
    DWORD bytes_returned = 0;
    const BOOL ok = ::DeviceIoControl(
        h,
        FSCTL_GET_REPARSE_POINT,
        nullptr,
        0,
        raw_buf.data(),
        static_cast<DWORD>(raw_buf.size()),
        &bytes_returned,
        nullptr);
    ::CloseHandle(h);

    if (!ok || bytes_returned < offsetof(NtReparseDataBuffer, MountPointReparseBuffer.PathBuffer)) {
        return false;
    }

    raw_buf.resize(bytes_returned);
    const auto* rdb = reinterpret_cast<const NtReparseDataBuffer*>(raw_buf.data());
    if (rdb->ReparseTag != IO_REPARSE_TAG_SYMLINK &&
        rdb->ReparseTag != IO_REPARSE_TAG_MOUNT_POINT) {
        return false;
    }

    out_snap.reparse_tag = rdb->ReparseTag;
    out_snap.original_attributes = tag_info.FileAttributes;
    out_snap.is_directory = (tag_info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

    std::wstring subst_name;
    std::wstring print_name;
    if (rdb->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        if (bytes_returned < offsetof(NtReparseDataBuffer, SymbolicLinkReparseBuffer.PathBuffer)) {
            return false;
        }
        const auto& sym = rdb->SymbolicLinkReparseBuffer;
        out_snap.symlink_flags = sym.Flags;
        const auto* base = reinterpret_cast<const uint8_t*>(sym.PathBuffer);
        const size_t avail = bytes_returned - offsetof(NtReparseDataBuffer, SymbolicLinkReparseBuffer.PathBuffer);
        if (static_cast<size_t>(sym.SubstituteNameOffset) + sym.SubstituteNameLength <= avail) {
            subst_name.assign(
                reinterpret_cast<const wchar_t*>(base + sym.SubstituteNameOffset),
                sym.SubstituteNameLength / sizeof(wchar_t));
        }
        if (static_cast<size_t>(sym.PrintNameOffset) + sym.PrintNameLength <= avail) {
            print_name.assign(
                reinterpret_cast<const wchar_t*>(base + sym.PrintNameOffset),
                sym.PrintNameLength / sizeof(wchar_t));
        }
    } else {
        const auto& mp = rdb->MountPointReparseBuffer;
        const auto* base = reinterpret_cast<const uint8_t*>(mp.PathBuffer);
        const size_t avail = bytes_returned - offsetof(NtReparseDataBuffer, MountPointReparseBuffer.PathBuffer);
        if (static_cast<size_t>(mp.SubstituteNameOffset) + mp.SubstituteNameLength <= avail) {
            subst_name.assign(
                reinterpret_cast<const wchar_t*>(base + mp.SubstituteNameOffset),
                mp.SubstituteNameLength / sizeof(wchar_t));
        }
        if (static_cast<size_t>(mp.PrintNameOffset) + mp.PrintNameLength <= avail) {
            print_name.assign(
                reinterpret_cast<const wchar_t*>(base + mp.PrintNameOffset),
                mp.PrintNameLength / sizeof(wchar_t));
        }
    }

    const bool is_rel =
        (out_snap.reparse_tag == IO_REPARSE_TAG_SYMLINK) &&
        ((out_snap.symlink_flags & SYMLINK_FLAG_RELATIVE) != 0);
    out_snap.target_print_or_subst = NormalizeNtReparseTargetToWin32(
        subst_name, print_name, is_rel, out_snap.is_volume_mount_point);
    out_snap.raw_reparse_buffer = std::move(raw_buf);
    return true;
}

[[nodiscard]] bool ConfirmReparseLinkUnlinkDialog(HWND owner_hwnd) {
    if (g_suppress_reparse_delete_confirm.load(std::memory_order_acquire)) {
        return true;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) ? owner_hwnd : nullptr;
    dlg.tone = ui::MessageDialogTone::Info;
    dlg.title = is_en
        ? L"Remove Symbolic Link / Mount Point"
        : std::wstring(ZhUiC(L"移除符号链接 / 挂载点"));
    dlg.subtitle = is_en
        ? L"Only the link itself will be removed"
        : std::wstring(ZhUiC(L"仅移除链接本身，目标目录不受影响"));
    dlg.message = is_en
        ? L"Symbolic links and mount points bypass the Recycle Bin so target files are never accidentally deleted.\n\nYou can still press Ctrl+Z during this session to recreate the link in place."
        : std::wstring(ZhUiC(L"为保护源目录数据安全，符号链接与挂载点不会进入回收站（仅摘除链接自身，目标文件完好无损）。\n\n本次会话内仍可随时按 Ctrl+Z 在原位恢复该链接。"));
    dlg.checkbox_label = is_en
        ? L"Do not show this confirmation again"
        : std::wstring(ZhUiC(L"本次会话不再提示"));
    dlg.buttons = {
        {IDYES, is_en ? L"Remove Link" : std::wstring(ZhUiC(L"移除链接")), ui::MessageDialogButtonStyle::Primary},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Secondary},
    };
    dlg.default_button_id = IDYES;
    dlg.cancel_button_id = IDCANCEL;

    const ui::MessageDialogResult res = ui::MessageDialogWindow::ShowModal(dlg);
    if (res.button_id == IDYES && res.checkbox_checked) {
        g_suppress_reparse_delete_confirm.store(true, std::memory_order_release);
    }
    return res.button_id == IDYES;
}

void StripReadOnlyOnReparseNodeOnly(const std::wstring& ext_path) noexcept {
    HANDLE h_attr = ::CreateFileW(
        ext_path.c_str(),
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h_attr != INVALID_HANDLE_VALUE) {
        FILE_BASIC_INFO fbi{};
        if (::GetFileInformationByHandleEx(h_attr, FileBasicInfo, &fbi, sizeof(fbi)) &&
            (fbi.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
            fbi.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
            if (fbi.FileAttributes == 0) {
                fbi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
            }
            (void)::SetFileInformationByHandle(h_attr, FileBasicInfo, &fbi, sizeof(fbi));
        }
        ::CloseHandle(h_attr);
    }
}

void RestoreAttributesOnReparseNodeOnly(
    const std::wstring& ext_path,
    uint32_t original_attributes) noexcept {
    constexpr uint32_t kPreservedMask = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
    const uint32_t preserve = (original_attributes & kPreservedMask);
    if (preserve == 0) {
        return;
    }
    HANDLE h_attr = ::CreateFileW(
        ext_path.c_str(),
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h_attr != INVALID_HANDLE_VALUE) {
        FILE_BASIC_INFO fbi{};
        if (::GetFileInformationByHandleEx(h_attr, FileBasicInfo, &fbi, sizeof(fbi))) {
            fbi.FileAttributes |= preserve;
            (void)::SetFileInformationByHandle(h_attr, FileBasicInfo, &fbi, sizeof(fbi));
        }
        ::CloseHandle(h_attr);
    }
}

[[nodiscard]] bool UnlinkSingleReparseNode(
    const std::wstring& clean_path,
    const ReparseLinkSnapshot& snap,
    HWND owner_hwnd,
    bool& out_user_cancelled_uac) {
    out_user_cancelled_uac = false;
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(clean_path);

    // Step 1: Strip Read-Only on the link node itself (never touches target!)
    StripReadOnlyOnReparseNodeOnly(ext_path);

    // Step 2: Unlink node via appropriate Win32 primitive
    BOOL removed = FALSE;
    DWORD last_err = ERROR_SUCCESS;
    if (snap.is_volume_mount_point) {
        std::wstring mount_dir = clean_path;
        if (!mount_dir.ends_with(L'\\')) {
            mount_dir.push_back(L'\\');
        }
        removed = ::DeleteVolumeMountPointW(mount_dir.c_str());
        last_err = removed ? ERROR_SUCCESS : ::GetLastError();
        if (removed) {
            // Remove empty mount folder if nothing is inside it
            (void)::RemoveDirectoryW(ext_path.c_str());
        } else if (last_err != ERROR_ACCESS_DENIED && last_err != ERROR_PRIVILEGE_NOT_HELD) {
            removed = ::RemoveDirectoryW(ext_path.c_str());
            last_err = removed ? ERROR_SUCCESS : ::GetLastError();
        }
    } else if (snap.is_directory) {
        removed = ::RemoveDirectoryW(ext_path.c_str());
        last_err = removed ? ERROR_SUCCESS : ::GetLastError();
    } else {
        removed = ::DeleteFileW(ext_path.c_str());
        last_err = removed ? ERROR_SUCCESS : ::GetLastError();
    }

    // Step 3: Elevated helper fallback on ERROR_ACCESS_DENIED / ERROR_PRIVILEGE_NOT_HELD
    if (!removed && (last_err == ERROR_ACCESS_DENIED || last_err == ERROR_PRIVILEGE_NOT_HELD)) {
        if (HasUnsafeElevatedPathChars(clean_path)) {
            return false;
        }
        const std::wstring escaped = EscapePowerShellSingleQuoted(clean_path);
        std::wstring script;
        if (snap.is_volume_mount_point) {
            std::wstring slash_p = clean_path;
            if (!slash_p.ends_with(L'\\')) slash_p.push_back(L'\\');
            script = L"$env:__LS_M = '" + EscapePowerShellSingleQuoted(slash_p) +
                     L"'; $env:__LS_P = '" + escaped +
                     L"'; & mountvol.exe $env:__LS_M /D; & cmd.exe /d /v:on /c 'rmdir \\\"!__LS_P!\\\" >nul 2>&1'; exit 0";
        } else if (snap.is_directory) {
            script = L"$env:__LS_P = '" + escaped +
                     L"'; & cmd.exe /d /v:on /c 'attrib -r \\\"!__LS_P!\\\" /l >nul 2>&1 & rmdir \\\"!__LS_P!\\\"'; exit $LASTEXITCODE";
        } else {
            script = L"$env:__LS_P = '" + escaped +
                     L"'; & cmd.exe /d /v:on /c 'attrib -r \\\"!__LS_P!\\\" /l >nul 2>&1 & del /f /q \\\"!__LS_P!\\\"'; exit $LASTEXITCODE";
        }

        if (!RunElevatedPowerShellScriptSync(script, owner_hwnd)) {
            if (::GetLastError() == ERROR_CANCELLED) {
                out_user_cancelled_uac = true;
            }
            return false;
        }
        ReparseLinkSnapshot verify_snap{};
        removed = !TryInspectTargetReparseLink(clean_path, verify_snap);
    }

    if (removed) {
        ::SHChangeNotify(
            snap.is_directory ? SHCNE_RMDIR : SHCNE_DELETE,
            SHCNF_PATHW,
            clean_path.c_str(),
            nullptr);
        return true;
    }
    return false;
}

[[nodiscard]] bool RestoreSingleReparseNode(
    const std::wstring& clean_path,
    const ReparseLinkSnapshot& snap,
    HWND owner_hwnd) {
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(clean_path);
    bool restored = false;
    DWORD last_err = ERROR_SUCCESS;

    if (snap.reparse_tag == IO_REPARSE_TAG_SYMLINK) {
        const DWORD base_flags = snap.is_directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
        if (::CreateSymbolicLinkW(
                ext_path.c_str(),
                snap.target_print_or_subst.c_str(),
                base_flags | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != FALSE) {
            restored = true;
        } else {
            last_err = ::GetLastError();
            if (last_err == ERROR_INVALID_PARAMETER) {
                if (::CreateSymbolicLinkW(
                        ext_path.c_str(),
                        snap.target_print_or_subst.c_str(),
                        base_flags) != FALSE) {
                    restored = true;
                } else {
                    last_err = ::GetLastError();
                }
            }
        }

        if (!restored && (last_err == ERROR_PRIVILEGE_NOT_HELD || last_err == ERROR_ACCESS_DENIED)) {
            if (!HasUnsafeElevatedPathChars(clean_path) &&
                !HasUnsafeElevatedPathChars(snap.target_print_or_subst)) {
                const std::wstring mk_flag = snap.is_directory ? L"/D " : L"";
                const std::wstring script =
                    L"$env:__LS_L = '" + EscapePowerShellSingleQuoted(clean_path) +
                    L"'; $env:__LS_T = '" + EscapePowerShellSingleQuoted(snap.target_print_or_subst) +
                    L"'; & cmd.exe /d /v:on /c 'mklink " + mk_flag +
                    L"\\\"!__LS_L!\\\" \\\"!__LS_T!\\\"'; exit $LASTEXITCODE";
                restored = RunElevatedPowerShellScriptSync(script, owner_hwnd);
            }
        }
    } else if (snap.reparse_tag == IO_REPARSE_TAG_MOUNT_POINT) {
        if (snap.is_volume_mount_point) {
            (void)::CreateDirectoryW(ext_path.c_str(), nullptr);
            std::wstring mount_dir = clean_path;
            if (!mount_dir.ends_with(L'\\')) {
                mount_dir.push_back(L'\\');
            }
            if (::SetVolumeMountPointW(mount_dir.c_str(), snap.target_print_or_subst.c_str()) != FALSE) {
                restored = true;
            } else {
                last_err = ::GetLastError();
                if (last_err == ERROR_ACCESS_DENIED || last_err == ERROR_PRIVILEGE_NOT_HELD) {
                    if (!HasUnsafeElevatedPathChars(mount_dir) &&
                        !HasUnsafeElevatedPathChars(snap.target_print_or_subst)) {
                        const std::wstring script =
                            L"$env:__LS_L = '" + EscapePowerShellSingleQuoted(mount_dir) +
                            L"'; $env:__LS_V = '" + EscapePowerShellSingleQuoted(snap.target_print_or_subst) +
                            L"'; & cmd.exe /d /v:on /c 'mkdir \\\"!__LS_L!\\\" >nul 2>&1'; & mountvol.exe $env:__LS_L $env:__LS_V; exit $LASTEXITCODE";
                        restored = RunElevatedPowerShellScriptSync(script, owner_hwnd);
                    }
                }
            }
        } else {
            // NTFS Directory Junction: restore exact raw_reparse_buffer via FSCTL_SET_REPARSE_POINT
            if (::CreateDirectoryW(ext_path.c_str(), nullptr) != FALSE ||
                ::GetLastError() == ERROR_ALREADY_EXISTS) {
                HANDLE h_dir = ::CreateFileW(
                    ext_path.c_str(),
                    GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    nullptr);
                if (h_dir != INVALID_HANDLE_VALUE) {
                    DWORD bytes_ret = 0;
                    if (!snap.raw_reparse_buffer.empty() &&
                        ::DeviceIoControl(
                            h_dir,
                            FSCTL_SET_REPARSE_POINT,
                            const_cast<uint8_t*>(snap.raw_reparse_buffer.data()),
                            static_cast<DWORD>(snap.raw_reparse_buffer.size()),
                            nullptr,
                            0,
                            &bytes_ret,
                            nullptr) != FALSE) {
                        restored = true;
                    } else {
                        last_err = ::GetLastError();
                    }
                    ::CloseHandle(h_dir);
                } else {
                    last_err = ::GetLastError();
                }
            } else {
                last_err = ::GetLastError();
            }

            if (!restored && (last_err == ERROR_ACCESS_DENIED || last_err == ERROR_PRIVILEGE_NOT_HELD)) {
                if (!HasUnsafeElevatedPathChars(clean_path) &&
                    !HasUnsafeElevatedPathChars(snap.target_print_or_subst)) {
                    const std::wstring script =
                        L"$env:__LS_L = '" + EscapePowerShellSingleQuoted(clean_path) +
                        L"'; $env:__LS_T = '" + EscapePowerShellSingleQuoted(snap.target_print_or_subst) +
                        L"'; & cmd.exe /d /v:on /c 'rmdir \\\"!__LS_L!\\\" >nul 2>&1 & mklink /J \\\"!__LS_L!\\\" \\\"!__LS_T!\\\"'; exit $LASTEXITCODE";
                    restored = RunElevatedPowerShellScriptSync(script, owner_hwnd);
                }
            }
        }
    }

    if (restored) {
        RestoreAttributesOnReparseNodeOnly(ext_path, snap.original_attributes);
        ::SHChangeNotify(
            snap.is_directory ? SHCNE_MKDIR : SHCNE_CREATE,
            SHCNF_PATHW,
            clean_path.c_str(),
            nullptr);
    }
    return restored;
}

[[nodiscard]] std::wstring BuildUniqueShortcutPath(
    const std::wstring& dest_folder,
    std::wstring_view target_path,
    std::wstring_view desired_lnk_filename = {}) {
    if (!desired_lnk_filename.empty()) {
        std::filesystem::path candidate = std::filesystem::path(dest_folder) / desired_lnk_filename;
        if (::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(candidate.wstring()).c_str()) ==
            INVALID_FILE_ATTRIBUTES) {
            return candidate.wstring();
        }
    }

    std::wstring base_label;
    if (EqualsIgnoreCase(target_path, kVirtualPathThisPc) ||
        EqualsIgnoreCase(target_path, kClsidThisPc)) {
        base_label = std::wstring(Tr(StringId::DesktopThisPc));
    } else if (EqualsIgnoreCase(target_path, kVirtualPathRecycleBin) ||
               EqualsIgnoreCase(target_path, kClsidRecycleBin)) {
        base_label = std::wstring(Tr(StringId::DesktopRecycleBin));
    } else if (EqualsIgnoreCase(target_path, kVirtualPathUserFiles) ||
               EqualsIgnoreCase(target_path, kClsidUserFiles)) {
        base_label = std::wstring(Tr(StringId::DesktopUserFolder));
    } else if (EqualsIgnoreCase(target_path, kVirtualPathNetwork) ||
               EqualsIgnoreCase(target_path, kClsidNetwork)) {
        base_label = std::wstring(Tr(StringId::DesktopNetwork));
    } else if (IsLinuxWslRootPath(target_path)) {
        base_label = L"Linux";
    } else if (std::wstring unc_host; TryParseUncHostRootPath(target_path, &unc_host)) {
        base_label = std::move(unc_host);
    } else if (std::wstring unc_share;
               TryParseUncShareRootPath(target_path, nullptr, &unc_share)) {
        base_label = std::move(unc_share);
    } else {
        const std::filesystem::path tp(target_path);
        if (!tp.filename().empty()) {
            const std::wstring ext = tp.extension().wstring();
            if (DesktopNamespaceModel::IsNeverShowExtension(ext)) {
                base_label = tp.stem().wstring();
            } else {
                base_label = tp.filename().wstring();
            }
        }
    }
    for (wchar_t& ch : base_label) {
        if (ch == L':' || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'/' ||
            ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            ch = L'_';
        }
    }
    if (base_label.empty()) {
        // Handle drive roots like "C:\" -> "C"
        for (const wchar_t ch : target_path) {
            if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                (ch >= L'0' && ch <= L'9')) {
                base_label.push_back(ch);
            }
        }
        if (base_label.empty()) {
            base_label = L"Shortcut";
        }
    }

    const std::wstring suffix(TrZhEn(L" - 快捷方式", L" - Shortcut"));

    for (uint32_t idx = 1; idx <= 999; ++idx) {
        std::wstring file_name = base_label + suffix;
        if (idx > 1) {
            file_name += L" (" + std::to_wstring(idx) + L")";
        }
        file_name += L".lnk";
        const std::wstring full = (std::filesystem::path(dest_folder) / file_name).wstring();
        if (::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(full).c_str()) ==
            INVALID_FILE_ATTRIBUTES) {
            return full;
        }
    }
    return (std::filesystem::path(dest_folder) / (base_label + suffix + L".lnk")).wstring();
}

[[nodiscard]] HRESULT CreateSingleShortcutOnSta(
    const std::wstring& target_path,
    const std::wstring& dest_folder,
    HWND owner_hwnd,
    std::wstring& out_created_lnk,
    std::wstring_view explicit_lnk_name = {}) {
    out_created_lnk.clear();

    Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
    HRESULT hr = ::CoCreateInstance(
        CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link));
    if (FAILED(hr) || !shell_link) {
        return hr;
    }

    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(::SHParseDisplayName(target_path.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
        (void)shell_link->SetIDList(pidl);
        ::CoTaskMemFree(pidl);
    } else {
        hr = shell_link->SetPath(target_path.c_str());
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (!target_path.starts_with(L"shell:") && !target_path.starts_with(L"::{")) {
        const std::wstring parent = std::filesystem::path(target_path).parent_path().wstring();
        if (!parent.empty()) {
            (void)shell_link->SetWorkingDirectory(parent.c_str());
        }
    }

    Microsoft::WRL::ComPtr<IPersistFile> persist_file;
    hr = shell_link.As(&persist_file);
    if (FAILED(hr) || !persist_file) {
        return hr;
    }

    const std::wstring final_lnk_path =
        BuildUniqueShortcutPath(dest_folder, target_path, explicit_lnk_name);
    hr = persist_file->Save(final_lnk_path.c_str(), TRUE);
    if (SUCCEEDED(hr)) {
        out_created_lnk = final_lnk_path;
        ::SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, final_lnk_path.c_str(), nullptr);
        return S_OK;
    }

    // Protected folder fallback (e.g. Public\Desktop or Program Files): save to %TEMP% and move via IFileOperation with UAC!
    if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        wchar_t temp_dir[MAX_PATH + 1]{};
        if (::GetTempPathW(MAX_PATH, temp_dir) > 0) {
            const std::wstring temp_lnk =
                (std::filesystem::path(temp_dir) /
                 (L"ls_sc_" + std::to_wstring(::GetTickCount64()) + L".lnk"))
                    .wstring();
            if (SUCCEEDED(persist_file->Save(temp_lnk.c_str(), TRUE))) {
                Microsoft::WRL::ComPtr<IFileOperation> file_op;
                if (SUCCEEDED(::CoCreateInstance(
                        CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op))) &&
                    file_op) {
                    if (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) {
                        (void)file_op->SetOwnerWindow(owner_hwnd);
                    }
                    (void)file_op->SetOperationFlags(
                        FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT);
                    Microsoft::WRL::ComPtr<IShellItem> src_item;
                    Microsoft::WRL::ComPtr<IShellItem> dst_folder;
                    if (SUCCEEDED(::SHCreateItemFromParsingName(
                            temp_lnk.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                        SUCCEEDED(::SHCreateItemFromParsingName(
                            dest_folder.c_str(), nullptr, IID_PPV_ARGS(&dst_folder))) &&
                        src_item && dst_folder) {
                        const std::wstring lnk_name =
                            std::filesystem::path(final_lnk_path).filename().wstring();
                        if (SUCCEEDED(file_op->MoveItem(
                                src_item.Get(), dst_folder.Get(), lnk_name.c_str(), nullptr))) {
                            const HRESULT hr_op = file_op->PerformOperations();
                            BOOL aborted = FALSE;
                            (void)file_op->GetAnyOperationsAborted(&aborted);
                            if (SUCCEEDED(hr_op) && !aborted) {
                                out_created_lnk = final_lnk_path;
                                ::SHChangeNotify(
                                    SHCNE_CREATE, SHCNF_PATHW, final_lnk_path.c_str(), nullptr);
                                return S_OK;
                            }
                            hr = aborted ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : hr_op;
                        }
                    }
                }
                (void)::DeleteFileW(temp_lnk.c_str());
            }
        }
    }
    return hr;
}

[[nodiscard]] std::wstring GetShellItemFileSystemPath(IShellItem* item) {
    if (!item) {
        return {};
    }
    PWSTR psz_path = nullptr;
    std::wstring result;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) && psz_path != nullptr) {
        result = psz_path;
        ::CoTaskMemFree(psz_path);
    }
    return result;
}

// Progress sink capturing actual post-operation paths (e.g. "- 副本" collision-renamed paths)
[[nodiscard]] bool IsFileOpItemCommitted(HRESULT hr) noexcept {
    if (FAILED(hr) || hr == S_FALSE) {
        return false;
    }
    switch (hr) {
        case COPYENGINE_S_NOT_HANDLED:
        case COPYENGINE_S_USER_RETRY:
        case COPYENGINE_S_USER_IGNORED:
        case COPYENGINE_S_DONT_PROCESS_CHILDREN:
        case COPYENGINE_S_ALREADY_DONE:
        case COPYENGINE_S_PENDING:
        case COPYENGINE_S_CLOSE_PROGRAM:
        case COPYENGINE_S_PROGRESS_PAUSE:
            return false;
        default:
            return true;
    }
}

[[nodiscard]] bool IsFileOpMergeOrReplaceCommit(HRESULT hr) noexcept {
    return hr == COPYENGINE_S_MERGE || hr == COPYENGINE_S_YES;
}

class FileOpSink final : public IFileOperationProgressSink {
public:
    FileOpSink() = default;

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IFileOperationProgressSink)) {
            *ppv = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG c = ::InterlockedDecrement(&ref_count_);
        if (c == 0) {
            delete this;
        }
        return c;
    }

    // IFileOperationProgressSink
    STDMETHODIMP StartOperations() override { return S_OK; }
    STDMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }

    STDMETHODIMP PostRenameItem(
        DWORD,
        IShellItem* psiItem,
        LPCWSTR pszNewName,
        HRESULT hrRename,
        IShellItem* psiNewlyCreated) override {
        if (!IsFileOpItemCommitted(hrRename)) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        const std::wstring src = GetShellItemFileSystemPath(psiItem);
        std::wstring dst = GetShellItemFileSystemPath(psiNewlyCreated);
        if (dst.empty() && IsFileOpMergeOrReplaceCommit(hrRename) &&
            !src.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
            dst = (std::filesystem::path(src).parent_path() / pszNewName).wstring();
        }
        if (dst.empty()) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        created_paths.push_back(dst);
        pair_records.push_back(FileOpPairRecord{src, dst, std::nullopt});
        return S_OK;
    }

    STDMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }

    STDMETHODIMP PostMoveItem(
        DWORD,
        IShellItem* psiItem,
        IShellItem* psiDestinationFolder,
        LPCWSTR pszNewName,
        HRESULT hrMove,
        IShellItem* psiNewlyCreated) override {
        if (!IsFileOpItemCommitted(hrMove)) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        const std::wstring src = GetShellItemFileSystemPath(psiItem);
        std::wstring dst = GetShellItemFileSystemPath(psiNewlyCreated);
        if (dst.empty() && IsFileOpMergeOrReplaceCommit(hrMove)) {
            const std::wstring folder = GetShellItemFileSystemPath(psiDestinationFolder);
            if (!folder.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
                dst = (std::filesystem::path(folder) / pszNewName).wstring();
            } else if (!folder.empty() && !src.empty()) {
                dst = (std::filesystem::path(folder) / std::filesystem::path(src).filename()).wstring();
            }
        }
        if (dst.empty()) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        created_paths.push_back(dst);
        pair_records.push_back(FileOpPairRecord{src, dst, std::nullopt});
        return S_OK;
    }

    STDMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }

    STDMETHODIMP PostCopyItem(
        DWORD,
        IShellItem* psiItem,
        IShellItem* psiDestinationFolder,
        LPCWSTR pszNewName,
        HRESULT hrCopy,
        IShellItem* psiNewlyCreated) override {
        if (!IsFileOpItemCommitted(hrCopy)) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        const std::wstring src = GetShellItemFileSystemPath(psiItem);
        std::wstring dst = GetShellItemFileSystemPath(psiNewlyCreated);
        if (dst.empty() && IsFileOpMergeOrReplaceCommit(hrCopy)) {
            const std::wstring folder = GetShellItemFileSystemPath(psiDestinationFolder);
            if (!folder.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
                dst = (std::filesystem::path(folder) / pszNewName).wstring();
            } else if (!folder.empty() && !src.empty()) {
                dst = (std::filesystem::path(folder) / std::filesystem::path(src).filename()).wstring();
            }
        }
        if (dst.empty()) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        created_paths.push_back(dst);
        pair_records.push_back(FileOpPairRecord{src, dst, std::nullopt});
        return S_OK;
    }

    STDMETHODIMP PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }

    STDMETHODIMP PostDeleteItem(
        DWORD,
        IShellItem* psiItem,
        HRESULT hrDelete,
        IShellItem* psiNewlyCreated) override {
        if (!IsFileOpItemCommitted(hrDelete)) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        if (!capture_created_paths && !capture_pair_records) {
            return S_OK;
        }
        const std::wstring src = GetShellItemFileSystemPath(psiItem);
        if (!src.empty()) {
            if (capture_created_paths) {
                created_paths.push_back(src);
            }
            if (capture_pair_records) {
                const std::wstring recycled = GetShellItemFileSystemPath(psiNewlyCreated);
                pair_records.push_back(FileOpPairRecord{src, recycled, std::nullopt});
            }
        }
        return S_OK;
    }

    STDMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }

    STDMETHODIMP PostNewItem(
        DWORD,
        IShellItem* psiDestinationFolder,
        LPCWSTR pszNewName,
        LPCWSTR,
        DWORD dwFileAttributes,
        HRESULT hrNew,
        IShellItem* psiNewItem) override {
        if (!IsFileOpItemCommitted(hrNew)) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        std::wstring dst = GetShellItemFileSystemPath(psiNewItem);
        if (dst.empty()) {
            const std::wstring folder = GetShellItemFileSystemPath(psiDestinationFolder);
            if (!folder.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
                dst = (std::filesystem::path(folder) / pszNewName).wstring();
            }
        }
        if (dst.empty()) {
            any_item_failed_or_skipped = true;
            return S_OK;
        }
        created_paths.push_back(dst);
        FileOpPairRecord rec{};
        rec.result_path = dst;
        rec.is_directory = (dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        pair_records.push_back(std::move(rec));
        return S_OK;
    }

    STDMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    STDMETHODIMP ResetTimer() override { return S_OK; }
    STDMETHODIMP PauseTimer() override { return S_OK; }
    STDMETHODIMP ResumeTimer() override { return S_OK; }

    bool capture_created_paths = true;
    bool capture_pair_records = true;
    std::vector<std::wstring> created_paths;
    std::vector<FileOpPairRecord> pair_records;
    bool any_item_failed_or_skipped = false;

private:
    ~FileOpSink() = default;
    volatile LONG ref_count_ = 1;
};

[[nodiscard]] uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
           static_cast<uint64_t>(ft.dwLowDateTime);
}

void PostFolderRenamedOrMovedEvents(
    core::EventBus* event_bus,
    const std::vector<FileOpPairRecord>& records) {
    if (event_bus == nullptr || records.empty()) {
        return;
    }
    events::ShellPathsRenamedOrMovedEvent ev{};
    ev.pairs.reserve(records.size());
    for (const auto& rec : records) {
        const std::wstring& old_p = rec.source_path;
        const std::wstring& new_p = rec.result_path;
        if (old_p.empty() || new_p.empty()) {
            continue;
        }
        const DWORD attrs =
            ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(new_p).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        const bool case_only =
            (::CompareStringOrdinal(
                 old_p.c_str(), static_cast<int>(old_p.size()),
                 new_p.c_str(), static_cast<int>(new_p.size()),
                 TRUE) == CSTR_EQUAL);
        if (!case_only &&
            !old_p.starts_with(L"\\\\") &&
            old_p.size() >= 3 && std::iswalpha(old_p[0]) != 0 && old_p[1] == L':') {
            const wchar_t old_root[4] = {
                static_cast<wchar_t>(::towupper(old_p[0])), L':', L'\\', L'\0'};
            if (::GetDriveTypeW(old_root) != DRIVE_REMOTE) {
                const DWORD old_attrs =
                    ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(old_p).c_str());
                if (old_attrs != INVALID_FILE_ATTRIBUTES) {
                    continue;
                }
            }
        }
        events::ShellPathMovedPair pair{};
        pair.old_path = old_p;
        pair.new_path = new_p;
        pair.is_directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        ev.pairs.push_back(std::move(pair));
    }
    if (!ev.pairs.empty()) {
        event_bus->PostToMainThread(std::move(ev));
    }
}

[[nodiscard]] uint64_t GetCurrentSystemFileTime100ns() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    return FileTimeToU64(ft);
}

void CaptureCreatedItemBaseline(FileOpPairRecord& rec) noexcept {
    if (rec.result_path.empty()) {
        return;
    }
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(rec.result_path);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad) != FALSE) {
        rec.is_directory = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        rec.initial_write_time_100ns = FileTimeToU64(fad.ftLastWriteTime);
        rec.initial_file_size =
            (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
            static_cast<uint64_t>(fad.nFileSizeLow);
    }
}

[[nodiscard]] bool IsDirectoryNonEmpty(const std::wstring& dir_path) {
    std::wstring pattern = FileSystemUtils::ToExtendedLengthPath(dir_path);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern.push_back(L'\\');
    }
    pattern.push_back(L'*');

    WIN32_FIND_DATAW ffd{};
    HANDLE h_find = ::FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, 0);
    if (h_find == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool has_child = false;
    do {
        const wchar_t* name = ffd.cFileName;
        const bool is_dot =
            (name[0] == L'.' && name[1] == L'\0') ||
            (name[0] == L'.' && name[1] == L'.' && name[2] == L'\0');
        if (!is_dot) {
            has_child = true;
            break;
        }
    } while (::FindNextFileW(h_find, &ffd) != FALSE);

    ::FindClose(h_find);
    return has_child;
}

[[nodiscard]] bool HasDirectoryTreeModifiedAfter(
    const std::wstring& root_dir,
    uint64_t baseline_filetime_100ns) {
    if (baseline_filetime_100ns == 0) {
        return false;
    }
    // Allow 2s tolerance for FAT/exFAT timestamp granularity when comparing against copy finish time
    constexpr uint64_t kTimestampSlack100ns = 20'000'000ULL;
    const uint64_t threshold = baseline_filetime_100ns + kTimestampSlack100ns;

    std::vector<std::wstring> stack;
    stack.push_back(root_dir);
    size_t visited = 0;
    constexpr size_t kMaxInspectNodes = 512;

    while (!stack.empty() && visited < kMaxInspectNodes) {
        std::wstring cur = std::move(stack.back());
        stack.pop_back();

        std::wstring pattern = FileSystemUtils::ToExtendedLengthPath(cur);
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');

        WIN32_FIND_DATAW ffd{};
        HANDLE h_find = ::FindFirstFileExW(
            pattern.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, 0);
        if (h_find == INVALID_HANDLE_VALUE) {
            continue;
        }

        do {
            const wchar_t* name = ffd.cFileName;
            const bool is_dot =
                (name[0] == L'.' && name[1] == L'\0') ||
                (name[0] == L'.' && name[1] == L'.' && name[2] == L'\0');
            if (is_dot) {
                continue;
            }
            ++visited;
            if (FileTimeToU64(ffd.ftLastWriteTime) > threshold) {
                ::FindClose(h_find);
                return true;
            }
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                (ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                visited < kMaxInspectNodes) {
                std::wstring child_dir = cur;
                if (!child_dir.empty() && child_dir.back() != L'\\' && child_dir.back() != L'/') {
                    child_dir.push_back(L'\\');
                }
                child_dir += name;
                stack.push_back(std::move(child_dir));
            }
        } while (visited < kMaxInspectNodes && ::FindNextFileW(h_find, &ffd) != FALSE);

        ::FindClose(h_find);
    }
    return false;
}

[[nodiscard]] bool IsCreatedRecordModifiedByUser(
    UndoTransactionKind kind,
    const FileOpPairRecord& rec,
    uint64_t tx_filetime_100ns) {
    if (rec.result_path.empty()) {
        return false;
    }
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(rec.result_path);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad) == FALSE) {
        return false;
    }

    const uint64_t cur_write = FileTimeToU64(fad.ftLastWriteTime);
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (kind == UndoTransactionKind::NewItem) {
            return IsDirectoryNonEmpty(rec.result_path);
        }
        if (kind == UndoTransactionKind::Copy) {
            if (rec.initial_write_time_100ns != 0 && cur_write > rec.initial_write_time_100ns) {
                return true;
            }
            return HasDirectoryTreeModifiedAfter(rec.result_path, tx_filetime_100ns);
        }
        return false;
    }

    if (rec.initial_write_time_100ns == 0) {
        return false;
    }
    const uint64_t cur_size =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
        static_cast<uint64_t>(fad.nFileSizeLow);
    return (cur_size != rec.initial_file_size) || (cur_write != rec.initial_write_time_100ns);
}

[[nodiscard]] bool ConfirmModifiedItemUndoToRecycleBin(HWND owner_hwnd) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) ? owner_hwnd : nullptr;
    dlg.tone = ui::MessageDialogTone::Warning;
    dlg.title = is_en ? L"Confirm Undo" : std::wstring(ZhUiC(L"确认撤销"));
    dlg.message = is_en
        ? L"The created or copied item has been modified since creation (or contains files). Continuing will move it to the Recycle Bin."
        : std::wstring(ZhUiC(L"该文件或文件夹在创建后已被修改（或已包含内容），继续撤销将把它移入回收站。"));
    dlg.buttons = {
        {IDYES, is_en ? L"Continue Undo" : std::wstring(ZhUiC(L"继续撤销")), ui::MessageDialogButtonStyle::Secondary},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
    };
    dlg.default_button_id = IDCANCEL;
    dlg.cancel_button_id = IDCANCEL;
    return ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES;
}

[[nodiscard]] bool TrySplitParentAndChildName(
    std::wstring_view clean_path,
    std::wstring& out_parent,
    std::wstring& out_child) {
    const auto is_sep = [](wchar_t ch) noexcept { return ch == L'\\' || ch == L'/'; };
    while (clean_path.size() > 3 && is_sep(clean_path.back())) {
        clean_path.remove_suffix(1);
    }

    const bool is_drive_abs =
        clean_path.size() >= 3 &&
        ((clean_path[0] >= L'A' && clean_path[0] <= L'Z') ||
         (clean_path[0] >= L'a' && clean_path[0] <= L'z')) &&
        clean_path[1] == L':' &&
        is_sep(clean_path[2]);
    const bool is_unc_abs =
        clean_path.size() >= 5 && is_sep(clean_path[0]) && is_sep(clean_path[1]);
    if (!is_drive_abs && !is_unc_abs) {
        return false;
    }

    const size_t sep = clean_path.find_last_of(L"\\/");
    if (sep == std::wstring_view::npos || sep == 0 || sep + 1 >= clean_path.size()) {
        return false;
    }

    const std::wstring_view parent_view = clean_path.substr(0, sep);
    const std::wstring_view child_view = clean_path.substr(sep + 1);
    if (child_view.empty() || child_view == L"." || child_view == L"..") {
        return false;
    }

    if (is_unc_abs) {
        // Require non-empty "\\server\share" before child_view (reject "\\server", "\\server\share", "\\server\\share").
        const size_t server_end = parent_view.find_first_of(L"\\/", 2);
        if (server_end == std::wstring_view::npos || server_end <= 2 ||
            server_end + 1 >= parent_view.size() || is_sep(parent_view[server_end + 1])) {
            return false;
        }
    }

    out_parent.assign(parent_view);
    if (out_parent.size() == 2 && out_parent[1] == L':') {
        out_parent.push_back(L'\\');
    }
    out_child.assign(child_view);
    return true;
}

[[nodiscard]] size_t StageOrdinaryPathsForDelete(
    IFileOperation* file_op,
    const std::vector<std::wstring>& ordinary_paths) {
    if (file_op == nullptr || ordinary_paths.empty()) {
        return 0;
    }

    const auto stage_single_path = [file_op](const std::wstring& path) -> bool {
        Microsoft::WRL::ComPtr<IShellItem> item;
        return SUCCEEDED(::SHCreateItemFromParsingName(
                   path.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
               item && SUCCEEDED(file_op->DeleteItem(item.Get(), nullptr));
    };

    size_t staged_count = 0;
    constexpr size_t kChunkSize = 4096u;
    constexpr size_t kBatchDeleteArrayThreshold = 64u;

    if (ordinary_paths.size() == 1u) {
        return stage_single_path(ordinary_paths[0]) ? 1u : 0u;
    }

    struct ChildEntry {
        std::wstring child_name;
        const std::wstring* full_path = nullptr;
    };
    struct ParentGroup {
        std::wstring parent_dir;
        std::vector<ChildEntry> children;
    };

    std::vector<ParentGroup> groups;
    std::unordered_map<uint64_t, size_t> group_index_by_hash;
    std::vector<std::wstring> fallback_paths;

    for (const auto& clean_p : ordinary_paths) {
        std::wstring parent_dir;
        std::wstring child_name;
        if (!TrySplitParentAndChildName(clean_p, parent_dir, child_name)) {
            fallback_paths.push_back(clean_p);
            continue;
        }
        const uint64_t ph = HashNormalizedPathFnv1a64(parent_dir);
        auto it = group_index_by_hash.find(ph);
        if (it != group_index_by_hash.end() &&
            ArePathsEqualCaseAware(groups[it->second].parent_dir, parent_dir)) {
            groups[it->second].children.push_back(ChildEntry{std::move(child_name), &clean_p});
        } else if (it == group_index_by_hash.end()) {
            const size_t idx = groups.size();
            ParentGroup g{};
            g.parent_dir = std::move(parent_dir);
            g.children.push_back(ChildEntry{std::move(child_name), &clean_p});
            groups.push_back(std::move(g));
            group_index_by_hash.emplace(ph, idx);
        } else {
            // Hash collision guard: fall back safely without merging distinct parents
            fallback_paths.push_back(clean_p);
        }
    }

    // Bind each multi-item parent IShellFolder once and stage relative child PIDLs in chunks.
    for (auto& group : groups) {
        if (group.children.size() < 2u) {
            fallback_paths.push_back(*group.children[0].full_path);
            continue;
        }

        PIDLIST_ABSOLUTE parent_pidl = ::ILCreateFromPathW(group.parent_dir.c_str());
        Microsoft::WRL::ComPtr<IShellFolder> parent_folder;
        if (parent_pidl == nullptr ||
            FAILED(::SHBindToObject(
                nullptr, parent_pidl, nullptr, IID_PPV_ARGS(&parent_folder))) ||
            !parent_folder) {
            if (parent_pidl != nullptr) {
                ::ILFree(parent_pidl);
            }
            for (const auto& entry : group.children) {
                fallback_paths.push_back(*entry.full_path);
            }
            continue;
        }

        std::vector<PCUITEMID_CHILD> child_pidls;
        child_pidls.reserve(group.children.size());
        for (auto& entry : group.children) {
            PIDLIST_RELATIVE rel_pidl = nullptr;
            if (SUCCEEDED(parent_folder->ParseDisplayName(
                    nullptr, nullptr, entry.child_name.data(), nullptr, &rel_pidl, nullptr)) &&
                rel_pidl != nullptr) {
                const auto* next_id = (rel_pidl->mkid.cb != 0) ? ::ILGetNext(rel_pidl) : nullptr;
                if (next_id != nullptr && next_id->mkid.cb == 0) {
                    child_pidls.push_back(rel_pidl);
                } else {
                    ::ILFree(rel_pidl);
                    fallback_paths.push_back(*entry.full_path);
                }
            } else {
                fallback_paths.push_back(*entry.full_path);
            }
        }

        for (size_t offset = 0; offset < child_pidls.size(); offset += kChunkSize) {
            const UINT chunk_count = static_cast<UINT>(
                (std::min)(kChunkSize, child_pidls.size() - offset));
            Microsoft::WRL::ComPtr<IShellItemArray> item_array;
            const HRESULT hr_arr = ::SHCreateShellItemArray(
                parent_pidl,
                parent_folder.Get(),
                chunk_count,
                child_pidls.data() + offset,
                &item_array);
            if (SUCCEEDED(hr_arr) && item_array &&
                SUCCEEDED(file_op->DeleteItems(item_array.Get()))) {
                staged_count += chunk_count;
            } else {
                for (size_t k = 0; k < chunk_count; ++k) {
                    Microsoft::WRL::ComPtr<IShellItem> item;
                    if (SUCCEEDED(::SHCreateItemWithParent(
                            parent_pidl,
                            parent_folder.Get(),
                            child_pidls[offset + k],
                            IID_PPV_ARGS(&item))) &&
                        item && SUCCEEDED(file_op->DeleteItem(item.Get(), nullptr))) {
                        ++staged_count;
                    }
                }
            }
        }

        for (PCUITEMID_CHILD child_pidl : child_pidls) {
            ::ILFree(const_cast<PITEMID_CHILD>(child_pidl));
        }
        ::ILFree(parent_pidl);
    }

    if (fallback_paths.size() > kBatchDeleteArrayThreshold) {
        std::vector<LPCITEMIDLIST> pidls;
        pidls.reserve(fallback_paths.size());
        std::vector<std::wstring> parse_fallback;
        for (const auto& clean_p : fallback_paths) {
            if (PIDLIST_ABSOLUTE pidl = ::ILCreateFromPathW(clean_p.c_str())) {
                pidls.push_back(pidl);
            } else {
                parse_fallback.push_back(clean_p);
            }
        }
        for (size_t offset = 0; offset < pidls.size(); offset += kChunkSize) {
            const UINT chunk_count = static_cast<UINT>(
                (std::min)(kChunkSize, pidls.size() - offset));
            Microsoft::WRL::ComPtr<IShellItemArray> item_array;
            const HRESULT hr_arr = ::SHCreateShellItemArrayFromIDLists(
                chunk_count,
                pidls.data() + offset,
                &item_array);
            if (SUCCEEDED(hr_arr) && item_array &&
                SUCCEEDED(file_op->DeleteItems(item_array.Get()))) {
                staged_count += chunk_count;
            } else {
                for (size_t k = 0; k < chunk_count; ++k) {
                    Microsoft::WRL::ComPtr<IShellItem> item;
                    if (SUCCEEDED(::SHCreateItemFromIDList(pidls[offset + k], IID_PPV_ARGS(&item))) &&
                        item && SUCCEEDED(file_op->DeleteItem(item.Get(), nullptr))) {
                        ++staged_count;
                    }
                }
            }
        }
        for (LPCITEMIDLIST pidl : pidls) {
            ::ILFree(const_cast<PIDLIST_ABSOLUTE>(pidl));
        }
        for (const auto& clean_p : parse_fallback) {
            if (stage_single_path(clean_p)) {
                ++staged_count;
            }
        }
    } else {
        for (const auto& clean_p : fallback_paths) {
            if (stage_single_path(clean_p)) {
                ++staged_count;
            }
        }
    }

    return staged_count;
}

[[nodiscard]] Result<Microsoft::WRL::ComPtr<IFileOperation>> CreateConfiguredFileOperation(
    HWND owner_hwnd,
    DWORD operation_flags) {
    Microsoft::WRL::ComPtr<IFileOperation> file_op;
    HRESULT hr = ::CoCreateInstance(
        CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op));
    if (FAILED(hr) || !file_op) {
        return Result<Microsoft::WRL::ComPtr<IFileOperation>>::Err(
            ErrorCode::ComError, L"CoCreateInstance(CLSID_FileOperation) failed", static_cast<int32_t>(hr));
    }

    if (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) {
        (void)file_op->SetOwnerWindow(owner_hwnd);
    }
    (void)file_op->SetOperationFlags(operation_flags);
    return Result<Microsoft::WRL::ComPtr<IFileOperation>>::Ok(std::move(file_op));
}

} // namespace

FileOperationEngine::FileOperationEngine() = default;

FileOperationEngine::~FileOperationEngine() {
    Shutdown();
}

bool FileOperationEngine::Initialize(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    DesktopNamespaceModel* desktop_model) {
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    desktop_model_ = desktop_model;
    async_lifetime_ = std::make_shared<AsyncLifetime>();
    initialized_.store(true, std::memory_order_release);
    return true;
}

void FileOperationEngine::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
    }
    ClearUndoHistory();
    ClearCutGhostState();
}

void FileOperationEngine::SetDesktopLayoutRestoreCallback(DesktopLayoutRestoreCallback callback) {
    std::lock_guard lock(undo_mutex_);
    layout_restore_callback_ = std::move(callback);
}

void FileOperationEngine::SubmitToStaAndNotifyMain(
    std::function<Result<FileOperationOutcome>()> sta_work,
    OperationCallback on_complete) {
    auto lifetime = async_lifetime_;
    auto wrapper = [this, lifetime, work = std::move(sta_work), cb = std::move(on_complete)]() mutable {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        Result<FileOperationOutcome> res = work();
        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        if (cb) {
            if (event_bus_ != nullptr && !event_bus_->IsMainThread()) {
                event_bus_->PostCallbackToMainThread(
                    [lifetime, cb = std::move(cb), res = std::move(res)]() {
                        if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                            cb(res);
                        }
                    });
            } else {
                cb(res);
            }
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitSta(std::move(wrapper));
    } else {
        HRESULT hr_com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        wrapper();
        if (SUCCEEDED(hr_com)) {
            ::CoUninitialize();
        }
    }
}

void FileOperationEngine::CopyItemsAsync(
    std::vector<std::wstring> source_paths,
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    if (source_paths.empty() || destination_folder.empty()) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(ErrorCode::InvalidArgument, L"Empty source or destination"));
        }
        return;
    }

    // Resolve virtual "shell:Desktop" destination to Personal Desktop
    if (desktop_model_ != nullptr &&
        (destination_folder == kVirtualPathDesktop || destination_folder == L"Desktop")) {
        destination_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    SubmitToStaAndNotifyMain(
        [this,
         sources = std::move(source_paths),
         dest_dir = std::move(destination_folder),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            auto normalize_dir_no_trail = [](std::wstring p) {
                for (wchar_t& ch : p) {
                    if (ch == L'/') ch = L'\\';
                }
                while (p.size() > 3 && p.back() == L'\\') {
                    p.pop_back();
                }
                if (p.size() == 2 && p[1] == L':') {
                    p.push_back(L'\\');
                }
                return p;
            };
            const std::wstring clean_dest =
                normalize_dir_no_trail(FileSystemUtils::StripExtendedLengthPrefix(dest_dir));
            const uint64_t dest_hash = HashNormalizedPathFnv1a64(clean_dest);

            // Detect same-directory in-place copy (Ctrl+C -> Ctrl+V or Ctrl+Drag in same folder)
            // and attach FOF_RENAMEONCOLLISION to silently generate "- 副本"
            bool has_same_dir_collision = false;
            for (const auto& src : sources) {
                const std::wstring src_parent = normalize_dir_no_trail(
                    std::filesystem::path(FileSystemUtils::StripExtendedLengthPrefix(src))
                        .parent_path()
                        .wstring());
                if (HashNormalizedPathFnv1a64(src_parent) == dest_hash) {
                    has_same_dir_collision = true;
                    break;
                }
            }

            DWORD flags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
            if (has_same_dir_collision) {
                flags |= FOF_RENAMEONCOLLISION;
            }

            auto op_res = CreateConfiguredFileOperation(owner_hwnd, flags);
            if (op_res.IsError()) {
                return Result<FileOperationOutcome>::Err(op_res.Error());
            }
            auto file_op = op_res.Value();

            Microsoft::WRL::ComPtr<IShellItem> dest_item;
            HRESULT hr = ::SHCreateItemFromParsingName(clean_dest.c_str(), nullptr, IID_PPV_ARGS(&dest_item));
            if (FAILED(hr) || !dest_item) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::NotFound, L"Destination folder not found", static_cast<int32_t>(hr));
            }

            auto* sink = new (std::nothrow) FileOpSink();
            DWORD cookie = 0;
            if (sink) {
                (void)file_op->Advise(sink, &cookie);
            }

            size_t staged_count = 0;
            for (const auto& src : sources) {
                const std::wstring clean_src = FileSystemUtils::StripExtendedLengthPrefix(src);
                Microsoft::WRL::ComPtr<IShellItem> src_item;
                if (SUCCEEDED(::SHCreateItemFromParsingName(clean_src.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                    src_item) {
                    if (SUCCEEDED(file_op->CopyItem(src_item.Get(), dest_item.Get(), nullptr, nullptr))) {
                        ++staged_count;
                    }
                }
            }

            FileOperationOutcome outcome{};
            if (staged_count > 0) {
                outcome.hr = file_op->PerformOperations();
                BOOL aborted = FALSE;
                (void)file_op->GetAnyOperationsAborted(&aborted);
                outcome.any_aborted = (aborted != FALSE);
                outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted &&
                                    (sink == nullptr || !sink->any_item_failed_or_skipped);
            }

            if (sink) {
                if (cookie != 0) {
                    (void)file_op->Unadvise(cookie);
                }
                outcome.created_or_affected_paths = std::move(sink->created_paths);
                if (record_undo && !sink->pair_records.empty()) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::Copy;
                    tx.file_records = std::move(sink->pair_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                sink->Release();
            }

            if (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(clean_dest)) {
                desktop_model_->RefreshNow(true);
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::MoveItemsAsync(
    std::vector<std::wstring> source_paths,
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo,
    std::vector<std::optional<std::pair<int32_t, int32_t>>> saved_desktop_coords) {
    // Filter out system virtual nodes (cannot be physically moved)
    for (size_t i = source_paths.size(); i > 0; --i) {
        const size_t idx = i - 1;
        if (IsProtectedVirtualNodePath(source_paths[idx])) {
            source_paths.erase(source_paths.begin() + static_cast<ptrdiff_t>(idx));
            if (idx < saved_desktop_coords.size()) {
                saved_desktop_coords.erase(saved_desktop_coords.begin() + static_cast<ptrdiff_t>(idx));
            }
        }
    }

    if (source_paths.empty() || destination_folder.empty()) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(ErrorCode::InvalidArgument, L"Empty source or destination"));
        }
        return;
    }

    if (desktop_model_ != nullptr &&
        (destination_folder == kVirtualPathDesktop || destination_folder == L"Desktop")) {
        destination_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    SubmitToStaAndNotifyMain(
        [this,
         sources = std::move(source_paths),
         dest_dir = std::move(destination_folder),
         owner_hwnd,
         record_undo,
         coords = std::move(saved_desktop_coords)]() -> Result<FileOperationOutcome> {
            const std::wstring clean_dest = FileSystemUtils::StripExtendedLengthPrefix(dest_dir);

            constexpr DWORD kFlags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
            auto op_res = CreateConfiguredFileOperation(owner_hwnd, kFlags);
            if (op_res.IsError()) {
                return Result<FileOperationOutcome>::Err(op_res.Error());
            }
            auto file_op = op_res.Value();

            Microsoft::WRL::ComPtr<IShellItem> dest_item;
            HRESULT hr = ::SHCreateItemFromParsingName(clean_dest.c_str(), nullptr, IID_PPV_ARGS(&dest_item));
            if (FAILED(hr) || !dest_item) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::NotFound, L"Destination folder not found", static_cast<int32_t>(hr));
            }

            auto* sink = new (std::nothrow) FileOpSink();
            DWORD cookie = 0;
            if (sink) {
                (void)file_op->Advise(sink, &cookie);
            }

            std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> coord_map;
            size_t staged_count = 0;
            for (size_t i = 0; i < sources.size(); ++i) {
                const std::wstring clean_src = FileSystemUtils::StripExtendedLengthPrefix(sources[i]);
                if (i < coords.size() && coords[i].has_value()) {
                    coord_map[HashNormalizedPathFnv1a64(clean_src)] = *coords[i];
                }
                Microsoft::WRL::ComPtr<IShellItem> src_item;
                if (SUCCEEDED(::SHCreateItemFromParsingName(clean_src.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                    src_item) {
                    if (SUCCEEDED(file_op->MoveItem(src_item.Get(), dest_item.Get(), nullptr, nullptr))) {
                        ++staged_count;
                    }
                }
            }

            FileOperationOutcome outcome{};
            if (staged_count > 0) {
                outcome.hr = file_op->PerformOperations();
                BOOL aborted = FALSE;
                (void)file_op->GetAnyOperationsAborted(&aborted);
                outcome.any_aborted = (aborted != FALSE);
                outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted &&
                                    (sink == nullptr || !sink->any_item_failed_or_skipped);
            }

            if (sink) {
                if (cookie != 0) {
                    (void)file_op->Unadvise(cookie);
                }
                if (!sink->pair_records.empty()) {
                    PostFolderRenamedOrMovedEvents(event_bus_, sink->pair_records);
                }
                outcome.created_or_affected_paths = std::move(sink->created_paths);
                if (record_undo && !sink->pair_records.empty()) {
                    for (auto& rec : sink->pair_records) {
                        const auto it = coord_map.find(HashNormalizedPathFnv1a64(rec.source_path));
                        if (it != coord_map.end()) {
                            rec.saved_desktop_grid_pos = it->second;
                        }
                    }
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::Move;
                    tx.file_records = std::move(sink->pair_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                sink->Release();
            }

            ClearCutGhostState();
            if (desktop_model_ != nullptr) {
                desktop_model_->RefreshNow(true);
            }
            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

namespace {

[[nodiscard]] bool IsDriveRootPath(std::wstring_view path) noexcept {
    if (path.size() != 3) {
        return false;
    }
    const wchar_t ch = path[0];
    const bool is_alpha = (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
    return is_alpha && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

} // namespace

void FileOperationEngine::RenameItemAsync(
    std::wstring item_path,
    std::wstring new_file_name,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    std::wstring clean_src = FileSystemUtils::StripExtendedLengthPrefix(item_path);
    const bool is_drive_root = IsDriveRootPath(clean_src);
    if (clean_src.empty() || (!is_drive_root && new_file_name.empty()) || IsProtectedVirtualNodePath(item_path)) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(ErrorCode::InvalidArgument, L"Invalid or virtual rename target"));
        }
        return;
    }

    SubmitToStaAndNotifyMain(
        [this,
         clean_src = std::move(clean_src),
         is_drive_root,
         new_name = std::move(new_file_name),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            if (is_drive_root) {
                const wchar_t upper_letter = static_cast<wchar_t>(std::towupper(clean_src[0]));
                const wchar_t root_path[4] = {upper_letter, L':', L'\\', L'\0'};

                // Short-circuit if the volume already has the exact requested raw label (avoids needless UAC).
                wchar_t existing_vol[MAX_PATH + 1]{};
                if (::GetVolumeInformationW(
                        root_path, existing_vol, MAX_PATH + 1,
                        nullptr, nullptr, nullptr, nullptr, 0) != FALSE &&
                    new_name == existing_vol) {
                    FileOperationOutcome nop{};
                    nop.succeeded = true;
                    nop.created_or_affected_paths.push_back(root_path);
                    return Result<FileOperationOutcome>::Ok(std::move(nop));
                }

                // IFileOperation::RenameItem rejects drive roots with COPYENGINE_E_ROOT_DIR_SRC (0x8027001F).
                // Use the native Shell namespace CDrivesFolder::SetNameOf API — the same path Explorer uses —
                // which handles NTFS/FAT32 validation, empty-label reset, native UAC elevation, and SHChangeNotify.
                const HWND valid_owner =
                    (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
                FileOperationOutcome outcome{};
                PIDLIST_ABSOLUTE pidl = nullptr;
                HRESULT hr = ::SHParseDisplayName(root_path, nullptr, &pidl, 0, nullptr);
                bool invoked_set_name = false;
                if (SUCCEEDED(hr) && pidl != nullptr) {
                    Microsoft::WRL::ComPtr<IShellFolder> parent_folder;
                    PCUITEMID_CHILD child_pidl = nullptr;
                    hr = ::SHBindToParent(pidl, IID_PPV_ARGS(&parent_folder), &child_pidl);
                    if (SUCCEEDED(hr) && parent_folder && child_pidl != nullptr) {
                        PITEMID_CHILD out_pidl = nullptr;
                        hr = parent_folder->SetNameOf(
                            valid_owner,
                            child_pidl,
                            new_name.c_str(),
                            SHGDN_INFOLDER | SHGDN_FOREDITING,
                            &out_pidl);
                        invoked_set_name = true;
                        if (out_pidl != nullptr) {
                            ::CoTaskMemFree(out_pidl);
                        }
                    }
                    ::CoTaskMemFree(pidl);
                }
                if (!invoked_set_name && SUCCEEDED(hr)) {
                    hr = E_FAIL;
                }

                outcome.hr = hr;
                if (SUCCEEDED(hr)) {
                    outcome.succeeded = true;
                    outcome.created_or_affected_paths.push_back(root_path);
                    wchar_t committed_vol[MAX_PATH + 1]{};
                    std::wstring committed_label = new_name;
                    if (::GetVolumeInformationW(
                            root_path, committed_vol, MAX_PATH + 1,
                            nullptr, nullptr, nullptr, nullptr, 0) != FALSE) {
                        committed_label.assign(committed_vol);
                    }
                    if (event_bus_ != nullptr) {
                        events::ShellDriveLabelChangedEvent ev{};
                        ev.drive_letter = upper_letter;
                        ev.new_label = std::move(committed_label);
                        event_bus_->PostToMainThread(std::move(ev));
                    }
                } else {
                    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) ||
                        hr == static_cast<HRESULT>(0x80270000L)) {
                        outcome.any_aborted = true;
                    }
                    outcome.succeeded = false;
                }
                return Result<FileOperationOutcome>::Ok(std::move(outcome));
            }

            const std::wstring old_name = std::filesystem::path(clean_src).filename().wstring();
            if (old_name == new_name) {
                FileOperationOutcome nop{};
                nop.succeeded = true;
                nop.created_or_affected_paths.push_back(clean_src);
                return Result<FileOperationOutcome>::Ok(std::move(nop));
            }

            // Include FOF_SILENT so single-item rename never spawns/tears down a hidden progress
            // host window that steals foreground/keyboard focus (e.g., during Tab continuous rename).
            constexpr DWORD kFlags = FOF_SILENT | FOFX_SHOWELEVATIONPROMPT;
            auto op_res = CreateConfiguredFileOperation(owner_hwnd, kFlags);
            if (op_res.IsError()) {
                return Result<FileOperationOutcome>::Err(op_res.Error());
            }
            auto file_op = op_res.Value();

            Microsoft::WRL::ComPtr<IShellItem> src_item;
            HRESULT hr = ::SHCreateItemFromParsingName(clean_src.c_str(), nullptr, IID_PPV_ARGS(&src_item));
            if (FAILED(hr) || !src_item) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::NotFound, L"Target file not found for rename", static_cast<int32_t>(hr));
            }

            auto* sink = new (std::nothrow) FileOpSink();
            DWORD cookie = 0;
            if (sink) {
                (void)file_op->Advise(sink, &cookie);
            }

            hr = file_op->RenameItem(src_item.Get(), new_name.c_str(), nullptr);
            FileOperationOutcome outcome{};
            if (SUCCEEDED(hr)) {
                outcome.hr = file_op->PerformOperations();
                BOOL aborted = FALSE;
                (void)file_op->GetAnyOperationsAborted(&aborted);
                outcome.any_aborted = (aborted != FALSE);
                outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted &&
                                    (sink == nullptr ||
                                     (!sink->any_item_failed_or_skipped && !sink->pair_records.empty()));
            } else {
                outcome.hr = hr;
            }

            if (sink) {
                if (cookie != 0) {
                    (void)file_op->Unadvise(cookie);
                }
                if (!sink->pair_records.empty()) {
                    PostFolderRenamedOrMovedEvents(event_bus_, sink->pair_records);
                }
                outcome.created_or_affected_paths = std::move(sink->created_paths);
                outcome.renamed_pairs.reserve(sink->pair_records.size());
                for (const auto& rec : sink->pair_records) {
                    outcome.renamed_pairs.emplace_back(rec.source_path, rec.result_path);
                }
                if (record_undo && !sink->pair_records.empty()) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::Rename;
                    tx.file_records = std::move(sink->pair_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                sink->Release();
            }

            // Broadcast DesktopNamespaceChangedEvent::ItemRenamed immediately if on Desktop
            // so DesktopStateStore inherits the (col, row) grid position in-place.
            if (outcome.succeeded && desktop_model_ != nullptr) {
                const std::filesystem::path parent_dir = std::filesystem::path(clean_src).parent_path();
                if (desktop_model_->IsDesktopFolderPath(parent_dir.wstring())) {
                    const bool is_pub = desktop_model_->IsPathUnderPublicDesktop(clean_src);
                    std::wstring committed_new_name = new_name;
                    if (!outcome.created_or_affected_paths.empty()) {
                        const std::wstring actual_leaf =
                            std::filesystem::path(outcome.created_or_affected_paths.front()).filename().wstring();
                        if (!actual_leaf.empty()) {
                            committed_new_name = actual_leaf;
                        }
                    }
                    desktop_model_->RefreshNow(false);
                    if (event_bus_ != nullptr) {
                        events::DesktopNamespaceChangedEvent ev{};
                        ev.kind = events::DesktopChangeKind::ItemRenamed;
                        ev.oldName = old_name;
                        ev.newName = std::move(committed_new_name);
                        ev.isPublicDesktop = is_pub;
                        event_bus_->PostToMainThread(std::move(ev));
                    }
                }
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

bool FileOperationEngine::TryInspectReparseLink(
    std::wstring_view path,
    ReparseLinkSnapshot& out_snapshot) {
    const std::wstring clean_path = FileSystemUtils::StripExtendedLengthPrefix(path);
    if (clean_path.empty() || IsProtectedVirtualNodePath(clean_path)) {
        out_snapshot = {};
        return false;
    }
    return TryInspectTargetReparseLink(clean_path, out_snapshot);
}

void FileOperationEngine::RenameItemsBatchAsync(
    std::vector<std::wstring> item_paths,
    std::wstring primary_old_raw_name,
    bool primary_is_directory,
    std::wstring new_raw_name,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    std::vector<std::wstring> clean_paths;
    clean_paths.reserve(item_paths.size());
    std::unordered_set<uint64_t> seen_hashes;
    seen_hashes.reserve(item_paths.size());
    for (const auto& raw_p : item_paths) {
        std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(raw_p);
        if (clean.empty() || IsDriveRootPath(clean) || IsProtectedVirtualNodePath(clean)) {
            continue;
        }
        const uint64_t h = HashNormalizedPathFnv1a64(clean);
        if (seen_hashes.insert(h).second) {
            clean_paths.push_back(std::move(clean));
        }
    }

    if (clean_paths.empty() || new_raw_name.empty()) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(
                ErrorCode::InvalidArgument, L"Invalid or empty batch rename target"));
        }
        return;
    }

    if (clean_paths.size() == 1) {
        RenameItemAsync(
            std::move(clean_paths.front()),
            std::move(new_raw_name),
            owner_hwnd,
            std::move(on_complete),
            record_undo);
        return;
    }

    SubmitToStaAndNotifyMain(
        [this,
         clean_paths = std::move(clean_paths),
         primary_old_raw_name = std::move(primary_old_raw_name),
         primary_is_directory,
         new_raw_name = std::move(new_raw_name),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            auto split_stem_ext = [](std::wstring_view name, bool is_dir)
                -> std::pair<std::wstring, std::wstring> {
                if (is_dir) {
                    return {std::wstring(name), L""};
                }
                const size_t dot = name.find_last_of(L'.');
                if (dot != std::wstring_view::npos && dot > 0) {
                    return {std::wstring(name.substr(0, dot)), std::wstring(name.substr(dot))};
                }
                return {std::wstring(name), L""};
            };

            auto to_lower_copy = [](std::wstring_view sv) -> std::wstring {
                std::wstring out;
                out.reserve(sv.size());
                for (wchar_t ch : sv) {
                    out.push_back(static_cast<wchar_t>(std::towlower(ch)));
                }
                return out;
            };

            const auto [primary_old_stem, primary_old_ext] =
                split_stem_ext(primary_old_raw_name, primary_is_directory);
            const auto [raw_new_stem, raw_new_ext] =
                split_stem_ext(new_raw_name, primary_is_directory || primary_old_ext.empty());
            const bool user_changed_ext =
                !primary_is_directory &&
                !primary_old_ext.empty() &&
                !EqualsIgnoreCase(primary_old_ext, raw_new_ext);

            // Detect trailing " (N)" numbering seed (matches Windows Explorer multi-rename)
            std::wstring base_prefix = raw_new_stem;
            uint32_t start_number = 1;
            bool explicit_numbered = false;
            if (raw_new_stem.size() >= 5 && raw_new_stem.back() == L')') {
                const size_t open_paren = raw_new_stem.rfind(L" (");
                if (open_paren != std::wstring::npos && open_paren > 0) {
                    const std::wstring_view num_sv(
                        raw_new_stem.data() + open_paren + 2,
                        raw_new_stem.size() - open_paren - 3);
                    if (!num_sv.empty() && num_sv.size() <= 7) {
                        uint64_t parsed = 0;
                        bool all_digits = true;
                        for (wchar_t ch : num_sv) {
                            if (ch < L'0' || ch > L'9') {
                                all_digits = false;
                                break;
                            }
                            parsed = parsed * 10u + static_cast<uint64_t>(ch - L'0');
                        }
                        if (all_digits && parsed >= 1u && parsed <= 999999u) {
                            base_prefix = raw_new_stem.substr(0, open_paren);
                            start_number = static_cast<uint32_t>(parsed);
                            explicit_numbered = true;
                        }
                    }
                }
            }

            struct BatchItemPlan {
                std::wstring clean_path;
                std::wstring parent_dir;
                std::wstring cur_name;
                std::wstring item_ext;
                std::wstring bucket_key;
                bool is_directory = false;
            };

            std::vector<BatchItemPlan> items;
            items.reserve(clean_paths.size());
            std::unordered_map<std::wstring, size_t> bucket_counts;
            bucket_counts.reserve(clean_paths.size());

            for (const auto& cp : clean_paths) {
                const std::wstring ext_p = FileSystemUtils::ToExtendedLengthPath(cp);
                const DWORD attrs = ::GetFileAttributesW(ext_p.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES) {
                    continue;
                }
                const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const std::filesystem::path fs_p(cp);
                const std::wstring parent_dir = fs_p.parent_path().wstring();
                const std::wstring cur_name = fs_p.filename().wstring();
                if (parent_dir.empty() || cur_name.empty()) {
                    continue;
                }

                std::wstring item_ext;
                if (!is_dir) {
                    item_ext = user_changed_ext
                                   ? raw_new_ext
                                   : split_stem_ext(cur_name, false).second;
                }

                std::wstring bkey = to_lower_copy(parent_dir);
                bkey.push_back(L'\x1F');
                bkey.append(to_lower_copy(base_prefix));
                bkey.push_back(L'\x1F');
                bkey.append(to_lower_copy(item_ext));
                ++bucket_counts[bkey];

                BatchItemPlan plan{};
                plan.clean_path = cp;
                plan.parent_dir = parent_dir;
                plan.cur_name = cur_name;
                plan.item_ext = std::move(item_ext);
                plan.bucket_key = std::move(bkey);
                plan.is_directory = is_dir;
                items.push_back(std::move(plan));
            }

            if (items.empty()) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::NotFound, L"No valid items found for batch rename");
            }

            auto compose_capped_name = [](std::wstring_view prefix,
                                          std::wstring_view mid_suffix,
                                          std::wstring_view ext) -> std::wstring {
                constexpr size_t kMaxNtfsComponent = 255;
                const size_t fixed_len = mid_suffix.size() + ext.size();
                if (fixed_len >= kMaxNtfsComponent) {
                    return std::wstring(prefix).append(mid_suffix).append(ext).substr(0, kMaxNtfsComponent);
                }
                const size_t max_prefix = kMaxNtfsComponent - fixed_len;
                std::wstring out;
                out.reserve((std::min)(prefix.size(), max_prefix) + fixed_len);
                out.append(prefix.substr(0, (std::min)(prefix.size(), max_prefix)));
                out.append(mid_suffix);
                out.append(ext);
                return out;
            };

            std::unordered_set<uint64_t> reserved_dest_hashes;
            reserved_dest_hashes.reserve(items.size() * 2);
            std::unordered_map<std::wstring, uint32_t> bucket_next_num;
            bucket_next_num.reserve(bucket_counts.size());

            auto is_candidate_blocked = [&](const std::wstring& cand_full,
                                            const std::wstring& self_clean) -> bool {
                const uint64_t cand_hash = HashNormalizedPathFnv1a64(cand_full);
                if (reserved_dest_hashes.contains(cand_hash)) {
                    return true;
                }
                if (cand_hash == HashNormalizedPathFnv1a64(self_clean)) {
                    return false;
                }
                const std::wstring ext_cand = FileSystemUtils::ToExtendedLengthPath(cand_full);
                return ::GetFileAttributesW(ext_cand.c_str()) != INVALID_FILE_ATTRIBUTES;
            };

            struct StagedRename {
                std::wstring src_path;
                std::wstring target_name;
            };
            std::vector<StagedRename> staged_renames;
            staged_renames.reserve(items.size());

            for (const auto& item : items) {
                const size_t bcount = bucket_counts[item.bucket_key];
                std::wstring chosen_name;
                std::wstring chosen_full;

                if (bcount == 1 && !explicit_numbered) {
                    std::wstring unnumbered = compose_capped_name(base_prefix, L"", item.item_ext);
                    std::wstring full_try = (std::filesystem::path(item.parent_dir) / unnumbered).wstring();
                    if (!is_candidate_blocked(full_try, item.clean_path)) {
                        chosen_name = std::move(unnumbered);
                        chosen_full = std::move(full_try);
                    }
                }

                if (chosen_name.empty()) {
                    uint32_t& next_k = bucket_next_num[item.bucket_key];
                    if (next_k == 0) {
                        next_k = (bcount == 1 && !explicit_numbered) ? 2u : start_number;
                    }
                    for (uint32_t tries = 0; tries < 100000u; ++tries) {
                        const uint32_t k = next_k++;
                        const std::wstring num_suffix = L" (" + std::to_wstring(k) + L")";
                        std::wstring cand = compose_capped_name(base_prefix, num_suffix, item.item_ext);
                        std::wstring full_try = (std::filesystem::path(item.parent_dir) / cand).wstring();
                        if (!is_candidate_blocked(full_try, item.clean_path)) {
                            chosen_name = std::move(cand);
                            chosen_full = std::move(full_try);
                            break;
                        }
                    }
                }

                if (chosen_name.empty()) {
                    continue;
                }

                reserved_dest_hashes.insert(HashNormalizedPathFnv1a64(chosen_full));
                if (item.cur_name == chosen_name) {
                    continue;
                }
                staged_renames.push_back(StagedRename{item.clean_path, std::move(chosen_name)});
            }

            if (staged_renames.empty()) {
                FileOperationOutcome nop{};
                nop.succeeded = true;
                return Result<FileOperationOutcome>::Ok(std::move(nop));
            }

            // Stage deepest paths first so renaming a parent folder and its descendants in
            // Search Results succeeds forward (and unwinds parents-first during reverse Undo).
            auto count_path_depth = [](std::wstring_view p) noexcept -> size_t {
                size_t depth = 0;
                for (wchar_t ch : p) {
                    if (ch == L'\\' || ch == L'/') {
                        ++depth;
                    }
                }
                return depth;
            };
            std::stable_sort(
                staged_renames.begin(),
                staged_renames.end(),
                [&count_path_depth](const StagedRename& a, const StagedRename& b) noexcept {
                    const size_t da = count_path_depth(a.src_path);
                    const size_t db = count_path_depth(b.src_path);
                    if (da != db) {
                        return da > db;
                    }
                    return a.src_path.size() > b.src_path.size();
                });

            DWORD flags = FOF_RENAMEONCOLLISION | FOFX_SHOWELEVATIONPROMPT;
            if (staged_renames.size() <= 8) {
                flags |= FOF_SILENT;
            }
            auto op_res = CreateConfiguredFileOperation(owner_hwnd, flags);
            if (op_res.IsError()) {
                return Result<FileOperationOutcome>::Err(op_res.Error());
            }
            auto file_op = op_res.Value();

            auto* sink = new (std::nothrow) FileOpSink();
            DWORD cookie = 0;
            if (sink) {
                (void)file_op->Advise(sink, &cookie);
            }

            size_t staged_ok = 0;
            for (const auto& sr : staged_renames) {
                Microsoft::WRL::ComPtr<IShellItem> src_item;
                if (SUCCEEDED(::SHCreateItemFromParsingName(
                        sr.src_path.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                    src_item) {
                    if (SUCCEEDED(file_op->RenameItem(src_item.Get(), sr.target_name.c_str(), nullptr))) {
                        ++staged_ok;
                    }
                }
            }

            FileOperationOutcome outcome{};
            if (staged_ok > 0) {
                outcome.hr = file_op->PerformOperations();
                BOOL aborted = FALSE;
                (void)file_op->GetAnyOperationsAborted(&aborted);
                outcome.any_aborted = (aborted != FALSE);
                outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted &&
                                    (sink == nullptr || !sink->pair_records.empty());
            } else {
                outcome.hr = E_FAIL;
            }

            if (sink) {
                if (cookie != 0) {
                    (void)file_op->Unadvise(cookie);
                }
                if (!sink->pair_records.empty()) {
                    PostFolderRenamedOrMovedEvents(event_bus_, sink->pair_records);
                }
                outcome.created_or_affected_paths = std::move(sink->created_paths);
                outcome.renamed_pairs.reserve(sink->pair_records.size());
                for (const auto& rec : sink->pair_records) {
                    outcome.renamed_pairs.emplace_back(rec.source_path, rec.result_path);
                }
                if (record_undo && !sink->pair_records.empty()) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::Rename;
                    tx.file_records = std::move(sink->pair_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                sink->Release();
            }

            if (desktop_model_ != nullptr && !outcome.renamed_pairs.empty()) {
                bool any_desktop = false;
                for (const auto& [src_p, dst_p] : outcome.renamed_pairs) {
                    const std::wstring parent_dir = std::filesystem::path(src_p).parent_path().wstring();
                    if (desktop_model_->IsDesktopFolderPath(parent_dir)) {
                        any_desktop = true;
                        break;
                    }
                }
                if (any_desktop) {
                    desktop_model_->RefreshNow(false);
                    if (event_bus_ != nullptr) {
                        for (const auto& [src_p, dst_p] : outcome.renamed_pairs) {
                            const std::wstring parent_dir = std::filesystem::path(src_p).parent_path().wstring();
                            if (!desktop_model_->IsDesktopFolderPath(parent_dir)) {
                                continue;
                            }
                            events::DesktopNamespaceChangedEvent ev{};
                            ev.kind = events::DesktopChangeKind::ItemRenamed;
                            ev.oldName = std::filesystem::path(src_p).filename().wstring();
                            ev.newName = std::filesystem::path(dst_p).filename().wstring();
                            ev.isPublicDesktop = desktop_model_->IsPathUnderPublicDesktop(src_p);
                            event_bus_->PostToMainThread(std::move(ev));
                        }
                    }
                }
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::DeleteItemsAsync(
    std::vector<std::wstring> item_paths,
    bool permanent,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo,
    std::vector<std::optional<std::pair<int32_t, int32_t>>> saved_desktop_coords,
    bool capture_affected_paths) {
    // Defense: strictly block deleting any system virtual node (Recycle Bin, This PC, UserFolder, Network, Desktop)
    for (size_t i = item_paths.size(); i > 0; --i) {
        const size_t idx = i - 1;
        if (IsProtectedVirtualNodePath(item_paths[idx])) {
            item_paths.erase(item_paths.begin() + static_cast<ptrdiff_t>(idx));
            if (idx < saved_desktop_coords.size()) {
                saved_desktop_coords.erase(saved_desktop_coords.begin() + static_cast<ptrdiff_t>(idx));
            }
        }
    }

    if (item_paths.empty()) {
        if (on_complete) {
            FileOperationOutcome nop{};
            nop.succeeded = true;
            on_complete(Result<FileOperationOutcome>::Ok(std::move(nop)));
        }
        return;
    }

    SubmitToStaAndNotifyMain(
        [this,
         paths = std::move(item_paths),
         permanent,
         owner_hwnd,
         record_undo,
         coords = std::move(saved_desktop_coords),
         capture_affected_paths]() -> Result<FileOperationOutcome> {
            struct ReparseTargetEntry {
                std::wstring clean_path;
                ReparseLinkSnapshot snapshot;
                std::optional<std::pair<int32_t, int32_t>> desktop_coord;
            };

            std::vector<ReparseTargetEntry> reparse_entries;
            std::vector<std::wstring> ordinary_paths;
            std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> coord_map;

            for (size_t i = 0; i < paths.size(); ++i) {
                const std::wstring clean_p = FileSystemUtils::StripExtendedLengthPrefix(paths[i]);
                std::optional<std::pair<int32_t, int32_t>> coord_opt;
                if (i < coords.size() && coords[i].has_value()) {
                    coord_opt = coords[i];
                    coord_map[HashNormalizedPathFnv1a64(clean_p)] = *coords[i];
                }

                // Intercept ONLY IO_REPARSE_TAG_SYMLINK and IO_REPARSE_TAG_MOUNT_POINT.
                // Cloud placeholders (OneDrive/iCloud), Dedup, and WOF go through IFileOperation.
                ReparseLinkSnapshot snap{};
                if (TryInspectTargetReparseLink(clean_p, snap)) {
                    reparse_entries.push_back(
                        ReparseTargetEntry{clean_p, std::move(snap), coord_opt});
                } else {
                    ordinary_paths.push_back(clean_p);
                }
            }

            FileOperationOutcome outcome{};
            std::vector<FileOpPairRecord> unlinked_reparse_records;

            // 1. Safe unlinking for Symlinks / Junctions / Volume Mount Points (never enters Recycle Bin)
            if (!reparse_entries.empty()) {
                if (!permanent && !ConfirmReparseLinkUnlinkDialog(owner_hwnd)) {
                    outcome.any_aborted = true;
                    outcome.succeeded = false;
                    outcome.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                    return Result<FileOperationOutcome>::Ok(std::move(outcome));
                }

                bool all_reparse_ok = true;
                for (auto& entry : reparse_entries) {
                    bool uac_cancelled = false;
                    if (UnlinkSingleReparseNode(
                            entry.clean_path, entry.snapshot, owner_hwnd, uac_cancelled)) {
                        if (capture_affected_paths) {
                            outcome.created_or_affected_paths.push_back(entry.clean_path);
                        }
                        FileOpPairRecord rec{};
                        rec.source_path = entry.clean_path;
                        rec.saved_desktop_grid_pos = entry.desktop_coord;
                        rec.is_directory = entry.snapshot.is_directory;
                        rec.reparse_snapshot = std::move(entry.snapshot);
                        unlinked_reparse_records.push_back(std::move(rec));
                    } else {
                        all_reparse_ok = false;
                        if (uac_cancelled) {
                            outcome.any_aborted = true;
                            outcome.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                            break;
                        }
                    }
                }

                if (ordinary_paths.empty()) {
                    outcome.succeeded =
                        all_reparse_ok && !outcome.any_aborted && !unlinked_reparse_records.empty();
                    if (!outcome.succeeded && outcome.hr == S_OK) {
                        outcome.hr = E_FAIL;
                    }
                }
            }

            // 2. Standard IFileOperation deletion for ordinary files/folders & cloud placeholders
            std::vector<FileOpPairRecord> recycled_records;
            if (!ordinary_paths.empty() && !outcome.any_aborted) {
                DWORD flags = FOFX_SHOWELEVATIONPROMPT;
                if (!permanent) {
                    flags |= FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION;
                } else {
                    flags |= FOF_WANTNUKEWARNING;
                }

                auto op_res = CreateConfiguredFileOperation(owner_hwnd, flags);
                if (op_res.IsError()) {
                    return Result<FileOperationOutcome>::Err(op_res.Error());
                }
                auto file_op = op_res.Value();

                const bool need_undo_records = (!permanent && record_undo);
                const bool need_sink = need_undo_records || capture_affected_paths;

                FileOpSink* sink = nullptr;
                DWORD cookie = 0;
                if (need_sink) {
                    sink = new (std::nothrow) FileOpSink();
                    if (sink) {
                        sink->capture_created_paths = capture_affected_paths;
                        sink->capture_pair_records = need_undo_records;
                        (void)file_op->Advise(sink, &cookie);
                    }
                }

                const size_t staged_count = StageOrdinaryPathsForDelete(file_op.Get(), ordinary_paths);

                if (staged_count > 0) {
                    outcome.hr = file_op->PerformOperations();
                    BOOL aborted = FALSE;
                    (void)file_op->GetAnyOperationsAborted(&aborted);
                    outcome.any_aborted = (aborted != FALSE);
                    outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted;
                }

                if (sink) {
                    if (cookie != 0) {
                        (void)file_op->Unadvise(cookie);
                    }
                    if (capture_affected_paths) {
                        for (auto& p : sink->created_paths) {
                            outcome.created_or_affected_paths.push_back(std::move(p));
                        }
                    }
                    if (need_undo_records && !sink->pair_records.empty()) {
                        for (auto& rec : sink->pair_records) {
                            const auto it = coord_map.find(HashNormalizedPathFnv1a64(rec.source_path));
                            if (it != coord_map.end()) {
                                rec.saved_desktop_grid_pos = it->second;
                            }
                        }
                        recycled_records = std::move(sink->pair_records);
                    }
                    sink->Release();
                }
            }

            // 3. Push memory-level Undo transaction (supports both pure reparse unlink and mixed selections)
            if (record_undo) {
                if (!unlinked_reparse_records.empty() && recycled_records.empty()) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::UnlinkReparsePoint;
                    tx.file_records = std::move(unlinked_reparse_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                } else if (!recycled_records.empty()) {
                    for (auto& r : unlinked_reparse_records) {
                        recycled_records.push_back(std::move(r));
                    }
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::DeleteToRecycleBin;
                    tx.file_records = std::move(recycled_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
            }

            {
                std::unordered_set<uint64_t> notified_parents;
                for (const auto& raw_p : paths) {
                    const std::wstring clean_p = FileSystemUtils::StripExtendedLengthPrefix(raw_p);
                    const size_t sep = clean_p.find_last_of(L"\\/");
                    if (sep != std::wstring::npos && sep > 0) {
                        std::wstring parent_dir = clean_p.substr(0, sep);
                        if (parent_dir.size() == 2 && parent_dir[1] == L':') {
                            parent_dir.push_back(L'\\');
                        }
                        const uint64_t ph = HashNormalizedPathFnv1a64(parent_dir);
                        if (ph != 0 && notified_parents.insert(ph).second) {
                            ::SHChangeNotify(
                                SHCNE_UPDATEDIR,
                                SHCNF_PATHW | SHCNF_FLUSHNOWAIT,
                                parent_dir.c_str(),
                                nullptr);
                        }
                    }
                }
            }

            if (desktop_model_ != nullptr) {
                desktop_model_->RefreshRecycleBinState(true);
                desktop_model_->RefreshNow(true);
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::CreateNewItemAsync(
    std::wstring parent_folder,
    std::wstring desired_name,
    bool is_directory,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    if (parent_folder.empty() || IsUncHostRootPath(parent_folder)) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(ErrorCode::InvalidArgument, L"Invalid parent folder"));
        }
        return;
    }

    // Default to User\Desktop when creating new items inside the Desktop view
    if (desktop_model_ != nullptr &&
        (parent_folder == kVirtualPathDesktop || parent_folder == L"Desktop")) {
        parent_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    if (desired_name.empty()) {
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        desired_name = is_directory
                           ? (is_en ? L"New folder" : ZhUiC(L"新建文件夹"))
                           : (is_en ? L"New Text Document.txt" : ZhUiC(L"新建文本文档.txt"));
    }

    SubmitToStaAndNotifyMain(
        [this,
         folder = std::move(parent_folder),
         base_name = std::move(desired_name),
         is_directory,
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            const std::wstring clean_folder = FileSystemUtils::StripExtendedLengthPrefix(folder);

            // Include FOF_SILENT so IFileOperation does not create/tear down its internal progress
            // host window on Win11, which otherwise deactivates owner_hwnd (WM_ACTIVATE(WA_INACTIVE) /
            // WM_KILLFOCUS) right before inline rename starts for the newly created item.
            constexpr DWORD kFlags = FOF_SILENT | FOF_RENAMEONCOLLISION | FOFX_SHOWELEVATIONPROMPT;
            auto op_res = CreateConfiguredFileOperation(owner_hwnd, kFlags);
            if (op_res.IsError()) {
                return Result<FileOperationOutcome>::Err(op_res.Error());
            }
            auto file_op = op_res.Value();

            Microsoft::WRL::ComPtr<IShellItem> folder_item;
            HRESULT hr = ::SHCreateItemFromParsingName(clean_folder.c_str(), nullptr, IID_PPV_ARGS(&folder_item));
            if (FAILED(hr) || !folder_item) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::NotFound, L"Parent folder not found", static_cast<int32_t>(hr));
            }

            auto* sink = new (std::nothrow) FileOpSink();
            DWORD cookie = 0;
            if (sink) {
                (void)file_op->Advise(sink, &cookie);
            }

            const DWORD attrs = is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            hr = file_op->NewItem(folder_item.Get(), attrs, base_name.c_str(), nullptr, nullptr);

            FileOperationOutcome outcome{};
            if (SUCCEEDED(hr)) {
                outcome.hr = file_op->PerformOperations();
                BOOL aborted = FALSE;
                (void)file_op->GetAnyOperationsAborted(&aborted);
                outcome.any_aborted = (aborted != FALSE);
                outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted;
            } else {
                outcome.hr = hr;
            }

            if (sink) {
                if (cookie != 0) {
                    (void)file_op->Unadvise(cookie);
                }
                outcome.created_or_affected_paths = std::move(sink->created_paths);
                if (record_undo && !sink->pair_records.empty()) {
                    for (auto& rec : sink->pair_records) {
                        rec.is_directory = is_directory;
                    }
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::NewItem;
                    tx.file_records = std::move(sink->pair_records);
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                sink->Release();
            }

            if (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(clean_folder)) {
                desktop_model_->RefreshNow(true);
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::CreateShortcutsAsync(
    std::vector<std::wstring> target_paths,
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    if (target_paths.empty() || destination_folder.empty()) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(
                ErrorCode::InvalidArgument, L"Empty shortcut targets or destination"));
        }
        return;
    }

    if (desktop_model_ != nullptr &&
        (destination_folder == kVirtualPathDesktop || destination_folder == L"Desktop")) {
        destination_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    SubmitToStaAndNotifyMain(
        [this,
         targets = std::move(target_paths),
         dest_dir = std::move(destination_folder),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            const std::wstring clean_dest = FileSystemUtils::StripExtendedLengthPrefix(dest_dir);
            FileOperationOutcome outcome{};
            std::vector<FileOpPairRecord> records;

            HRESULT last_hr = S_OK;
            for (const auto& raw_target : targets) {
                const std::wstring clean_target =
                    (raw_target.starts_with(L"shell:") || raw_target.starts_with(L"::{"))
                        ? raw_target
                        : FileSystemUtils::StripExtendedLengthPrefix(raw_target);
                std::wstring created_lnk;
                const HRESULT hr = CreateSingleShortcutOnSta(
                    clean_target, clean_dest, owner_hwnd, created_lnk);
                if (SUCCEEDED(hr) && !created_lnk.empty()) {
                    outcome.created_or_affected_paths.push_back(created_lnk);
                    FileOpPairRecord rec{};
                    rec.source_path = clean_target;
                    rec.result_path = std::move(created_lnk);
                    records.push_back(std::move(rec));
                } else {
                    last_hr = hr;
                    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                        outcome.any_aborted = true;
                        break;
                    }
                }
            }

            outcome.hr = last_hr;
            outcome.succeeded = !records.empty() && !outcome.any_aborted;

            if (record_undo && !records.empty()) {
                UndoTransaction tx{};
                tx.kind = UndoTransactionKind::CreateShortcut;
                tx.file_records = std::move(records);
                tx.timestamp_ms = ::GetTickCount64();
                PushUndoTransaction(std::move(tx));
            }

            if (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(clean_dest)) {
                desktop_model_->RefreshNow(true);
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::CreatePinnedShortcutAsync(
    PinnedShortcutSpec spec,
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    if (spec.target_path.empty() || destination_folder.empty()) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(
                ErrorCode::InvalidArgument, L"Empty pinned shortcut target or destination"));
        }
        return;
    }

    if (desktop_model_ != nullptr &&
        (destination_folder == kVirtualPathDesktop || destination_folder == L"Desktop")) {
        destination_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    SubmitToStaAndNotifyMain(
        [this,
         spec = std::move(spec),
         dest_dir = std::move(destination_folder),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            const std::wstring clean_dest = FileSystemUtils::StripExtendedLengthPrefix(dest_dir);
            FileOperationOutcome outcome{};

            auto sanitize_name = [](std::wstring raw) -> std::wstring {
                for (wchar_t& ch : raw) {
                    if (ch == L':' || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'/' ||
                        ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
                        ch = L'_';
                    }
                }
                while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'.')) {
                    raw.pop_back();
                }
                while (!raw.empty() && raw.front() == L' ') {
                    raw.erase(raw.begin());
                }
                return raw;
            };

            auto build_unique_ext_path = [&](const std::wstring& base_in, std::wstring_view ext) -> std::wstring {
                std::wstring base = sanitize_name(base_in);
                if (base.empty()) {
                    base = L"Shortcut";
                }
                std::wstring first = (std::filesystem::path(clean_dest) / (base + std::wstring(ext))).wstring();
                if (::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(first).c_str()) ==
                    INVALID_FILE_ATTRIBUTES) {
                    return first;
                }
                const std::wstring suffix(TrZhEn(L" - 快捷方式", L" - Shortcut"));
                for (uint32_t idx = 1; idx <= 999; ++idx) {
                    std::wstring name = base + suffix;
                    if (idx > 1) {
                        name += L" (" + std::to_wstring(idx) + L")";
                    }
                    name += ext;
                    std::wstring full = (std::filesystem::path(clean_dest) / name).wstring();
                    if (::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(full).c_str()) ==
                        INVALID_FILE_ATTRIBUTES) {
                        return full;
                    }
                }
                return first;
            };

            std::wstring created_path;
            HRESULT hr = E_FAIL;

            if (spec.is_uri) {
                const std::wstring url_path = build_unique_ext_path(spec.display_name, L".url");
                const std::string utf8_url = FileSystemUtils::WideToUtf8(spec.target_path);
                const std::string content = "[InternetShortcut]\r\nURL=" + utf8_url + "\r\n";
                HANDLE hf = ::CreateFileW(
                    FileSystemUtils::ToExtendedLengthPath(url_path).c_str(),
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr);
                if (hf != INVALID_HANDLE_VALUE) {
                    DWORD written = 0;
                    if (::WriteFile(hf, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) != FALSE) {
                        hr = S_OK;
                        created_path = url_path;
                        ::SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, url_path.c_str(), nullptr);
                    } else {
                        hr = HRESULT_FROM_WIN32(::GetLastError());
                    }
                    ::CloseHandle(hf);
                } else {
                    hr = HRESULT_FROM_WIN32(::GetLastError());
                }
            } else {
                const std::wstring clean_target =
                    (spec.target_path.starts_with(L"shell:") || spec.target_path.starts_with(L"::{"))
                        ? spec.target_path
                        : FileSystemUtils::StripExtendedLengthPrefix(spec.target_path);

                Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
                hr = ::CoCreateInstance(
                    CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link));
                if (SUCCEEDED(hr) && shell_link) {
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(::SHParseDisplayName(clean_target.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
                        (void)shell_link->SetIDList(pidl);
                        ::CoTaskMemFree(pidl);
                    } else {
                        hr = shell_link->SetPath(clean_target.c_str());
                    }

                    if (SUCCEEDED(hr)) {
                        if (!spec.arguments.empty()) {
                            (void)shell_link->SetArguments(spec.arguments.c_str());
                        }
                        if (!spec.working_dir.empty()) {
                            (void)shell_link->SetWorkingDirectory(spec.working_dir.c_str());
                        } else if (!clean_target.starts_with(L"shell:") && !clean_target.starts_with(L"::{")) {
                            const std::wstring parent = std::filesystem::path(clean_target).parent_path().wstring();
                            if (!parent.empty()) {
                                (void)shell_link->SetWorkingDirectory(parent.c_str());
                            }
                        }
                        if (spec.run_as_admin) {
                            Microsoft::WRL::ComPtr<IShellLinkDataList> data_list;
                            if (SUCCEEDED(shell_link.As(&data_list)) && data_list) {
                                DWORD flags = 0;
                                if (SUCCEEDED(data_list->GetFlags(&flags))) {
                                    (void)data_list->SetFlags(flags | SLDF_RUNAS_USER);
                                }
                            }
                        }

                        Microsoft::WRL::ComPtr<IPersistFile> persist_file;
                        hr = shell_link.As(&persist_file);
                        if (SUCCEEDED(hr) && persist_file) {
                            const std::wstring base_name = !spec.display_name.empty()
                                ? spec.display_name
                                : std::filesystem::path(clean_target).stem().wstring();
                            const std::wstring final_lnk_path = build_unique_ext_path(base_name, L".lnk");
                            hr = persist_file->Save(final_lnk_path.c_str(), TRUE);
                            if (SUCCEEDED(hr)) {
                                created_path = final_lnk_path;
                                ::SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, final_lnk_path.c_str(), nullptr);
                            } else if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
                                wchar_t temp_dir[MAX_PATH + 1]{};
                                if (::GetTempPathW(MAX_PATH, temp_dir) > 0) {
                                    const std::wstring temp_lnk =
                                        (std::filesystem::path(temp_dir) /
                                         (L"ls_psc_" + std::to_wstring(::GetTickCount64()) + L".lnk"))
                                            .wstring();
                                    if (SUCCEEDED(persist_file->Save(temp_lnk.c_str(), TRUE))) {
                                        Microsoft::WRL::ComPtr<IFileOperation> file_op;
                                        if (SUCCEEDED(::CoCreateInstance(
                                                CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op))) &&
                                            file_op) {
                                            if (owner_hwnd != nullptr && ::IsWindow(owner_hwnd)) {
                                                (void)file_op->SetOwnerWindow(owner_hwnd);
                                            }
                                            (void)file_op->SetOperationFlags(
                                                FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT);
                                            Microsoft::WRL::ComPtr<IShellItem> src_item;
                                            Microsoft::WRL::ComPtr<IShellItem> dst_folder;
                                            if (SUCCEEDED(::SHCreateItemFromParsingName(
                                                    temp_lnk.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                                                SUCCEEDED(::SHCreateItemFromParsingName(
                                                    clean_dest.c_str(), nullptr, IID_PPV_ARGS(&dst_folder))) &&
                                                src_item && dst_folder) {
                                                const std::wstring lnk_name =
                                                    std::filesystem::path(final_lnk_path).filename().wstring();
                                                if (SUCCEEDED(file_op->MoveItem(
                                                        src_item.Get(), dst_folder.Get(), lnk_name.c_str(), nullptr))) {
                                                    const HRESULT hr_op = file_op->PerformOperations();
                                                    BOOL aborted = FALSE;
                                                    (void)file_op->GetAnyOperationsAborted(&aborted);
                                                    if (SUCCEEDED(hr_op) && !aborted) {
                                                        hr = S_OK;
                                                        created_path = final_lnk_path;
                                                        ::SHChangeNotify(
                                                            SHCNE_CREATE, SHCNF_PATHW, final_lnk_path.c_str(), nullptr);
                                                    } else {
                                                        hr = aborted ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : hr_op;
                                                    }
                                                }
                                            }
                                        }
                                        (void)::DeleteFileW(temp_lnk.c_str());
                                    }
                                }
                            }
                        }
                    }
                }
            }

            outcome.hr = hr;
            outcome.any_aborted = (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED));
            if (SUCCEEDED(hr) && !created_path.empty()) {
                outcome.succeeded = true;
                outcome.created_or_affected_paths.push_back(created_path);
                if (record_undo) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::CreateShortcut;
                    FileOpPairRecord rec{};
                    rec.source_path = spec.target_path;
                    rec.result_path = created_path;
                    tx.file_records.push_back(std::move(rec));
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }
                if (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(clean_dest)) {
                    desktop_model_->RefreshNow(true);
                }
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::EmptyRecycleBinAsync(
    HWND owner_hwnd,
    bool show_confirmation,
    OperationCallback on_complete) {
    SubmitToStaAndNotifyMain(
        [this, owner_hwnd, show_confirmation]() -> Result<FileOperationOutcome> {
            const HWND valid_owner =
                (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
            const DWORD flags = show_confirmation ? 0 : SHERB_NOCONFIRMATION;
            const HRESULT hr = ::SHEmptyRecycleBinW(valid_owner, nullptr, flags);
            FileOperationOutcome outcome{};
            outcome.hr = hr;
            outcome.succeeded = SUCCEEDED(hr);

            if (outcome.succeeded) {
                std::lock_guard lock(undo_mutex_);
                for (auto it = undo_stack_.begin(); it != undo_stack_.end();) {
                    if (it->kind == UndoTransactionKind::DeleteToRecycleBin) {
                        std::erase_if(it->file_records, [](const FileOpPairRecord& r) {
                            return !r.reparse_snapshot.has_value();
                        });
                        if (it->file_records.empty()) {
                            it = undo_stack_.erase(it);
                            continue;
                        }
                    }
                    ++it;
                }
                for (auto& rtx : redo_stack_) {
                    for (auto& r : rtx.file_records) {
                        r.recycled_path.clear();
                    }
                }
            }

            if (desktop_model_ != nullptr) {
                desktop_model_->RefreshRecycleBinState(true);
            } else if (event_bus_ != nullptr) {
                events::RecycleBinStateChangedEvent ev{true, 0};
                event_bus_->PostToMainThread(std::move(ev));
            }
            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::RestoreAllRecycleBinItemsAsync(
    HWND owner_hwnd,
    OperationCallback on_complete) {
    SubmitToStaAndNotifyMain(
        [this, owner_hwnd]() -> Result<FileOperationOutcome> {
            const HWND valid_owner =
                (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
            FileOperationOutcome outcome{};

            // 1. Primary path: invoke native CRecycleBin "undelete" verb on all enumerated child PIDLs
            bool handled_by_verb = false;
            PIDLIST_ABSOLUTE rb_pidl = nullptr;
            if (SUCCEEDED(::SHGetKnownFolderIDList(
                    FOLDERID_RecycleBinFolder, 0, nullptr, &rb_pidl)) &&
                rb_pidl != nullptr) {
                Microsoft::WRL::ComPtr<IShellFolder> rb_folder;
                if (SUCCEEDED(::SHBindToObject(
                        nullptr, rb_pidl, nullptr, IID_PPV_ARGS(&rb_folder))) &&
                    rb_folder) {
                    Microsoft::WRL::ComPtr<IEnumIDList> enum_ids;
                    if (rb_folder->EnumObjects(
                            valid_owner,
                            SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN |
                                SHCONTF_INCLUDESUPERHIDDEN,
                            &enum_ids) == S_OK &&
                        enum_ids) {
                        std::vector<PITEMID_CHILD> child_pidls;
                        PITEMID_CHILD child = nullptr;
                        ULONG fetched = 0;
                        while (enum_ids->Next(1, &child, &fetched) == S_OK &&
                               fetched == 1 && child != nullptr) {
                            child_pidls.push_back(child);
                            child = nullptr;
                        }

                        if (child_pidls.empty()) {
                            outcome.succeeded = true;
                            outcome.hr = S_OK;
                            handled_by_verb = true;
                        } else {
                            Microsoft::WRL::ComPtr<IContextMenu> ctx_menu;
                            if (SUCCEEDED(rb_folder->GetUIObjectOf(
                                    valid_owner,
                                    static_cast<UINT>(child_pidls.size()),
                                    const_cast<PCUITEMID_CHILD_ARRAY>(child_pidls.data()),
                                    IID_IContextMenu,
                                    nullptr,
                                    reinterpret_cast<void**>(ctx_menu.GetAddressOf()))) &&
                                ctx_menu) {
                                HMENU hmenu = ::CreatePopupMenu();
                                if (hmenu != nullptr) {
                                    (void)ctx_menu->QueryContextMenu(
                                        hmenu, 0, 1, 0x7FFFu, CMF_NORMAL);
                                    CMINVOKECOMMANDINFOEX cmi{};
                                    cmi.cbSize = sizeof(cmi);
                                    cmi.fMask = CMIC_MASK_UNICODE;
                                    cmi.hwnd = valid_owner;
                                    cmi.lpVerb = "undelete";
                                    cmi.lpVerbW = L"undelete";
                                    cmi.nShow = SW_SHOWNORMAL;
                                    const HRESULT hr_inv = ctx_menu->InvokeCommand(
                                        reinterpret_cast<LPCMINVOKECOMMANDINFO>(&cmi));
                                    ::DestroyMenu(hmenu);
                                    if (SUCCEEDED(hr_inv)) {
                                        outcome.hr = hr_inv;
                                        outcome.succeeded = true;
                                        handled_by_verb = true;
                                    } else if (hr_inv == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                                        outcome.hr = hr_inv;
                                        outcome.any_aborted = true;
                                        handled_by_verb = true;
                                    }
                                }
                            }
                        }

                        for (PITEMID_CHILD pid : child_pidls) {
                            ::CoTaskMemFree(pid);
                        }
                    }
                }
                ::CoTaskMemFree(rb_pidl);
            }

            // 2. Fallback path: stage MoveItem via IFileOperation using PSGUID_DISPLACED original location
            if (!handled_by_verb) {
                static constexpr PROPERTYKEY kPkeyDisplacedFrom = {
                    {0x9B174B33, 0x40FF, 0x11D2, {0xA2, 0x7E, 0x00, 0xC0, 0x4F, 0xC3, 0x08, 0x71}},
                    2 /* PID_DISPLACED_FROM */};

                auto op_res = CreateConfiguredFileOperation(
                    valid_owner,
                    FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT | FOF_RENAMEONCOLLISION);
                if (op_res.IsOk()) {
                    auto file_op = op_res.Value();
                    size_t staged = 0;
                    Microsoft::WRL::ComPtr<IShellItem> rb_item;
                    if (SUCCEEDED(::SHGetKnownFolderItem(
                            FOLDERID_RecycleBinFolder,
                            KF_FLAG_DEFAULT,
                            nullptr,
                            IID_PPV_ARGS(&rb_item))) &&
                        rb_item) {
                        Microsoft::WRL::ComPtr<IEnumShellItems> enum_items;
                        if (SUCCEEDED(rb_item->BindToHandler(
                                nullptr, BHID_EnumItems, IID_PPV_ARGS(&enum_items))) &&
                            enum_items) {
                            Microsoft::WRL::ComPtr<IShellItem> child;
                            ULONG fetched = 0;
                            while (enum_items->Next(1, &child, &fetched) == S_OK &&
                                   fetched == 1 && child) {
                                std::wstring orig_dir;
                                std::wstring orig_name;
                                Microsoft::WRL::ComPtr<IShellItem2> child2;
                                if (SUCCEEDED(child.As(&child2)) && child2) {
                                    PWSTR p_from = nullptr;
                                    if (SUCCEEDED(child2->GetString(kPkeyDisplacedFrom, &p_from)) &&
                                        p_from != nullptr) {
                                        orig_dir = p_from;
                                        ::CoTaskMemFree(p_from);
                                    }
                                    PWSTR p_item_name = nullptr;
                                    if (SUCCEEDED(child2->GetString(PKEY_ItemNameDisplay, &p_item_name)) &&
                                        p_item_name != nullptr) {
                                        orig_name = p_item_name;
                                        ::CoTaskMemFree(p_item_name);
                                    }
                                }
                                if (orig_name.empty()) {
                                    PWSTR p_disp = nullptr;
                                    if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY, &p_disp)) &&
                                        p_disp != nullptr) {
                                        orig_name = p_disp;
                                        ::CoTaskMemFree(p_disp);
                                    }
                                }
                                // Ensure extension preserved from $R backing file if Explorer HideFileExt stripped it
                                const std::wstring fs_path = GetShellItemFileSystemPath(child.Get());
                                if (!fs_path.empty() && !orig_name.empty()) {
                                    const size_t dot_fs = fs_path.find_last_of(L'.');
                                    const size_t slash_fs = fs_path.find_last_of(L"\\/");
                                    if (dot_fs != std::wstring::npos &&
                                        (slash_fs == std::wstring::npos || dot_fs > slash_fs)) {
                                        const std::wstring fs_ext = fs_path.substr(dot_fs);
                                        if (!fs_ext.empty() &&
                                            orig_name.find(L'.') == std::wstring::npos) {
                                            orig_name += fs_ext;
                                        }
                                    }
                                }

                                if (!orig_dir.empty() && !orig_name.empty()) {
                                    if (::GetFileAttributesW(
                                            FileSystemUtils::ToExtendedLengthPath(orig_dir).c_str()) ==
                                        INVALID_FILE_ATTRIBUTES) {
                                        (void)::SHCreateDirectoryExW(valid_owner, orig_dir.c_str(), nullptr);
                                    }
                                    Microsoft::WRL::ComPtr<IShellItem> dst_folder;
                                    if (SUCCEEDED(::SHCreateItemFromParsingName(
                                            orig_dir.c_str(), nullptr, IID_PPV_ARGS(&dst_folder))) &&
                                        dst_folder) {
                                        if (SUCCEEDED(file_op->MoveItem(
                                                child.Get(),
                                                dst_folder.Get(),
                                                orig_name.c_str(),
                                                nullptr))) {
                                            ++staged;
                                        }
                                    }
                                }
                                child.Reset();
                            }
                        }
                    }

                    if (staged > 0) {
                        outcome.hr = file_op->PerformOperations();
                        BOOL aborted = FALSE;
                        (void)file_op->GetAnyOperationsAborted(&aborted);
                        outcome.any_aborted = (aborted != FALSE);
                        outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted;
                    }
                }
            }

            if (desktop_model_ != nullptr) {
                desktop_model_->RefreshRecycleBinState(true);
                desktop_model_->RefreshNow(true);
            } else if (event_bus_ != nullptr) {
                events::RecycleBinStateChangedEvent ev{true, 0};
                event_bus_->PostToMainThread(std::move(ev));
            }
            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::CreateKnownFolderShortcutAsync(
    const KNOWNFOLDERID& known_folder_id,
    std::wstring destination_folder,
    std::wstring base_display_name,
    HWND owner_hwnd,
    OperationCallback on_complete,
    bool record_undo) {
    if (desktop_model_ != nullptr &&
        (destination_folder.empty() || destination_folder == kVirtualPathDesktop ||
         destination_folder == L"Desktop")) {
        destination_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    }

    SubmitToStaAndNotifyMain(
        [this,
         kfid = known_folder_id,
         dest_dir = std::move(destination_folder),
         base_name = std::move(base_display_name),
         owner_hwnd,
         record_undo]() -> Result<FileOperationOutcome> {
            std::wstring clean_dest = FileSystemUtils::StripExtendedLengthPrefix(dest_dir);
            if (clean_dest.empty()) {
                PWSTR kf_desk = nullptr;
                if (SUCCEEDED(::SHGetKnownFolderPath(
                        FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &kf_desk)) &&
                    kf_desk != nullptr) {
                    clean_dest = kf_desk;
                    ::CoTaskMemFree(kf_desk);
                }
            }
            if (clean_dest.empty()) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::InvalidArgument, L"Empty shortcut destination folder");
            }

            PIDLIST_ABSOLUTE pidl = nullptr;
            HRESULT hr = ::SHGetKnownFolderIDList(kfid, 0, nullptr, &pidl);
            if (FAILED(hr) || pidl == nullptr) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::ComError, L"SHGetKnownFolderIDList failed", static_cast<int32_t>(hr));
            }

            Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
            hr = ::CoCreateInstance(
                CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link));
            if (FAILED(hr) || !shell_link) {
                ::CoTaskMemFree(pidl);
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::ComError, L"CoCreateInstance(CLSID_ShellLink) failed", static_cast<int32_t>(hr));
            }

            std::wstring known_parsing_path;
            PWSTR psz_parsing = nullptr;
            if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &psz_parsing)) &&
                psz_parsing != nullptr) {
                known_parsing_path = psz_parsing;
                ::CoTaskMemFree(psz_parsing);
            }

            hr = shell_link->SetIDList(pidl);
            ::CoTaskMemFree(pidl);
            if (FAILED(hr)) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::ComError, L"IShellLinkW::SetIDList failed", static_cast<int32_t>(hr));
            }

            Microsoft::WRL::ComPtr<IPersistFile> persist_file;
            hr = shell_link.As(&persist_file);
            if (FAILED(hr) || !persist_file) {
                return Result<FileOperationOutcome>::Err(
                    ErrorCode::ComError, L"QueryInterface(IPersistFile) failed", static_cast<int32_t>(hr));
            }

            const std::wstring stem = base_name.empty() ? L"Shortcut" : base_name;
            std::wstring final_lnk_path;
            for (uint32_t idx = 1; idx <= 999; ++idx) {
                std::wstring leaf = stem;
                if (idx > 1) {
                    leaf += L" (" + std::to_wstring(idx) + L")";
                }
                leaf += L".lnk";
                std::wstring cand = clean_dest;
                if (!cand.empty() && cand.back() != L'\\' && cand.back() != L'/') {
                    cand.push_back(L'\\');
                }
                cand += leaf;
                if (::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(cand).c_str()) ==
                    INVALID_FILE_ATTRIBUTES) {
                    final_lnk_path = std::move(cand);
                    break;
                }
            }
            if (final_lnk_path.empty()) {
                final_lnk_path = clean_dest + L"\\" + stem + L".lnk";
            }

            const HWND valid_owner =
                (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
            (void)valid_owner;

            hr = persist_file->Save(final_lnk_path.c_str(), TRUE);
            FileOperationOutcome outcome{};
            outcome.hr = hr;
            outcome.succeeded = SUCCEEDED(hr);
            if (outcome.succeeded) {
                outcome.created_or_affected_paths.push_back(final_lnk_path);
                ::SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, final_lnk_path.c_str(), nullptr);

                if (record_undo) {
                    UndoTransaction tx{};
                    tx.kind = UndoTransactionKind::CreateShortcut;
                    FileOpPairRecord rec{};
                    rec.source_path = std::move(known_parsing_path);
                    rec.result_path = final_lnk_path;
                    tx.file_records.push_back(std::move(rec));
                    tx.timestamp_ms = ::GetTickCount64();
                    PushUndoTransaction(std::move(tx));
                }

                if (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(clean_dest)) {
                    desktop_model_->RefreshNow(true);
                }
            }
            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

namespace {

void SehShellExecutePropertiesPidl(HWND valid_owner, PIDLIST_ABSOLUTE pidl) noexcept {
    if (pidl == nullptr) {
        return;
    }
    __try {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_IDLIST | SEE_MASK_INVOKEIDLIST | SEE_MASK_ASYNCOK | SEE_MASK_FLAG_NO_UI;
        sei.hwnd = valid_owner;
        sei.lpVerb = L"properties";
        sei.lpIDList = pidl;
        sei.nShow = SW_SHOWNORMAL;
        (void)::ShellExecuteExW(&sei);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SehShellExecutePropertiesFile(HWND valid_owner, const wchar_t* file_path) noexcept {
    if (file_path == nullptr || file_path[0] == L'\0') {
        return;
    }
    __try {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_ASYNCOK | SEE_MASK_FLAG_NO_UI;
        sei.hwnd = valid_owner;
        sei.lpVerb = L"properties";
        sei.lpFile = file_path;
        sei.nShow = SW_SHOWNORMAL;
        (void)::ShellExecuteExW(&sei);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SehMultiFileProperties(IDataObject* data_obj) noexcept {
    if (data_obj == nullptr) {
        return;
    }
    __try {
        (void)::SHMultiFileProperties(data_obj, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

} // namespace

void FileOperationEngine::ShowNativePropertiesDialogAsync(
    std::vector<std::wstring> item_paths,
    HWND owner_hwnd) {
    std::erase_if(item_paths, [](const std::wstring& s) { return s.empty(); });
    if (item_paths.empty()) {
        return;
    }

    for (auto& p : item_paths) {
        if (EqualsIgnoreCase(p, kVirtualPathDesktop) || EqualsIgnoreCase(p, L"Desktop")) {
            if (desktop_model_ != nullptr && !desktop_model_->GetPersonalDesktopPath().empty()) {
                p = desktop_model_->GetPersonalDesktopPath().wstring();
            } else {
                PWSTR kf_path = nullptr;
                if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DONT_VERIFY, nullptr, &kf_path)) &&
                    kf_path != nullptr) {
                    p = kf_path;
                    ::CoTaskMemFree(kf_path);
                }
            }
        } else if (EqualsIgnoreCase(p, kVirtualPathRecycleBin) || EqualsIgnoreCase(p, kClsidRecycleBin)) {
            p = std::wstring(kClsidRecycleBin);
        } else if (EqualsIgnoreCase(p, kVirtualPathUserFiles) || EqualsIgnoreCase(p, kClsidUserFiles)) {
            if (desktop_model_ != nullptr && !desktop_model_->GetUserProfilePath().empty()) {
                p = desktop_model_->GetUserProfilePath().wstring();
            } else {
                p = ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
            }
        } else if (EqualsIgnoreCase(p, kVirtualPathNetwork) || EqualsIgnoreCase(p, kClsidNetwork)) {
            p = std::wstring(kClsidNetwork);
        }
    }

    if (item_paths.size() == 1) {
        if (EqualsIgnoreCase(item_paths.front(), kVirtualPathThisPc) ||
            EqualsIgnoreCase(item_paths.front(), kClsidThisPc)) {
            ProcessLauncher::OpenUriAsync(L"ms-settings:about");
            return;
        }
        if (EqualsIgnoreCase(item_paths.front(), kVirtualPathControlPanel) ||
            EqualsIgnoreCase(item_paths.front(), kClsidControlPanel)) {
            LaunchRequest req{};
            req.target = L"control.exe";
            req.kind = LaunchTargetKind::Win32App;
            ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
    }

    auto sta_task = [paths = std::move(item_paths), owner_hwnd]() {
        const HWND valid_owner =
            (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;

        auto resolve_pidl = [](const std::wstring& path) noexcept -> PIDLIST_ABSOLUTE {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (EqualsIgnoreCase(path, kVirtualPathRecycleBin) ||
                EqualsIgnoreCase(path, kClsidRecycleBin)) {
                if (SUCCEEDED(::SHGetKnownFolderIDList(
                        FOLDERID_RecycleBinFolder, 0, nullptr, &pidl)) &&
                    pidl != nullptr) {
                    return pidl;
                }
                if (SUCCEEDED(::SHParseDisplayName(
                        std::wstring(kClsidRecycleBin).c_str(), nullptr, &pidl, 0, nullptr)) &&
                    pidl != nullptr) {
                    return pidl;
                }
                return nullptr;
            }
            if (EqualsIgnoreCase(path, kVirtualPathNetwork) ||
                EqualsIgnoreCase(path, kClsidNetwork)) {
                if (SUCCEEDED(::SHGetKnownFolderIDList(
                        FOLDERID_NetworkFolder, 0, nullptr, &pidl)) &&
                    pidl != nullptr) {
                    return pidl;
                }
            }
            const std::wstring parse_target =
                (path.starts_with(L"::{") || StartsWithIgnoreCase(path, L"shell:"))
                    ? path
                    : FileSystemUtils::StripExtendedLengthPrefix(path);
            if (SUCCEEDED(::SHParseDisplayName(parse_target.c_str(), nullptr, &pidl, 0, nullptr)) &&
                pidl != nullptr) {
                return pidl;
            }
            return nullptr;
        };

        if (paths.size() == 1) {
            const std::wstring& single_path = paths.front();
            PIDLIST_ABSOLUTE pidl = resolve_pidl(single_path);
            if (pidl != nullptr) {
                SehShellExecutePropertiesPidl(valid_owner, pidl);
                ::CoTaskMemFree(pidl);
                return;
            }

            // Fallback to lpFile only for non-CLSID paths if SHParseDisplayName failed
            if (!single_path.starts_with(L"::{") && !StartsWithIgnoreCase(single_path, L"shell:")) {
                const std::wstring clean_file = FileSystemUtils::StripExtendedLengthPrefix(single_path);
                SehShellExecutePropertiesFile(valid_owner, clean_file.c_str());
            }
            return;
        }

        // Multiple items selected: construct IShellItemArray and invoke SHMultiFileProperties
        std::vector<PIDLIST_ABSOLUTE> pidls;
        pidls.reserve(paths.size());
        for (const auto& p : paths) {
            if (PIDLIST_ABSOLUTE pidl = resolve_pidl(p); pidl != nullptr) {
                pidls.push_back(pidl);
            }
        }
        if (!pidls.empty()) {
            Microsoft::WRL::ComPtr<IShellItemArray> item_array;
            if (SUCCEEDED(::SHCreateShellItemArrayFromIDLists(
                    static_cast<UINT>(pidls.size()),
                    const_cast<PCIDLIST_ABSOLUTE_ARRAY>(pidls.data()),
                    &item_array)) &&
                item_array) {
                Microsoft::WRL::ComPtr<IDataObject> data_obj;
                if (SUCCEEDED(item_array->BindToHandler(
                        nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) &&
                    data_obj) {
                    SehMultiFileProperties(data_obj.Get());
                }
            }
            for (auto pidl : pidls) {
                ::CoTaskMemFree(pidl);
            }
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitSta(std::move(sta_task));
    } else {
        std::thread([task = std::move(sta_task)]() mutable noexcept {
            (void)::OleInitialize(nullptr);
            task();
            // Pump pending property-sheet bootstrap messages for 500ms if ThreadPool was absent
            const ULONGLONG deadline = ::GetTickCount64() + 500;
            while (::GetTickCount64() < deadline) {
                MSG msg{};
                while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                    ::TranslateMessage(&msg);
                    ::DispatchMessageW(&msg);
                }
                ::Sleep(15);
            }
        }).detach();
    }
}

bool FileOperationEngine::WriteFilesToClipboard(
    std::span<const std::wstring> file_paths,
    bool is_cut,
    HWND owner_hwnd) {
    if (file_paths.empty()) {
        return false;
    }

    ScopedGlobalMem hdrop_mem(CreateMultiFilesHDropGlobal(file_paths));
    if (!hdrop_mem) {
        return false;
    }

    const DWORD drop_effect = is_cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    ScopedGlobalMem effect_mem(CreateDwordGlobal(drop_effect));
    if (!effect_mem) {
        return false;
    }

    auto clip = ScopedClipboard::Open(owner_hwnd);
    if (!clip || !::EmptyClipboard()) {
        return false;
    }

    if (!SetClipboardGlobalData(CF_HDROP, hdrop_mem)) {
        return false;
    }

    const UINT cf_effect = ::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (cf_effect != 0) {
        (void)SetClipboardGlobalData(cf_effect, effect_mem);
    }

    {
        std::unique_lock lock(cut_ghost_mutex_);
        cut_ghost_hashes_.clear();
        if (is_cut) {
            cut_ghost_hashes_.reserve(file_paths.size());
            for (const auto& p : file_paths) {
                cut_ghost_hashes_.insert(
                    HashNormalizedPathFnv1a64(FileSystemUtils::StripExtendedLengthPrefix(p)));
            }
        }
        has_cut_ghosts_.store(!cut_ghost_hashes_.empty(), std::memory_order_release);
    }
    return true;
}

bool FileOperationEngine::IsPathInCutGhostState(std::wstring_view file_path) const {
    if (file_path.empty() || !has_cut_ghosts_.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t h = HashNormalizedPathFnv1a64(FileSystemUtils::StripExtendedLengthPrefix(file_path));
    std::shared_lock lock(cut_ghost_mutex_);
    return cut_ghost_hashes_.contains(h);
}

bool FileOperationEngine::IsPathHashInCutGhostState(uint64_t normalized_path_hash) const noexcept {
    if (normalized_path_hash == 0 || !has_cut_ghosts_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock lock(cut_ghost_mutex_);
    return cut_ghost_hashes_.contains(normalized_path_hash);
}

void FileOperationEngine::ClearCutGhostState() {
    std::unique_lock lock(cut_ghost_mutex_);
    cut_ghost_hashes_.clear();
    has_cut_ghosts_.store(false, std::memory_order_release);
}

bool FileOperationEngine::CanPasteFilesFromClipboard() noexcept {
    return ::IsClipboardFormatAvailable(CF_HDROP) != FALSE;
}

bool FileOperationEngine::PasteFilesFromClipboardAsync(
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete) {
    if (!CanPasteFilesFromClipboard() ||
        destination_folder.empty() ||
        IsUncHostRootPath(destination_folder)) {
        return false;
    }

    std::vector<std::wstring> paths;
    bool is_move = false;

    {
        auto clip = ScopedClipboard::Open(owner_hwnd);
        if (!clip) {
            return false;
        }

        HANDLE h_drop = ::GetClipboardData(CF_HDROP);
        if (h_drop != nullptr) {
            auto hdrop = static_cast<HDROP>(h_drop);
            const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = ::DragQueryFileW(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    ::DragQueryFileW(hdrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
            }
        }

        const UINT cf_effect = ::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
        if (cf_effect != 0 && ::IsClipboardFormatAvailable(cf_effect)) {
            HANDLE h_eff = ::GetClipboardData(cf_effect);
            ScopedGlobalLock lock_eff(h_eff);
            if (lock_eff && lock_eff.Size() >= sizeof(DWORD)) {
                const DWORD eff = *static_cast<const DWORD*>(lock_eff.Get());
                if ((eff & DROPEFFECT_MOVE) != 0 && (eff & DROPEFFECT_COPY) == 0) {
                    is_move = true;
                }
            }
        }
    }

    if (paths.empty()) {
        return false;
    }

    if (is_move) {
        MoveItemsAsync(std::move(paths), std::move(destination_folder), owner_hwnd, std::move(on_complete));
    } else {
        CopyItemsAsync(std::move(paths), std::move(destination_folder), owner_hwnd, std::move(on_complete));
    }
    return true;
}

bool FileOperationEngine::PasteShortcutsFromClipboardAsync(
    std::wstring destination_folder,
    HWND owner_hwnd,
    OperationCallback on_complete) {
    if (!CanPasteFilesFromClipboard()) {
        return false;
    }

    std::vector<std::wstring> paths;
    {
        auto clip = ScopedClipboard::Open(owner_hwnd);
        if (!clip) {
            return false;
        }

        HANDLE h_drop = ::GetClipboardData(CF_HDROP);
        if (h_drop != nullptr) {
            auto hdrop = static_cast<HDROP>(h_drop);
            const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = ::DragQueryFileW(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    ::DragQueryFileW(hdrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
            }
        }
    }

    if (paths.empty()) {
        return false;
    }

    CreateShortcutsAsync(
        std::move(paths), std::move(destination_folder), owner_hwnd, std::move(on_complete));
    return true;
}

bool FileOperationEngine::CopyQuotedPathsToClipboard(
    std::span<const std::wstring> file_paths,
    HWND owner_hwnd) {
    if (file_paths.empty()) {
        return false;
    }

    std::wstring joined;
    for (size_t i = 0; i < file_paths.size(); ++i) {
        if (i > 0) {
            joined += L"\r\n";
        }
        joined += L'"';
        joined += FileSystemUtils::StripExtendedLengthPrefix(file_paths[i]);
        joined += L'"';
    }

    ScopedGlobalMem text_mem(CreateUnicodeTextGlobal(joined));
    if (!text_mem) {
        return false;
    }

    auto clip = ScopedClipboard::Open(owner_hwnd);
    if (!clip || !::EmptyClipboard()) {
        return false;
    }
    return SetClipboardGlobalData(CF_UNICODETEXT, text_mem);
}

void FileOperationEngine::PushUndoTransaction(UndoTransaction transaction) {
    if (transaction.created_filetime_100ns == 0) {
        transaction.created_filetime_100ns = GetCurrentSystemFileTime100ns();
    }
    if (transaction.kind == UndoTransactionKind::Copy ||
        transaction.kind == UndoTransactionKind::NewItem) {
        for (auto& rec : transaction.file_records) {
            if (rec.initial_write_time_100ns == 0) {
                CaptureCreatedItemBaseline(rec);
            }
        }
    }

    std::lock_guard lock(undo_mutex_);
    if (undo_stack_.size() >= kMaxUndoStackDepth) {
        undo_stack_.erase(undo_stack_.begin());
    }
    undo_stack_.push_back(std::move(transaction));
    redo_stack_.clear();
}

void FileOperationEngine::PushDesktopLayoutUndo(std::vector<DesktopGridCoordDelta> deltas) {
    if (deltas.empty()) {
        return;
    }
    UndoTransaction tx{};
    tx.kind = UndoTransactionKind::DesktopLayoutMove;
    tx.layout_deltas = std::move(deltas);
    tx.timestamp_ms = ::GetTickCount64();
    PushUndoTransaction(std::move(tx));
}

bool FileOperationEngine::CanUndo() const noexcept {
    std::lock_guard lock(undo_mutex_);
    return !undo_stack_.empty();
}

bool FileOperationEngine::CanRedo() const noexcept {
    std::lock_guard lock(undo_mutex_);
    return !redo_stack_.empty();
}

std::optional<UndoTransactionKind> FileOperationEngine::PeekUndoKind() const noexcept {
    std::lock_guard lock(undo_mutex_);
    if (undo_stack_.empty()) {
        return std::nullopt;
    }
    return undo_stack_.back().kind;
}

std::optional<UndoTransactionKind> FileOperationEngine::PeekRedoKind() const noexcept {
    std::lock_guard lock(undo_mutex_);
    if (redo_stack_.empty()) {
        return std::nullopt;
    }
    return redo_stack_.back().kind;
}

void FileOperationEngine::ClearUndoHistory() noexcept {
    std::lock_guard lock(undo_mutex_);
    undo_stack_.clear();
    redo_stack_.clear();
}

void FileOperationEngine::UndoLastAsync(HWND owner_hwnd, OperationCallback on_complete) {
    bool expected_busy = false;
    if (!undo_redo_in_flight_.compare_exchange_strong(
            expected_busy, true, std::memory_order_acq_rel)) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(
                ErrorCode::Cancelled, L"Another undo/redo operation is in progress"));
        }
        return;
    }
    auto lifetime = async_lifetime_;
    auto flight_guard = std::shared_ptr<void>(nullptr, [this, lifetime](void*) noexcept {
        if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
            undo_redo_in_flight_.store(false, std::memory_order_release);
        }
    });

    UndoTransaction tx;
    DesktopLayoutRestoreCallback layout_cb;
    {
        std::lock_guard lock(undo_mutex_);
        if (undo_stack_.empty()) {
            if (on_complete) {
                on_complete(Result<FileOperationOutcome>::Err(ErrorCode::NotFound, L"Undo stack is empty"));
            }
            return;
        }
        tx = std::move(undo_stack_.back());
        undo_stack_.pop_back();
        layout_cb = layout_restore_callback_;
    }

    // 1. Desktop icon coordinate move undo (synchronous on UI thread)
    if (tx.kind == UndoTransactionKind::DesktopLayoutMove) {
        if (layout_cb) {
            layout_cb(tx.layout_deltas, true);
        }
        {
            std::lock_guard lock(undo_mutex_);
            if (redo_stack_.size() >= kMaxUndoStackDepth) {
                redo_stack_.erase(redo_stack_.begin());
            }
            redo_stack_.push_back(std::move(tx));
        }
        if (on_complete) {
            FileOperationOutcome outcome{};
            outcome.succeeded = true;
            on_complete(Result<FileOperationOutcome>::Ok(std::move(outcome)));
        }
        return;
    }

    // 2. Physical file operation undo on STA thread
    SubmitToStaAndNotifyMain(
        [this,
         flight_guard = std::move(flight_guard),
         tx = std::move(tx),
         layout_cb = std::move(layout_cb),
         owner_hwnd]() mutable -> Result<FileOperationOutcome> {
            (void)flight_guard;
            auto return_tx_to_undo_stack = [this](UndoTransaction&& failed_tx) {
                std::lock_guard lock(undo_mutex_);
                if (undo_stack_.size() >= kMaxUndoStackDepth) {
                    undo_stack_.erase(undo_stack_.begin());
                }
                undo_stack_.push_back(std::move(failed_tx));
            };

            FileOperationOutcome outcome{};

            if (tx.kind == UndoTransactionKind::UnlinkReparsePoint) {
                bool all_ok = true;
                for (const auto& rec : tx.file_records) {
                    if (rec.reparse_snapshot.has_value() &&
                        RestoreSingleReparseNode(rec.source_path, *rec.reparse_snapshot, owner_hwnd)) {
                        outcome.created_or_affected_paths.push_back(rec.source_path);
                    } else {
                        all_ok = false;
                    }
                }
                outcome.succeeded = all_ok && !outcome.created_or_affected_paths.empty();
                outcome.hr = outcome.succeeded ? S_OK : E_FAIL;
            } else if (tx.kind == UndoTransactionKind::DeleteToRecycleBin) {
                std::vector<FileOpPairRecord> recycled_only;
                bool reparse_ok = true;
                for (const auto& rec : tx.file_records) {
                    if (rec.reparse_snapshot.has_value()) {
                        if (RestoreSingleReparseNode(rec.source_path, *rec.reparse_snapshot, owner_hwnd)) {
                            outcome.created_or_affected_paths.push_back(rec.source_path);
                        } else {
                            reparse_ok = false;
                        }
                    } else {
                        recycled_only.push_back(rec);
                    }
                }

                if (!recycled_only.empty()) {
                    auto restore_res = ExecuteRestoreFromRecycleBinOnSta(recycled_only, owner_hwnd);
                    if (restore_res.IsOk()) {
                        FileOperationOutcome sub = restore_res.Value();
                        for (auto& p : sub.created_or_affected_paths) {
                            outcome.created_or_affected_paths.push_back(std::move(p));
                        }
                        outcome.hr = sub.hr;
                        outcome.any_aborted = sub.any_aborted;
                        outcome.succeeded = sub.succeeded && reparse_ok;
                    } else {
                        return_tx_to_undo_stack(std::move(tx));
                        return restore_res;
                    }
                } else {
                    outcome.succeeded = reparse_ok && !outcome.created_or_affected_paths.empty();
                    outcome.hr = outcome.succeeded ? S_OK : E_FAIL;
                }
            } else if (tx.kind == UndoTransactionKind::Copy ||
                       tx.kind == UndoTransactionKind::NewItem ||
                       tx.kind == UndoTransactionKind::CreateShortcut) {
                // Guard against silently deleting files/folders edited by the user after creation/copy
                if (tx.kind == UndoTransactionKind::Copy || tx.kind == UndoTransactionKind::NewItem) {
                    bool any_modified = false;
                    for (const auto& rec : tx.file_records) {
                        if (IsCreatedRecordModifiedByUser(tx.kind, rec, tx.created_filetime_100ns)) {
                            any_modified = true;
                            break;
                        }
                    }
                    if (any_modified && !ConfirmModifiedItemUndoToRecycleBin(owner_hwnd)) {
                        outcome.any_aborted = true;
                        outcome.succeeded = false;
                        outcome.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                        return_tx_to_undo_stack(std::move(tx));
                        return Result<FileOperationOutcome>::Ok(std::move(outcome));
                    }
                }

                // Move created/copied items into the Recycle Bin (never silent permanent delete;
                // FOF_WANTNUKEWARNING prompts if the volume has no Recycle Bin).
                constexpr DWORD kUndoDeleteFlags =
                    FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION |
                    FOF_WANTNUKEWARNING | FOFX_SHOWELEVATIONPROMPT;
                auto op_res = CreateConfiguredFileOperation(owner_hwnd, kUndoDeleteFlags);
                if (op_res.IsError()) {
                    return_tx_to_undo_stack(std::move(tx));
                    return Result<FileOperationOutcome>::Err(op_res.Error());
                }
                auto file_op = op_res.Value();

                auto* sink = new (std::nothrow) FileOpSink();
                DWORD cookie = 0;
                if (sink) {
                    (void)file_op->Advise(sink, &cookie);
                }

                size_t staged = 0;
                for (auto& rec : tx.file_records) {
                    rec.recycled_path.clear();
                    Microsoft::WRL::ComPtr<IShellItem> created_item;
                    if (SUCCEEDED(::SHCreateItemFromParsingName(
                            rec.result_path.c_str(), nullptr, IID_PPV_ARGS(&created_item))) &&
                        created_item) {
                        if (SUCCEEDED(file_op->DeleteItem(created_item.Get(), nullptr))) {
                            ++staged;
                            outcome.created_or_affected_paths.push_back(rec.result_path);
                        }
                    }
                }

                if (staged > 0) {
                    outcome.hr = file_op->PerformOperations();
                    BOOL aborted = FALSE;
                    (void)file_op->GetAnyOperationsAborted(&aborted);
                    outcome.any_aborted = (aborted != FALSE);
                    outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted;
                }

                if (sink) {
                    if (cookie != 0) {
                        (void)file_op->Unadvise(cookie);
                    }
                    if (outcome.succeeded && !sink->pair_records.empty()) {
                        std::unordered_map<uint64_t, std::wstring> recycled_map;
                        for (const auto& srec : sink->pair_records) {
                            if (!srec.source_path.empty() && !srec.result_path.empty()) {
                                recycled_map[HashNormalizedPathFnv1a64(srec.source_path)] =
                                    srec.result_path;
                            }
                        }
                        for (auto& rec : tx.file_records) {
                            const auto it = recycled_map.find(HashNormalizedPathFnv1a64(rec.result_path));
                            if (it != recycled_map.end()) {
                                rec.recycled_path = it->second;
                            }
                        }
                    }
                    sink->Release();
                }
            } else {
                // Undo Move / Rename: omit FOF_NOCONFIRMATION so native collision UI protects
                // any newly created same-name file at the original path instead of overwriting it.
                constexpr DWORD kUndoMoveRenameFlags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
                auto op_res = CreateConfiguredFileOperation(owner_hwnd, kUndoMoveRenameFlags);
                if (op_res.IsError()) {
                    return_tx_to_undo_stack(std::move(tx));
                    return Result<FileOperationOutcome>::Err(op_res.Error());
                }
                auto file_op = op_res.Value();

                auto* sink = new (std::nothrow) FileOpSink();
                DWORD cookie = 0;
                if (sink) {
                    (void)file_op->Advise(sink, &cookie);
                }

                size_t staged = 0;
                if (tx.kind == UndoTransactionKind::Rename) {
                    // Unwind batch renames in reverse order so any chained rename resolves cleanly
                    for (auto it = tx.file_records.rbegin(); it != tx.file_records.rend(); ++it) {
                        const auto& rec = *it;
                        const std::wstring orig_name =
                            std::filesystem::path(rec.source_path).filename().wstring();
                        Microsoft::WRL::ComPtr<IShellItem> cur_item;
                        if (SUCCEEDED(::SHCreateItemFromParsingName(
                                rec.result_path.c_str(), nullptr, IID_PPV_ARGS(&cur_item))) &&
                            cur_item) {
                            if (SUCCEEDED(file_op->RenameItem(cur_item.Get(), orig_name.c_str(), nullptr))) {
                                ++staged;
                            }
                        }
                    }
                } else {
                    for (const auto& rec : tx.file_records) {
                        if (tx.kind == UndoTransactionKind::Move) {
                            const std::wstring orig_parent =
                                std::filesystem::path(rec.source_path).parent_path().wstring();
                            const std::wstring orig_name =
                                std::filesystem::path(rec.source_path).filename().wstring();
                            Microsoft::WRL::ComPtr<IShellItem> cur_item;
                            Microsoft::WRL::ComPtr<IShellItem> orig_folder;
                            if (SUCCEEDED(::SHCreateItemFromParsingName(
                                    rec.result_path.c_str(), nullptr, IID_PPV_ARGS(&cur_item))) &&
                                SUCCEEDED(::SHCreateItemFromParsingName(
                                    orig_parent.c_str(), nullptr, IID_PPV_ARGS(&orig_folder))) &&
                                cur_item && orig_folder) {
                                if (SUCCEEDED(file_op->MoveItem(
                                        cur_item.Get(), orig_folder.Get(), orig_name.c_str(), nullptr))) {
                                    ++staged;
                                }
                            }
                        }
                    }
                }

                if (staged > 0) {
                    outcome.hr = file_op->PerformOperations();
                    BOOL aborted = FALSE;
                    (void)file_op->GetAnyOperationsAborted(&aborted);
                    outcome.any_aborted = (aborted != FALSE);
                    outcome.succeeded =
                        SUCCEEDED(outcome.hr) && !outcome.any_aborted &&
                        (sink == nullptr ||
                         (!sink->any_item_failed_or_skipped &&
                          (tx.kind != UndoTransactionKind::Rename || !sink->pair_records.empty())));
                }

                if (sink) {
                    if (cookie != 0) {
                        (void)file_op->Unadvise(cookie);
                    }
                    if (!sink->pair_records.empty()) {
                        PostFolderRenamedOrMovedEvents(event_bus_, sink->pair_records);
                        if (tx.kind == UndoTransactionKind::Rename) {
                            outcome.created_or_affected_paths = std::move(sink->created_paths);
                        } else {
                            outcome.created_or_affected_paths.insert(
                                outcome.created_or_affected_paths.end(),
                                std::make_move_iterator(sink->created_paths.begin()),
                                std::make_move_iterator(sink->created_paths.end()));
                        }
                    }
                    sink->Release();
                }
            }

            if (outcome.succeeded) {
                // Restore Desktop grid coordinates if the item was moved/deleted from Desktop
                std::vector<DesktopGridCoordDelta> restored_coords;
                for (const auto& rec : tx.file_records) {
                    if (rec.saved_desktop_grid_pos.has_value()) {
                        DesktopGridCoordDelta delta{};
                        delta.item_path = rec.source_path;
                        delta.item_id_hash = HashNormalizedPathFnv1a64(rec.source_path);
                        delta.old_col = rec.saved_desktop_grid_pos->first;
                        delta.old_row = rec.saved_desktop_grid_pos->second;
                        delta.new_col = delta.old_col;
                        delta.new_row = delta.old_row;
                        restored_coords.push_back(std::move(delta));
                    }
                }

                if (!restored_coords.empty() && layout_cb && event_bus_ != nullptr) {
                    event_bus_->PostCallbackToMainThread(
                        [layout_cb, coords = std::move(restored_coords)]() {
                            layout_cb(coords, true);
                        });
                }

                if (desktop_model_ != nullptr) {
                    desktop_model_->RefreshRecycleBinState(true);
                    if (tx.kind == UndoTransactionKind::Rename && !tx.file_records.empty() &&
                        event_bus_ != nullptr) {
                        bool any_desktop = false;
                        for (const auto& rec : tx.file_records) {
                            const std::wstring parent_dir =
                                std::filesystem::path(rec.source_path).parent_path().wstring();
                            if (desktop_model_->IsDesktopFolderPath(parent_dir)) {
                                any_desktop = true;
                                break;
                            }
                        }
                        if (any_desktop) {
                            desktop_model_->RefreshNow(false);
                            for (const auto& rec : tx.file_records) {
                                const std::wstring parent_dir =
                                    std::filesystem::path(rec.source_path).parent_path().wstring();
                                if (!desktop_model_->IsDesktopFolderPath(parent_dir)) {
                                    continue;
                                }
                                std::wstring actual_new_name =
                                    std::filesystem::path(rec.source_path).filename().wstring();
                                if (tx.file_records.size() == 1 && !outcome.created_or_affected_paths.empty()) {
                                    const std::wstring leaf =
                                        std::filesystem::path(outcome.created_or_affected_paths.front())
                                            .filename()
                                            .wstring();
                                    if (!leaf.empty()) {
                                        actual_new_name = leaf;
                                    }
                                }
                                events::DesktopNamespaceChangedEvent ev{};
                                ev.kind = events::DesktopChangeKind::ItemRenamed;
                                ev.oldName = std::filesystem::path(rec.result_path).filename().wstring();
                                ev.newName = std::move(actual_new_name);
                                ev.isPublicDesktop = desktop_model_->IsPathUnderPublicDesktop(rec.source_path);
                                event_bus_->PostToMainThread(std::move(ev));
                            }
                        } else {
                            desktop_model_->RefreshNow(true);
                        }
                    } else {
                        desktop_model_->RefreshNow(true);
                    }
                }

                std::lock_guard lock(undo_mutex_);
                if (redo_stack_.size() >= kMaxUndoStackDepth) {
                    redo_stack_.erase(redo_stack_.begin());
                }
                redo_stack_.push_back(std::move(tx));
            } else {
                // Preserve transaction on undo stack if UAC was cancelled or undo failed
                return_tx_to_undo_stack(std::move(tx));
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

void FileOperationEngine::RedoLastAsync(HWND owner_hwnd, OperationCallback on_complete) {
    bool expected_busy = false;
    if (!undo_redo_in_flight_.compare_exchange_strong(
            expected_busy, true, std::memory_order_acq_rel)) {
        if (on_complete) {
            on_complete(Result<FileOperationOutcome>::Err(
                ErrorCode::Cancelled, L"Another undo/redo operation is in progress"));
        }
        return;
    }
    auto lifetime = async_lifetime_;
    auto flight_guard = std::shared_ptr<void>(nullptr, [this, lifetime](void*) noexcept {
        if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
            undo_redo_in_flight_.store(false, std::memory_order_release);
        }
    });

    UndoTransaction tx;
    DesktopLayoutRestoreCallback layout_cb;
    {
        std::lock_guard lock(undo_mutex_);
        if (redo_stack_.empty()) {
            if (on_complete) {
                on_complete(Result<FileOperationOutcome>::Err(ErrorCode::NotFound, L"Redo stack is empty"));
            }
            return;
        }
        tx = std::move(redo_stack_.back());
        redo_stack_.pop_back();
        layout_cb = layout_restore_callback_;
    }

    if (tx.kind == UndoTransactionKind::DesktopLayoutMove) {
        if (layout_cb) {
            layout_cb(tx.layout_deltas, false);
        }
        {
            std::lock_guard lock(undo_mutex_);
            undo_stack_.push_back(std::move(tx));
        }
        if (on_complete) {
            FileOperationOutcome outcome{};
            outcome.succeeded = true;
            on_complete(Result<FileOperationOutcome>::Ok(std::move(outcome)));
        }
        return;
    }

    SubmitToStaAndNotifyMain(
        [this,
         flight_guard = std::move(flight_guard),
         tx = std::move(tx),
         owner_hwnd]() mutable -> Result<FileOperationOutcome> {
            (void)flight_guard;
            auto return_tx_to_redo_stack = [this](UndoTransaction&& failed_tx) {
                std::lock_guard lock(undo_mutex_);
                if (redo_stack_.size() >= kMaxUndoStackDepth) {
                    redo_stack_.erase(redo_stack_.begin());
                }
                redo_stack_.push_back(std::move(failed_tx));
            };

            FileOperationOutcome outcome{};

            if (tx.kind == UndoTransactionKind::UnlinkReparsePoint) {
                bool all_ok = true;
                for (const auto& rec : tx.file_records) {
                    bool uac_cancelled = false;
                    if (rec.reparse_snapshot.has_value() &&
                        UnlinkSingleReparseNode(
                            rec.source_path, *rec.reparse_snapshot, owner_hwnd, uac_cancelled)) {
                        outcome.created_or_affected_paths.push_back(rec.source_path);
                    } else {
                        all_ok = false;
                        if (uac_cancelled) {
                            outcome.any_aborted = true;
                            outcome.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                            break;
                        }
                    }
                }
                outcome.succeeded =
                    all_ok && !outcome.any_aborted && !outcome.created_or_affected_paths.empty();
            } else if (tx.kind == UndoTransactionKind::CreateShortcut) {
                std::vector<FileOpPairRecord> rb_candidates;
                for (const auto& rec : tx.file_records) {
                    if (!rec.recycled_path.empty() && !rec.result_path.empty()) {
                        FileOpPairRecord rb{};
                        rb.source_path = rec.result_path;
                        rb.result_path = rec.recycled_path;
                        rb_candidates.push_back(std::move(rb));
                    }
                }

                std::unordered_set<uint64_t> restored_from_rb;
                if (!rb_candidates.empty()) {
                    auto rb_res = ExecuteRestoreFromRecycleBinOnSta(rb_candidates, owner_hwnd);
                    if (rb_res.IsOk()) {
                        const auto& sub = rb_res.Value();
                        if (sub.any_aborted) {
                            outcome.any_aborted = true;
                            outcome.hr = sub.hr;
                        } else if (sub.succeeded) {
                            for (const auto& p : sub.created_or_affected_paths) {
                                restored_from_rb.insert(HashNormalizedPathFnv1a64(p));
                                outcome.created_or_affected_paths.push_back(p);
                            }
                        }
                    }
                }

                bool all_ok = !outcome.any_aborted;
                if (!outcome.any_aborted) {
                    for (auto& rec : tx.file_records) {
                        if (restored_from_rb.contains(HashNormalizedPathFnv1a64(rec.result_path))) {
                            rec.recycled_path.clear();
                            continue;
                        }
                        if (rec.source_path.empty()) {
                            all_ok = false;
                            continue;
                        }
                        const std::wstring dest_dir =
                            std::filesystem::path(rec.result_path).parent_path().wstring();
                        const std::wstring desired_name =
                            std::filesystem::path(rec.result_path).filename().wstring();
                        std::wstring created_lnk;
                        const HRESULT hr = CreateSingleShortcutOnSta(
                            rec.source_path, dest_dir, owner_hwnd, created_lnk, desired_name);
                        if (SUCCEEDED(hr) && !created_lnk.empty()) {
                            rec.result_path = created_lnk;
                            rec.recycled_path.clear();
                            outcome.created_or_affected_paths.push_back(created_lnk);
                        } else {
                            all_ok = false;
                            outcome.hr = hr;
                            if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                                outcome.any_aborted = true;
                                break;
                            }
                        }
                    }
                }
                outcome.succeeded =
                    all_ok && !outcome.any_aborted && !outcome.created_or_affected_paths.empty();
            } else if (tx.kind == UndoTransactionKind::NewItem) {
                // 1. Prefer lossless restore from Recycle Bin (preserves ShellNew template bytes & edits)
                std::vector<FileOpPairRecord> rb_candidates;
                for (const auto& rec : tx.file_records) {
                    if (!rec.recycled_path.empty() && !rec.result_path.empty()) {
                        FileOpPairRecord rb{};
                        rb.source_path = rec.result_path;
                        rb.result_path = rec.recycled_path;
                        rb_candidates.push_back(std::move(rb));
                    }
                }

                std::unordered_set<uint64_t> restored_from_rb;
                if (!rb_candidates.empty()) {
                    auto rb_res = ExecuteRestoreFromRecycleBinOnSta(rb_candidates, owner_hwnd);
                    if (rb_res.IsOk()) {
                        const auto& sub = rb_res.Value();
                        if (sub.any_aborted) {
                            outcome.any_aborted = true;
                            outcome.hr = sub.hr;
                        } else if (sub.succeeded) {
                            for (const auto& p : sub.created_or_affected_paths) {
                                restored_from_rb.insert(HashNormalizedPathFnv1a64(p));
                                outcome.created_or_affected_paths.push_back(p);
                            }
                        }
                    }
                }

                // 2. Fallback for drives without Recycle Bin: recreate preserving ShellNew template/bytes
                std::vector<FileOpPairRecord*> fallback_new_items;
                bool template_ok = true;
                if (!outcome.any_aborted) {
                    for (auto& rec : tx.file_records) {
                        if (restored_from_rb.contains(HashNormalizedPathFnv1a64(rec.result_path))) {
                            rec.recycled_path.clear();
                            CaptureCreatedItemBaseline(rec);
                            continue;
                        }
                        if (!rec.is_directory && !rec.shell_new_template_path.empty()) {
                            const std::wstring ext_target =
                                FileSystemUtils::ToExtendedLengthPath(rec.result_path);
                            if (::CopyFileW(
                                    rec.shell_new_template_path.c_str(),
                                    ext_target.c_str(),
                                    TRUE) != FALSE) {
                                rec.recycled_path.clear();
                                CaptureCreatedItemBaseline(rec);
                                ::SHChangeNotify(
                                    SHCNE_CREATE, SHCNF_PATHW, rec.result_path.c_str(), nullptr);
                                outcome.created_or_affected_paths.push_back(rec.result_path);
                            } else {
                                template_ok = false;
                            }
                        } else {
                            fallback_new_items.push_back(&rec);
                        }
                    }
                }

                if (!fallback_new_items.empty() && !outcome.any_aborted) {
                    constexpr DWORD kFlags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
                    auto op_res = CreateConfiguredFileOperation(owner_hwnd, kFlags);
                    if (op_res.IsError()) {
                        return_tx_to_redo_stack(std::move(tx));
                        return Result<FileOperationOutcome>::Err(op_res.Error());
                    }
                    auto file_op = op_res.Value();
                    size_t staged = 0;
                    for (auto* rec_ptr : fallback_new_items) {
                        const std::wstring parent_dir =
                            std::filesystem::path(rec_ptr->result_path).parent_path().wstring();
                        const std::wstring item_name =
                            std::filesystem::path(rec_ptr->result_path).filename().wstring();
                        const DWORD attrs =
                            rec_ptr->is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                        Microsoft::WRL::ComPtr<IShellItem> folder_item;
                        if (SUCCEEDED(::SHCreateItemFromParsingName(
                                parent_dir.c_str(), nullptr, IID_PPV_ARGS(&folder_item))) &&
                            folder_item) {
                            if (SUCCEEDED(file_op->NewItem(
                                    folder_item.Get(), attrs, item_name.c_str(), nullptr, nullptr))) {
                                ++staged;
                                outcome.created_or_affected_paths.push_back(rec_ptr->result_path);
                            }
                        }
                    }
                    if (staged > 0) {
                        outcome.hr = file_op->PerformOperations();
                        BOOL aborted = FALSE;
                        (void)file_op->GetAnyOperationsAborted(&aborted);
                        outcome.any_aborted = (aborted != FALSE);
                        outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted && template_ok;
                        if (outcome.succeeded) {
                            for (auto* rec_ptr : fallback_new_items) {
                                rec_ptr->recycled_path.clear();
                                CaptureCreatedItemBaseline(*rec_ptr);
                            }
                        }
                    }
                } else {
                    outcome.succeeded =
                        template_ok && !outcome.any_aborted && !outcome.created_or_affected_paths.empty();
                }
            } else {
                // Redo Copy / Move / Rename omit FOF_NOCONFIRMATION to prevent silent overwrites;
                // Redo DeleteToRecycleBin recycles silently with FOF_WANTNUKEWARNING safety fallback.
                DWORD flags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
                if (tx.kind == UndoTransactionKind::DeleteToRecycleBin) {
                    flags |= FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE |
                             FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING;
                }
                auto op_res = CreateConfiguredFileOperation(owner_hwnd, flags);
                if (op_res.IsError()) {
                    return_tx_to_redo_stack(std::move(tx));
                    return Result<FileOperationOutcome>::Err(op_res.Error());
                }
                auto file_op = op_res.Value();

                auto* sink =
                    (tx.kind == UndoTransactionKind::DeleteToRecycleBin ||
                     tx.kind == UndoTransactionKind::Move ||
                     tx.kind == UndoTransactionKind::Rename)
                        ? new (std::nothrow) FileOpSink()
                        : nullptr;
                DWORD cookie = 0;
                if (sink) {
                    (void)file_op->Advise(sink, &cookie);
                }

                size_t staged = 0;
                bool reparse_sub_ok = true;

                for (const auto& rec : tx.file_records) {
                    if (tx.kind == UndoTransactionKind::Copy) {
                        const std::wstring dest_parent =
                            std::filesystem::path(rec.result_path).parent_path().wstring();
                        const std::wstring dest_name =
                            std::filesystem::path(rec.result_path).filename().wstring();
                        Microsoft::WRL::ComPtr<IShellItem> src_item;
                        Microsoft::WRL::ComPtr<IShellItem> dst_folder;
                        if (SUCCEEDED(::SHCreateItemFromParsingName(
                                rec.source_path.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                            SUCCEEDED(::SHCreateItemFromParsingName(
                                dest_parent.c_str(), nullptr, IID_PPV_ARGS(&dst_folder))) &&
                            src_item && dst_folder) {
                            if (SUCCEEDED(file_op->CopyItem(
                                    src_item.Get(), dst_folder.Get(), dest_name.c_str(), nullptr))) {
                                ++staged;
                            }
                        }
                    } else if (tx.kind == UndoTransactionKind::Move) {
                        const std::wstring dest_parent =
                            std::filesystem::path(rec.result_path).parent_path().wstring();
                        const std::wstring dest_name =
                            std::filesystem::path(rec.result_path).filename().wstring();
                        Microsoft::WRL::ComPtr<IShellItem> src_item;
                        Microsoft::WRL::ComPtr<IShellItem> dst_folder;
                        if (SUCCEEDED(::SHCreateItemFromParsingName(
                                rec.source_path.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                            SUCCEEDED(::SHCreateItemFromParsingName(
                                dest_parent.c_str(), nullptr, IID_PPV_ARGS(&dst_folder))) &&
                            src_item && dst_folder) {
                            if (SUCCEEDED(file_op->MoveItem(
                                    src_item.Get(), dst_folder.Get(), dest_name.c_str(), nullptr))) {
                                ++staged;
                            }
                        }
                    } else if (tx.kind == UndoTransactionKind::Rename) {
                        const std::wstring new_name =
                            std::filesystem::path(rec.result_path).filename().wstring();
                        Microsoft::WRL::ComPtr<IShellItem> src_item;
                        if (SUCCEEDED(::SHCreateItemFromParsingName(
                                rec.source_path.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                            src_item) {
                            if (SUCCEEDED(file_op->RenameItem(src_item.Get(), new_name.c_str(), nullptr))) {
                                ++staged;
                            }
                        }
                    } else if (tx.kind == UndoTransactionKind::DeleteToRecycleBin) {
                        if (rec.reparse_snapshot.has_value()) {
                            bool uac_cancelled = false;
                            if (UnlinkSingleReparseNode(
                                    rec.source_path, *rec.reparse_snapshot, owner_hwnd, uac_cancelled)) {
                                outcome.created_or_affected_paths.push_back(rec.source_path);
                            } else {
                                reparse_sub_ok = false;
                                if (uac_cancelled) {
                                    outcome.any_aborted = true;
                                }
                            }
                        } else {
                            Microsoft::WRL::ComPtr<IShellItem> src_item;
                            if (SUCCEEDED(::SHCreateItemFromParsingName(
                                    rec.source_path.c_str(), nullptr, IID_PPV_ARGS(&src_item))) &&
                                src_item) {
                                if (SUCCEEDED(file_op->DeleteItem(src_item.Get(), nullptr))) {
                                    ++staged;
                                }
                            }
                        }
                    }
                }

                if (staged > 0 && !outcome.any_aborted) {
                    outcome.hr = file_op->PerformOperations();
                    BOOL aborted = FALSE;
                    (void)file_op->GetAnyOperationsAborted(&aborted);
                    outcome.any_aborted = (aborted != FALSE);
                    outcome.succeeded =
                        SUCCEEDED(outcome.hr) && !outcome.any_aborted && reparse_sub_ok &&
                        (sink == nullptr ||
                         (!sink->any_item_failed_or_skipped &&
                          (tx.kind != UndoTransactionKind::Rename || !sink->pair_records.empty())));
                } else if (staged == 0) {
                    outcome.succeeded =
                        reparse_sub_ok && !outcome.any_aborted && !outcome.created_or_affected_paths.empty();
                }

                if (outcome.succeeded && tx.kind == UndoTransactionKind::Copy) {
                    tx.created_filetime_100ns = GetCurrentSystemFileTime100ns();
                    for (auto& rec : tx.file_records) {
                        rec.recycled_path.clear();
                        CaptureCreatedItemBaseline(rec);
                    }
                }

                if (sink) {
                    if (cookie != 0) {
                        (void)file_op->Unadvise(cookie);
                    }
                    if (!sink->created_paths.empty()) {
                        outcome.created_or_affected_paths.insert(
                            outcome.created_or_affected_paths.end(),
                            std::make_move_iterator(sink->created_paths.begin()),
                            std::make_move_iterator(sink->created_paths.end()));
                    }
                    if (!sink->pair_records.empty()) {
                        if (tx.kind == UndoTransactionKind::DeleteToRecycleBin && outcome.succeeded) {
                            // Update recycled $R paths on re-delete so subsequent Ctrl+Z finds the new Recycle Bin entry!
                            std::unordered_map<uint64_t, std::wstring> new_recycled_map;
                            for (const auto& srec : sink->pair_records) {
                                if (!srec.source_path.empty() && !srec.result_path.empty()) {
                                    new_recycled_map[HashNormalizedPathFnv1a64(srec.source_path)] =
                                        srec.result_path;
                                }
                            }
                            for (auto& rec : tx.file_records) {
                                const auto it = new_recycled_map.find(HashNormalizedPathFnv1a64(rec.source_path));
                                if (it != new_recycled_map.end()) {
                                    rec.result_path = it->second;
                                }
                            }
                        } else if (tx.kind == UndoTransactionKind::Move || tx.kind == UndoTransactionKind::Rename) {
                            PostFolderRenamedOrMovedEvents(event_bus_, sink->pair_records);
                        }
                    }
                    sink->Release();
                }
            }

            if (outcome.succeeded) {
                if (desktop_model_ != nullptr) {
                    desktop_model_->RefreshRecycleBinState(true);
                    if (tx.kind == UndoTransactionKind::Rename && !tx.file_records.empty() &&
                        event_bus_ != nullptr) {
                        bool any_desktop = false;
                        for (const auto& rec : tx.file_records) {
                            const std::wstring parent_dir =
                                std::filesystem::path(rec.source_path).parent_path().wstring();
                            if (desktop_model_->IsDesktopFolderPath(parent_dir)) {
                                any_desktop = true;
                                break;
                            }
                        }
                        if (any_desktop) {
                            desktop_model_->RefreshNow(false);
                            for (const auto& rec : tx.file_records) {
                                const std::wstring parent_dir =
                                    std::filesystem::path(rec.source_path).parent_path().wstring();
                                if (!desktop_model_->IsDesktopFolderPath(parent_dir)) {
                                    continue;
                                }
                                std::wstring actual_new_name =
                                    std::filesystem::path(rec.result_path).filename().wstring();
                                if (tx.file_records.size() == 1 && !outcome.created_or_affected_paths.empty()) {
                                    const std::wstring leaf =
                                        std::filesystem::path(outcome.created_or_affected_paths.front())
                                            .filename()
                                            .wstring();
                                    if (!leaf.empty()) {
                                        actual_new_name = leaf;
                                    }
                                }
                                events::DesktopNamespaceChangedEvent ev{};
                                ev.kind = events::DesktopChangeKind::ItemRenamed;
                                ev.oldName = std::filesystem::path(rec.source_path).filename().wstring();
                                ev.newName = std::move(actual_new_name);
                                ev.isPublicDesktop = desktop_model_->IsPathUnderPublicDesktop(rec.source_path);
                                event_bus_->PostToMainThread(std::move(ev));
                            }
                        } else {
                            desktop_model_->RefreshNow(true);
                        }
                    } else {
                        desktop_model_->RefreshNow(true);
                    }
                }
                std::lock_guard lock(undo_mutex_);
                if (undo_stack_.size() >= kMaxUndoStackDepth) {
                    undo_stack_.erase(undo_stack_.begin());
                }
                undo_stack_.push_back(std::move(tx));
            } else {
                // Preserve transaction on redo stack if UAC was cancelled or redo failed
                return_tx_to_redo_stack(std::move(tx));
            }

            return Result<FileOperationOutcome>::Ok(std::move(outcome));
        },
        std::move(on_complete));
}

Result<FileOperationOutcome> FileOperationEngine::ExecuteRestoreFromRecycleBinOnSta(
    const std::vector<FileOpPairRecord>& records,
    HWND owner_hwnd) {
    // Omit FOF_NOCONFIRMATION so native collision UI prompts if a new file already occupies the path
    constexpr DWORD kFlags = FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
    auto op_res = CreateConfiguredFileOperation(owner_hwnd, kFlags);
    if (op_res.IsError()) {
        return Result<FileOperationOutcome>::Err(op_res.Error());
    }
    auto file_op = op_res.Value();

    size_t staged = 0;
    FileOperationOutcome outcome{};

    // PSGUID_DISPLACED: {9B174B33-40FF-11D2-A27E-00C04FC30871}
    static constexpr PROPERTYKEY kPkeyDisplacedFrom = {
        {0x9B174B33, 0x40FF, 0x11D2, {0xA2, 0x7E, 0x00, 0xC0, 0x4F, 0xC3, 0x08, 0x71}},
        2 /* PID_DISPLACED_FROM */};
    static constexpr PROPERTYKEY kPkeyDisplacedDate = {
        {0x9B174B33, 0x40FF, 0x11D2, {0xA2, 0x7E, 0x00, 0xC0, 0x4F, 0xC3, 0x08, 0x71}},
        3 /* PID_DISPLACED_DATE */};

    // First try using the recycled item path ($R...) captured by PostDeleteItem if available
    for (const auto& rec : records) {
        if (!rec.result_path.empty() && !rec.source_path.empty()) {
            const std::wstring orig_parent =
                std::filesystem::path(rec.source_path).parent_path().wstring();
            const std::wstring orig_name =
                std::filesystem::path(rec.source_path).filename().wstring();

            Microsoft::WRL::ComPtr<IShellItem> recycled_item;
            Microsoft::WRL::ComPtr<IShellItem> orig_folder;
            if (SUCCEEDED(::SHCreateItemFromParsingName(
                    rec.result_path.c_str(), nullptr, IID_PPV_ARGS(&recycled_item))) &&
                SUCCEEDED(::SHCreateItemFromParsingName(
                    orig_parent.c_str(), nullptr, IID_PPV_ARGS(&orig_folder))) &&
                recycled_item && orig_folder) {
                if (SUCCEEDED(file_op->MoveItem(
                        recycled_item.Get(), orig_folder.Get(), orig_name.c_str(), nullptr))) {
                    ++staged;
                    outcome.created_or_affected_paths.push_back(rec.source_path);
                    continue;
                }
            }
        }

        // Fallback: Enumerate RecycleBinFolder matching original folder (PID_DISPLACED_FROM),
        // filename/stem, and picking the most recently deleted candidate (PID_DISPLACED_DATE).
        Microsoft::WRL::ComPtr<IShellItem> rb_folder_item;
        if (SUCCEEDED(::SHGetKnownFolderItem(
                FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&rb_folder_item))) &&
            rb_folder_item) {
            Microsoft::WRL::ComPtr<IEnumShellItems> enum_items;
            if (SUCCEEDED(rb_folder_item->BindToHandler(
                    nullptr, BHID_EnumItems, IID_PPV_ARGS(&enum_items))) &&
                enum_items) {
                const std::filesystem::path src_p(rec.source_path);
                const std::wstring target_name = src_p.filename().wstring();
                const std::wstring target_stem = src_p.stem().wstring();
                const std::wstring orig_parent = src_p.parent_path().wstring();
                const uint64_t orig_parent_hash = HashNormalizedPathFnv1a64(orig_parent);

                Microsoft::WRL::ComPtr<IShellItem> best_match;
                uint64_t best_deleted_time = 0;

                Microsoft::WRL::ComPtr<IShellItem> child;
                ULONG fetched = 0;
                while (enum_items->Next(1, &child, &fetched) == S_OK && fetched == 1 && child) {
                    bool name_matched = false;
                    PWSTR disp_name = nullptr;
                    if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY, &disp_name)) && disp_name) {
                        name_matched =
                            EqualsIgnoreCase(target_name, disp_name) ||
                            (!target_stem.empty() && EqualsIgnoreCase(target_stem, disp_name));
                        ::CoTaskMemFree(disp_name);
                    }

                    if (name_matched) {
                        bool location_ok = true;
                        uint64_t deleted_time = 1;
                        Microsoft::WRL::ComPtr<IShellItem2> child2;
                        if (SUCCEEDED(child.As(&child2)) && child2) {
                            PWSTR orig_loc = nullptr;
                            if (SUCCEEDED(child2->GetString(kPkeyDisplacedFrom, &orig_loc)) && orig_loc) {
                                location_ok =
                                    (HashNormalizedPathFnv1a64(orig_loc) == orig_parent_hash);
                                ::CoTaskMemFree(orig_loc);
                            }
                            FILETIME ft{};
                            if (SUCCEEDED(child2->GetFileTime(kPkeyDisplacedDate, &ft))) {
                                deleted_time =
                                    (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
                                    static_cast<uint64_t>(ft.dwLowDateTime);
                            }
                        }

                        if (location_ok && (!best_match || deleted_time >= best_deleted_time)) {
                            best_match = child;
                            best_deleted_time = deleted_time;
                        }
                    }
                    child.Reset();
                }

                if (best_match) {
                    Microsoft::WRL::ComPtr<IShellItem> orig_folder;
                    if (SUCCEEDED(::SHCreateItemFromParsingName(
                            orig_parent.c_str(), nullptr, IID_PPV_ARGS(&orig_folder))) &&
                        orig_folder) {
                        if (SUCCEEDED(file_op->MoveItem(
                                best_match.Get(), orig_folder.Get(), target_name.c_str(), nullptr))) {
                            ++staged;
                            outcome.created_or_affected_paths.push_back(rec.source_path);
                        }
                    }
                }
            }
        }
    }

    if (staged > 0) {
        outcome.hr = file_op->PerformOperations();
        BOOL aborted = FALSE;
        (void)file_op->GetAnyOperationsAborted(&aborted);
        outcome.any_aborted = (aborted != FALSE);
        outcome.succeeded = SUCCEEDED(outcome.hr) && !outcome.any_aborted;
    }
    return Result<FileOperationOutcome>::Ok(std::move(outcome));
}

} // namespace liteshell::shell_view
