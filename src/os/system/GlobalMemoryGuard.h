#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// HGLOBAL, Clipboard & Inter-Process Memory RAII Guards (from LiteClip GlobalMemory)
// ============================================================================

class ScopedClipboard {
public:
    explicit ScopedClipboard(bool is_open) noexcept : is_open_(is_open) {}

    // Opens the system clipboard for hwnd_owner with optional short retry on contention.
    [[nodiscard]] static ScopedClipboard Open(
        HWND hwnd_owner = nullptr, uint32_t max_retries = 3, uint32_t retry_sleep_ms = 5) noexcept;

    ~ScopedClipboard() noexcept {
        CloseNow();
    }

    ScopedClipboard(const ScopedClipboard&) = delete;
    ScopedClipboard& operator=(const ScopedClipboard&) = delete;

    ScopedClipboard(ScopedClipboard&& other) noexcept : is_open_(other.is_open_) {
        other.is_open_ = false;
    }

    ScopedClipboard& operator=(ScopedClipboard&& other) noexcept {
        if (this != &other) {
            CloseNow();
            is_open_ = other.is_open_;
            other.is_open_ = false;
        }
        return *this;
    }

    void CloseNow() noexcept {
        if (is_open_) {
            ::CloseClipboard();
            is_open_ = false;
        }
    }

    [[nodiscard]] bool IsOpen() const noexcept { return is_open_; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_open_; }

private:
    bool is_open_ = false;
};

class ScopedGlobalLock {
public:
    explicit ScopedGlobalLock(HGLOBAL hglobal) noexcept
        : hglobal_(hglobal),
          ptr_(hglobal ? ::GlobalLock(hglobal) : nullptr),
          size_(hglobal ? static_cast<size_t>(::GlobalSize(hglobal)) : 0) {}

    ~ScopedGlobalLock() noexcept {
        if (ptr_ && hglobal_) {
            ::GlobalUnlock(hglobal_);
        }
    }

    ScopedGlobalLock(const ScopedGlobalLock&) = delete;
    ScopedGlobalLock& operator=(const ScopedGlobalLock&) = delete;

    [[nodiscard]] void* Get() const noexcept { return ptr_; }
    [[nodiscard]] const uint8_t* Bytes() const noexcept {
        return static_cast<const uint8_t*>(ptr_);
    }
    [[nodiscard]] size_t Size() const noexcept { return size_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    HGLOBAL hglobal_ = nullptr;
    void* ptr_ = nullptr;
    size_t size_ = 0;
};

class ScopedGlobalMem {
public:
    explicit ScopedGlobalMem(HGLOBAL hmem = nullptr) noexcept : hmem_(hmem) {}
    ~ScopedGlobalMem() noexcept {
        Reset();
    }

    ScopedGlobalMem(const ScopedGlobalMem&) = delete;
    ScopedGlobalMem& operator=(const ScopedGlobalMem&) = delete;

    ScopedGlobalMem(ScopedGlobalMem&& other) noexcept : hmem_(other.Release()) {}

    ScopedGlobalMem& operator=(ScopedGlobalMem&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    void Reset(HGLOBAL hmem = nullptr) noexcept {
        if (hmem_ && hmem_ != hmem) {
            ::GlobalFree(hmem_);
        }
        hmem_ = hmem;
    }

    [[nodiscard]] HGLOBAL Get() const noexcept { return hmem_; }
    [[nodiscard]] explicit operator bool() const noexcept { return hmem_ != nullptr; }

    HGLOBAL Release() noexcept {
        HGLOBAL tmp = hmem_;
        hmem_ = nullptr;
        return tmp;
    }

private:
    HGLOBAL hmem_ = nullptr;
};

class ScopedBoolReset {
public:
    explicit ScopedBoolReset(bool& flag) noexcept : flag_(flag) {}
    ~ScopedBoolReset() noexcept { flag_ = false; }

    ScopedBoolReset(const ScopedBoolReset&) = delete;
    ScopedBoolReset& operator=(const ScopedBoolReset&) = delete;

private:
    bool& flag_;
};

// Allocates and copies a generic GMEM_MOVEABLE HGLOBAL buffer, optionally appending a trailing '\0'.
[[nodiscard]] HGLOBAL CreateGlobalBuffer(
    const void* data, size_t size, bool append_null_byte = false) noexcept;

// Deep-copies an HGLOBAL so multiple IDataObject::GetData callers can free their own handles safely.
[[nodiscard]] HGLOBAL DupGlobalMem(HGLOBAL hmem) noexcept;

// Constructs a CF_HDROP HGLOBAL (DROPFILES header + double-null-terminated wide path list).
[[nodiscard]] HGLOBAL CreateHDropGlobal(std::wstring_view file_path) noexcept;
[[nodiscard]] HGLOBAL CreateMultiFilesHDropGlobal(
    std::span<const std::wstring> file_paths) noexcept;

// Constructs a 4-byte DWORD HGLOBAL (e.g. for CFSTR_PREFERREDDROPEFFECT).
[[nodiscard]] HGLOBAL CreateDwordGlobal(DWORD value) noexcept;

// Constructs a CF_UNICODETEXT HGLOBAL (guaranteed trailing L'\0').
[[nodiscard]] HGLOBAL CreateUnicodeTextGlobal(std::wstring_view text) noexcept;

// Constructs a null-terminated byte buffer HGLOBAL (for HTML Format / Rich Text Format).
[[nodiscard]] HGLOBAL CreateNullTerminatedBytesGlobal(
    std::span<const uint8_t> bytes) noexcept;

// Writes ScopedGlobalMem to the open system clipboard and transfers ownership on success.
[[nodiscard]] bool SetClipboardGlobalData(UINT format, ScopedGlobalMem& mem) noexcept;

} // namespace liteshell::os

namespace liteshell {
using os::CreateDwordGlobal;
using os::CreateGlobalBuffer;
using os::CreateHDropGlobal;
using os::CreateMultiFilesHDropGlobal;
using os::CreateNullTerminatedBytesGlobal;
using os::CreateUnicodeTextGlobal;
using os::DupGlobalMem;
using os::ScopedBoolReset;
using os::ScopedClipboard;
using os::ScopedGlobalLock;
using os::ScopedGlobalMem;
using os::SetClipboardGlobalData;
} // namespace liteshell
