#include "os/pch.h"
#include "os/system/GlobalMemoryGuard.h"

namespace liteshell::os {

ScopedClipboard ScopedClipboard::Open(
    HWND hwnd_owner, uint32_t max_retries, uint32_t retry_sleep_ms) noexcept {
    for (uint32_t attempt = 0; attempt <= max_retries; ++attempt) {
        if (::OpenClipboard(hwnd_owner) != FALSE) {
            return ScopedClipboard(true);
        }
        if (attempt < max_retries && retry_sleep_ms > 0) {
            ::Sleep(retry_sleep_ms);
        }
    }
    return ScopedClipboard(false);
}

HGLOBAL CreateGlobalBuffer(
    const void* data, size_t size, bool append_null_byte) noexcept {
    if (size > 0 && data == nullptr) {
        return nullptr;
    }

    const size_t extra = append_null_byte ? 1u : 0u;
    if (size > (std::numeric_limits<size_t>::max)() - extra) {
        return nullptr;
    }

    const size_t total_size = (std::max)(static_cast<size_t>(1), size + extra);
    ScopedGlobalMem hmem(::GlobalAlloc(GMEM_MOVEABLE, total_size));
    if (!hmem) {
        return nullptr;
    }

    ScopedGlobalLock lock(hmem.Get());
    if (!lock) {
        return nullptr;
    }

    auto* dst = static_cast<uint8_t*>(lock.Get());
    if (size > 0) {
        std::memcpy(dst, data, size);
    }
    if (append_null_byte || size == 0) {
        dst[size] = 0;
    }

    return hmem.Release();
}

HGLOBAL DupGlobalMem(HGLOBAL hmem) noexcept {
    if (hmem == nullptr) {
        return nullptr;
    }

    const SIZE_T src_size = ::GlobalSize(hmem);
    if (src_size == 0) {
        return nullptr;
    }

    ScopedGlobalLock src_lock(hmem);
    if (!src_lock) {
        return nullptr;
    }

    return CreateGlobalBuffer(src_lock.Get(), static_cast<size_t>(src_size), false);
}

HGLOBAL CreateHDropGlobal(std::wstring_view file_path) noexcept {
    if (file_path.empty()) {
        return nullptr;
    }
    const std::wstring single(file_path);
    return CreateMultiFilesHDropGlobal(std::span<const std::wstring>(&single, 1));
}

HGLOBAL CreateMultiFilesHDropGlobal(
    std::span<const std::wstring> file_paths) noexcept {
    if (file_paths.empty()) {
        return nullptr;
    }

    size_t total_chars = 1; // Final trailing L'\0' of the double-null-terminated list
    size_t valid_count = 0;
    for (const auto& path : file_paths) {
        if (!path.empty()) {
            total_chars += path.size() + 1;
            ++valid_count;
        }
    }

    if (valid_count == 0) {
        return nullptr;
    }

    if (total_chars > ((std::numeric_limits<size_t>::max)() - sizeof(DROPFILES)) / sizeof(wchar_t)) {
        return nullptr;
    }
    const size_t total_bytes = sizeof(DROPFILES) + total_chars * sizeof(wchar_t);
    ScopedGlobalMem hmem(::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total_bytes));
    if (!hmem) {
        return nullptr;
    }

    ScopedGlobalLock lock(hmem.Get());
    if (!lock) {
        return nullptr;
    }

    auto* df = static_cast<DROPFILES*>(lock.Get());
    df->pFiles = sizeof(DROPFILES);
    df->pt.x = 0;
    df->pt.y = 0;
    df->fNC = FALSE;
    df->fWide = TRUE;

    auto* cursor = reinterpret_cast<wchar_t*>(
        static_cast<uint8_t*>(lock.Get()) + sizeof(DROPFILES));

    for (const auto& path : file_paths) {
        if (path.empty()) {
            continue;
        }
        std::memcpy(cursor, path.data(), path.size() * sizeof(wchar_t));
        cursor += path.size();
        *cursor++ = L'\0';
    }
    *cursor = L'\0';

    return hmem.Release();
}

HGLOBAL CreateDwordGlobal(DWORD value) noexcept {
    return CreateGlobalBuffer(&value, sizeof(DWORD), false);
}

HGLOBAL CreateUnicodeTextGlobal(std::wstring_view text) noexcept {
    if (text.size() >= (std::numeric_limits<size_t>::max)() / sizeof(wchar_t)) {
        return nullptr;
    }
    const size_t byte_len = (text.size() + 1) * sizeof(wchar_t);
    ScopedGlobalMem hmem(::GlobalAlloc(GMEM_MOVEABLE, byte_len));
    if (!hmem) {
        return nullptr;
    }

    ScopedGlobalLock lock(hmem.Get());
    if (!lock) {
        return nullptr;
    }

    auto* dst = static_cast<wchar_t*>(lock.Get());
    if (!text.empty()) {
        std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
    }
    dst[text.size()] = L'\0';
    return hmem.Release();
}

HGLOBAL CreateNullTerminatedBytesGlobal(std::span<const uint8_t> bytes) noexcept {
    const bool already_null_terminated = (!bytes.empty() && bytes.back() == 0);
    return CreateGlobalBuffer(bytes.data(), bytes.size(), !already_null_terminated);
}

bool SetClipboardGlobalData(UINT format, ScopedGlobalMem& mem) noexcept {
    if (!mem) {
        return false;
    }
    if (::SetClipboardData(format, mem.Get()) == nullptr) {
        return false;
    }
    // SetClipboardData succeeded; OS now owns the HGLOBAL handle
    (void)mem.Release();
    return true;
}

} // namespace liteshell::os
