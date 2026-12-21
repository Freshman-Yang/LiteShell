#pragma once

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::worker {

inline constexpr uint32_t kWorkerFrameMagic = 0x57534C4Bu; // 'KLSW'
inline constexpr uint32_t kMaxWorkerFrameBytes = 16u * 1024u * 1024u;

// ============================================================================
// Medium-IL Watchdog Worker Broker Protocol
// Allows UIAccess=1 LiteShell.Host.exe to spawn LiteShell.Worker.exe at clean
// Medium-IL (UIAccess=0) via supervised LiteShell.Watchdog.exe while preserving
// KILL_ON_JOB_CLOSE lifecycle, explicit handle whitelisting, and read-only SHM.
// ============================================================================
inline constexpr uint32_t kWorkerBrokerMagic = 0x4C535742u; // 'LSWB'
inline constexpr uint32_t kWorkerBrokerVersion = 1u;
inline constexpr uint32_t kWorkerBrokerFlagHasShm = 1u << 0u;

enum class WorkerLaunchMode : uint32_t {
    ProbeOcr = 1,
    ProbeEncoders = 2,
    Ocr = 3,
    Record = 4,
};

[[nodiscard]] inline std::wstring BuildSessionWorkerBrokerPipeName(uint32_t session_id) {
    return L"\\\\.\\pipe\\LiteShell_WorkerBroker_S" + std::to_wstring(session_id);
}

[[nodiscard]] inline const wchar_t* WorkerLaunchModeToSwitch(WorkerLaunchMode mode) noexcept {
    switch (mode) {
        case WorkerLaunchMode::ProbeOcr: return L"--probe-ocr";
        case WorkerLaunchMode::ProbeEncoders: return L"--probe-encoders";
        case WorkerLaunchMode::Ocr: return L"--ocr";
        case WorkerLaunchMode::Record: return L"--record";
        default: return nullptr;
    }
}

[[nodiscard]] inline bool TryParseWorkerLaunchMode(
    std::wstring_view mode_switch,
    WorkerLaunchMode& out_mode) noexcept {
    if (mode_switch == L"--probe-ocr") {
        out_mode = WorkerLaunchMode::ProbeOcr;
        return true;
    }
    if (mode_switch == L"--probe-encoders") {
        out_mode = WorkerLaunchMode::ProbeEncoders;
        return true;
    }
    if (mode_switch == L"--ocr") {
        out_mode = WorkerLaunchMode::Ocr;
        return true;
    }
    if (mode_switch == L"--record") {
        out_mode = WorkerLaunchMode::Record;
        return true;
    }
    return false;
}

#pragma pack(push, 1)
struct WorkerBrokerReady {
    uint32_t magic{kWorkerBrokerMagic};
    uint32_t version{kWorkerBrokerVersion};
};

struct WorkerBrokerLaunchRequest {
    uint32_t magic{kWorkerBrokerMagic};
    uint32_t version{kWorkerBrokerVersion};
    uint32_t mode{0};
    uint32_t flags{0};
    uint64_t in_pipe_handle{0};
    uint64_t out_pipe_handle{0};
    uint64_t shm_handle{0};
};

struct WorkerBrokerLaunchResponse {
    uint32_t magic{kWorkerBrokerMagic};
    uint32_t version{kWorkerBrokerVersion};
    uint32_t succeeded{0};
    uint32_t win32_error{0};
    uint32_t worker_pid{0};
    uint32_t reserved{0};
};

struct WorkerBrokerResumeAck {
    uint32_t magic{kWorkerBrokerMagic};
    uint32_t version{kWorkerBrokerVersion};
    uint32_t resume{0};
    uint32_t reserved{0};
};
#pragma pack(pop)

static_assert(sizeof(WorkerBrokerReady) == 8u);
static_assert(sizeof(WorkerBrokerLaunchRequest) == 40u);
static_assert(sizeof(WorkerBrokerLaunchResponse) == 24u);
static_assert(sizeof(WorkerBrokerResumeAck) == 16u);

enum class WorkerMessageType : uint16_t {
    // Mode: --probe-ocr
    ProbeOcrRequest = 1,
    ProbeOcrResponse = 2,

    // Mode: --probe-encoders
    ProbeEncodersResponse = 10,

    // Mode: --ocr
    OcrRunRequest = 20,
    OcrRunResponse = 21,

    // Mode: --record
    RecordStartRequest = 30,
    RecordStartResponse = 31,
    RecordUpdateAudio = 32,
    RecordSetPaused = 33,
    RecordStopRequest = 34,
    RecordStoppedAck = 35,
    RecordEventTargetClosed = 36,
    RecordEventError = 37,
};

#pragma pack(push, 1)
struct WorkerFrameHeader {
    uint32_t magic{kWorkerFrameMagic};
    uint16_t type{0};
    uint16_t flags{0};
    uint32_t length{0};
};
#pragma pack(pop)

static_assert(sizeof(WorkerFrameHeader) == 12u);

class ByteWriter {
public:
    void Reserve(size_t bytes) { buf_.reserve(bytes); }

    void WriteU8(uint8_t v) { buf_.push_back(v); }

    void WriteU16(uint16_t v) { AppendRaw(&v, sizeof(v)); }
    void WriteU32(uint32_t v) { AppendRaw(&v, sizeof(v)); }
    void WriteU64(uint64_t v) { AppendRaw(&v, sizeof(v)); }
    void WriteI32(int32_t v) { AppendRaw(&v, sizeof(v)); }
    void WriteI64(int64_t v) { AppendRaw(&v, sizeof(v)); }
    void WriteF32(float v) { AppendRaw(&v, sizeof(v)); }

    void WriteString(std::string_view s) {
        const uint32_t len = static_cast<uint32_t>(
            s.size() <= (std::numeric_limits<uint32_t>::max)() ? s.size() : 0u);
        WriteU32(len);
        if (len > 0) {
            AppendRaw(s.data(), len);
        }
    }

    void WriteWString(std::wstring_view s) {
        const uint32_t count = static_cast<uint32_t>(
            s.size() <= ((std::numeric_limits<uint32_t>::max)() / sizeof(wchar_t)) ? s.size() : 0u);
        WriteU32(count);
        if (count > 0) {
            AppendRaw(s.data(), static_cast<size_t>(count) * sizeof(wchar_t));
        }
    }

    [[nodiscard]] const std::vector<uint8_t>& Data() const noexcept { return buf_; }
    [[nodiscard]] std::vector<uint8_t> Take() noexcept { return std::move(buf_); }

private:
    void AppendRaw(const void* data, size_t bytes) {
        const size_t off = buf_.size();
        buf_.resize(off + bytes);
        std::memcpy(buf_.data() + off, data, bytes);
    }

    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t size) noexcept
        : data_(data), size_(size), pos_(0) {}

    explicit ByteReader(const std::vector<uint8_t>& v) noexcept
        : data_(v.data()), size_(v.size()), pos_(0) {}

    [[nodiscard]] size_t Remaining() const noexcept {
        return (pos_ <= size_) ? (size_ - pos_) : 0u;
    }

    [[nodiscard]] bool ReadU8(uint8_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadU16(uint16_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadU32(uint32_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadU64(uint64_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadI32(int32_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadI64(int64_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }
    [[nodiscard]] bool ReadF32(float& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadString(std::string& out, uint32_t max_bytes = 1024u * 1024u) {
        uint32_t len = 0;
        if (!ReadU32(len) || len > max_bytes || len > Remaining()) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    [[nodiscard]] bool ReadWString(std::wstring& out, uint32_t max_chars = 512u * 1024u) {
        uint32_t count = 0;
        if (!ReadU32(count) || count > max_chars) {
            return false;
        }
        const size_t bytes = static_cast<size_t>(count) * sizeof(wchar_t);
        if (bytes > Remaining()) {
            return false;
        }
        out.resize(count);
        if (bytes > 0) {
            std::memcpy(out.data(), data_ + pos_, bytes);
            pos_ += bytes;
        }
        return true;
    }

private:
    [[nodiscard]] bool ReadRaw(void* dst, size_t bytes) noexcept {
        if (bytes > Remaining()) {
            return false;
        }
        if (bytes > 0) {
            std::memcpy(dst, data_ + pos_, bytes);
            pos_ += bytes;
        }
        return true;
    }

    const uint8_t* data_{nullptr};
    size_t size_{0};
    size_t pos_{0};
};

[[nodiscard]] inline bool WriteAllHandle(HANDLE h, const void* data, size_t bytes) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD written = 0;
        if (::WriteFile(h, ptr, chunk, &written, nullptr) == FALSE || written == 0) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

[[nodiscard]] inline bool ReadAllHandle(HANDLE h, void* data, size_t bytes) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    auto* ptr = static_cast<uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD read_now = 0;
        if (::ReadFile(h, ptr, chunk, &read_now, nullptr) == FALSE || read_now == 0) {
            return false;
        }
        ptr += read_now;
        remaining -= read_now;
    }
    return true;
}

[[nodiscard]] inline bool WriteWorkerFrame(
    HANDLE h,
    WorkerMessageType type,
    const void* payload,
    size_t payload_bytes) noexcept {
    if (payload_bytes > kMaxWorkerFrameBytes) {
        return false;
    }
    WorkerFrameHeader hdr{};
    hdr.magic = kWorkerFrameMagic;
    hdr.type = static_cast<uint16_t>(type);
    hdr.flags = 0u;
    hdr.length = static_cast<uint32_t>(payload_bytes);
    if (!WriteAllHandle(h, &hdr, sizeof(hdr))) {
        return false;
    }
    if (payload_bytes > 0 && !WriteAllHandle(h, payload, payload_bytes)) {
        return false;
    }
    return true;
}

[[nodiscard]] inline bool WriteWorkerFrame(
    HANDLE h,
    WorkerMessageType type,
    const std::vector<uint8_t>& payload) noexcept {
    return WriteWorkerFrame(h, type, payload.data(), payload.size());
}

[[nodiscard]] inline bool ReadWorkerFrame(
    HANDLE h,
    WorkerMessageType& out_type,
    std::vector<uint8_t>& out_payload) {
    WorkerFrameHeader hdr{};
    if (!ReadAllHandle(h, &hdr, sizeof(hdr))) {
        return false;
    }
    if (hdr.magic != kWorkerFrameMagic || hdr.length > kMaxWorkerFrameBytes) {
        return false;
    }
    out_type = static_cast<WorkerMessageType>(hdr.type);
    out_payload.resize(hdr.length);
    if (hdr.length > 0 && !ReadAllHandle(h, out_payload.data(), hdr.length)) {
        out_payload.clear();
        return false;
    }
    return true;
}

} // namespace liteshell::worker
