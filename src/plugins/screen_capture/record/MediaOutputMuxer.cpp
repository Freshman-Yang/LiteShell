#include "os/pch.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"

#include "common/I18n.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <winioctl.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kAudioSampleRate = 48000;
constexpr uint16_t kAudioChannels = 2;
constexpr uint16_t kWavFloatBitsPerSample = 32;
constexpr uint16_t kAacPcmBitsPerSample = 16;
constexpr uint32_t kAacAvgBytesPerSecond = 24000; // 192 kbps stereo AAC
constexpr uint32_t kVideoFps = 60;
constexpr uint16_t kWaveFormatIeeeFloatTag = 0x0003;
constexpr size_t kWavWriteBufferBytes = 64u * 1024u;
constexpr size_t kMaxNv12BufferPoolSize = 4u;

[[nodiscard]] int64_t QueryQpcNow() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view input) {
    std::wstring lowered(input);
    for (wchar_t& ch : lowered) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return lowered;
}

#pragma pack(push, 1)
struct RiffWaveFloatHeader {
    char riff_id[4]{'R', 'I', 'F', 'F'};
    uint32_t riff_size{36};
    char wave_id[4]{'W', 'A', 'V', 'E'};
    char fmt_id[4]{'f', 'm', 't', ' '};
    uint32_t fmt_size{16};
    uint16_t audio_format{kWaveFormatIeeeFloatTag};
    uint16_t num_channels{kAudioChannels};
    uint32_t sample_rate{kAudioSampleRate};
    uint32_t byte_rate{kAudioSampleRate * kAudioChannels * (kWavFloatBitsPerSample / 8u)};
    uint16_t block_align{kAudioChannels * (kWavFloatBitsPerSample / 8u)};
    uint16_t bits_per_sample{kWavFloatBitsPerSample};
    char data_id[4]{'d', 'a', 't', 'a'};
    uint32_t data_size{0};
};
#pragma pack(pop)

static_assert(sizeof(RiffWaveFloatHeader) == 44, "Standard IEEE float WAV header must be 44 bytes.");

class LosslessFloatWavWriter {
public:
    LosslessFloatWavWriter() = default;
    ~LosslessFloatWavWriter() noexcept {
        Finalize();
    }

    LosslessFloatWavWriter(const LosslessFloatWavWriter&) = delete;
    LosslessFloatWavWriter& operator=(const LosslessFloatWavWriter&) = delete;

    LosslessFloatWavWriter(LosslessFloatWavWriter&& other) noexcept
        : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)),
          path_(std::move(other.path_)),
          buffer_(std::move(other.buffer_)),
          total_data_bytes_(std::exchange(other.total_data_bytes_, 0)) {}

    LosslessFloatWavWriter& operator=(LosslessFloatWavWriter&& other) noexcept {
        if (this != &other) {
            Finalize();
            handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
            path_ = std::move(other.path_);
            buffer_ = std::move(other.buffer_);
            total_data_bytes_ = std::exchange(other.total_data_bytes_, 0);
        }
        return *this;
    }

    [[nodiscard]] bool Open(const std::filesystem::path& file_path) {
        Finalize();

        handle_ = ::CreateFileW(
            file_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        RiffWaveFloatHeader header{};
        DWORD written = 0;
        if (::WriteFile(handle_, &header, sizeof(header), &written, nullptr) == FALSE ||
            written != sizeof(header)) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
            std::error_code ec;
            std::filesystem::remove(file_path, ec);
            return false;
        }

        path_ = file_path;
        buffer_.clear();
        buffer_.reserve(kWavWriteBufferBytes);
        total_data_bytes_ = 0;
        return true;
    }

    [[nodiscard]] bool IsOpen() const noexcept {
        return handle_ != INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] bool WriteSilenceFrames(uint64_t stereo_frames) {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        if (stereo_frames == 0) {
            return true;
        }
        if (!FlushBuffer()) {
            return false;
        }

        const uint64_t silence_bytes =
            stereo_frames * static_cast<uint64_t>(kAudioChannels) * sizeof(float);

        // Fast O(1) sparse zero-range pre-roll on NTFS/ReFS when backfilling from t = 00:00
        if (total_data_bytes_ == 0 && silence_bytes >= kWavWriteBufferBytes) {
            DWORD bytes_returned = 0;
            if (::DeviceIoControl(
                    handle_,
                    FSCTL_SET_SPARSE,
                    nullptr,
                    0,
                    nullptr,
                    0,
                    &bytes_returned,
                    nullptr) != FALSE) {
                LARGE_INTEGER target_pos{};
                target_pos.QuadPart =
                    static_cast<LONGLONG>(sizeof(RiffWaveFloatHeader) + silence_bytes);
                if (::SetFilePointerEx(handle_, target_pos, nullptr, FILE_BEGIN) != FALSE &&
                    ::SetEndOfFile(handle_) != FALSE) {
                    total_data_bytes_ += silence_bytes;
                    return true;
                }
                LARGE_INTEGER header_end{};
                header_end.QuadPart = static_cast<LONGLONG>(sizeof(RiffWaveFloatHeader));
                (void)::SetFilePointerEx(handle_, header_end, nullptr, FILE_BEGIN);
            }
        }

        static constexpr std::array<uint8_t, kWavWriteBufferBytes> kZeroChunk{};
        uint64_t remaining = silence_bytes;
        while (remaining > 0) {
            const size_t step = static_cast<size_t>(
                (std::min<uint64_t>)(remaining, kZeroChunk.size()));
            if (!WriteRawAll(kZeroChunk.data(), step)) {
                return false;
            }
            total_data_bytes_ += step;
            remaining -= step;
        }
        return true;
    }

    [[nodiscard]] bool WriteInterleavedFloat(std::span<const float> samples) {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        if (samples.empty()) {
            return true;
        }

        const auto* raw_bytes = reinterpret_cast<const uint8_t*>(samples.data());
        size_t remaining = samples.size_bytes();

        while (remaining > 0) {
            const size_t space = kWavWriteBufferBytes - buffer_.size();
            if (remaining >= kWavWriteBufferBytes && buffer_.empty()) {
                if (!WriteRawAll(raw_bytes, remaining)) {
                    return false;
                }
                total_data_bytes_ += remaining;
                break;
            }

            const size_t chunk = (std::min)(remaining, space);
            buffer_.insert(buffer_.end(), raw_bytes, raw_bytes + chunk);
            raw_bytes += chunk;
            remaining -= chunk;
            total_data_bytes_ += chunk;

            if (buffer_.size() >= kWavWriteBufferBytes) {
                if (!FlushBuffer()) {
                    return false;
                }
            }
        }
        return true;
    }

    void Finalize(bool force_discard = false) noexcept {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return;
        }

        if (!force_discard && total_data_bytes_ > 0) {
            (void)FlushBuffer();

            const uint32_t data_size_u32 = static_cast<uint32_t>(
                (std::min<uint64_t>)(total_data_bytes_, 0xFFFFFFFFULL));
            const uint32_t riff_size_u32 = static_cast<uint32_t>(
                (std::min<uint64_t>)(36ULL + total_data_bytes_, 0xFFFFFFFFULL));

            LARGE_INTEGER pos{};
            pos.QuadPart = 4;
            if (::SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN) != FALSE) {
                DWORD written = 0;
                (void)::WriteFile(handle_, &riff_size_u32, sizeof(riff_size_u32), &written, nullptr);
            }

            pos.QuadPart = 40;
            if (::SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN) != FALSE) {
                DWORD written = 0;
                (void)::WriteFile(handle_, &data_size_u32, sizeof(data_size_u32), &written, nullptr);
            }
        }

        const bool should_remove = force_discard || total_data_bytes_ == 0;
        ::CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
        buffer_.clear();
        buffer_.shrink_to_fit();

        if (should_remove && !path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

private:
    [[nodiscard]] bool FlushBuffer() noexcept {
        if (buffer_.empty()) {
            return true;
        }
        const bool ok = WriteRawAll(buffer_.data(), buffer_.size());
        buffer_.clear();
        return ok;
    }

    [[nodiscard]] bool WriteRawAll(const uint8_t* ptr, size_t byte_count) noexcept {
        while (byte_count > 0) {
            const DWORD chunk = static_cast<DWORD>(
                (std::min<size_t>)(byte_count, 0x40000000u));
            DWORD written = 0;
            if (::WriteFile(handle_, ptr, chunk, &written, nullptr) == FALSE || written == 0) {
                return false;
            }
            ptr += written;
            byte_count -= written;
        }
        return true;
    }

    HANDLE handle_{INVALID_HANDLE_VALUE};
    std::filesystem::path path_;
    std::vector<uint8_t> buffer_;
    uint64_t total_data_bytes_{0};
};

} // namespace

// ============================================================================
// CaptureClock
// ============================================================================

CaptureClock::CaptureClock() noexcept {
    LARGE_INTEGER freq{};
    if (::QueryPerformanceFrequency(&freq) != FALSE && freq.QuadPart > 0) {
        qpc_freq_ = freq.QuadPart;
    }
}

void CaptureClock::Start() noexcept {
    std::scoped_lock lock(mutex_);
    start_qpc_ = QueryQpcNow();
    pause_begin_qpc_ = 0;
    accumulated_paused_qpc_ = 0;
    paused_ = false;
    started_ = true;
}

void CaptureClock::SetPaused(bool paused) noexcept {
    std::scoped_lock lock(mutex_);
    if (!started_ || paused_ == paused) {
        return;
    }
    const int64_t now = QueryQpcNow();
    if (paused) {
        pause_begin_qpc_ = now;
        paused_ = true;
    } else {
        if (now > pause_begin_qpc_) {
            accumulated_paused_qpc_ += (now - pause_begin_qpc_);
        }
        pause_begin_qpc_ = 0;
        paused_ = false;
    }
}

bool CaptureClock::IsStarted() const noexcept {
    std::scoped_lock lock(mutex_);
    return started_;
}

bool CaptureClock::IsPaused() const noexcept {
    std::scoped_lock lock(mutex_);
    return paused_;
}

int64_t CaptureClock::GetActiveQpcTicks() const noexcept {
    std::scoped_lock lock(mutex_);
    if (!started_) {
        return 0;
    }
    const int64_t ref_now = paused_ ? pause_begin_qpc_ : QueryQpcNow();
    const int64_t raw_elapsed = ref_now - start_qpc_ - accumulated_paused_qpc_;
    return raw_elapsed > 0 ? raw_elapsed : 0;
}

int64_t CaptureClock::GetActiveTimeHns() const noexcept {
    return TicksToHns(GetActiveQpcTicks(), qpc_freq_);
}

uint64_t CaptureClock::GetActiveMilliseconds() const noexcept {
    const int64_t ticks = GetActiveQpcTicks();
    if (ticks <= 0 || qpc_freq_ <= 0) {
        return 0;
    }
    const uint64_t u_ticks = static_cast<uint64_t>(ticks);
    const uint64_t u_freq = static_cast<uint64_t>(qpc_freq_);
    return (u_ticks / u_freq) * 1000ULL + ((u_ticks % u_freq) * 1000ULL) / u_freq;
}

int64_t CaptureClock::TicksToHns(int64_t ticks, int64_t freq) noexcept {
    if (ticks <= 0 || freq <= 0) {
        return 0;
    }
    const int64_t whole_sec = ticks / freq;
    const int64_t rem_ticks = ticks % freq;
    return whole_sec * 10'000'000LL + (rem_ticks * 10'000'000LL) / freq;
}

int64_t CaptureClock::AudioFramesToHns(uint64_t frames, uint32_t sample_rate) noexcept {
    if (sample_rate == 0) {
        return 0;
    }
    const uint64_t whole_sec = frames / sample_rate;
    const uint64_t rem_frames = frames % sample_rate;
    return static_cast<int64_t>(
        whole_sec * 10'000'000ULL + (rem_frames * 10'000'000ULL) / sample_rate);
}

// ============================================================================
// MediaOutputMuxer
// ============================================================================

struct MediaOutputMuxer::Impl {
    std::mutex mutex_;
    std::mutex sub_track_mutex_;
    bool initialized_{false};
    bool is_audio_only_{false};
    bool has_audio_stream_{false};
    bool mf_started_{false};

    uint32_t video_width_{0};
    uint32_t video_height_{0};
    DWORD video_stream_index_{0};
    DWORD audio_stream_index_{0};
    uint64_t video_samples_written_{0};
    uint64_t audio_samples_written_{0};
    uint64_t total_audio_frames_written_{0};

    std::filesystem::path session_dir_;
    std::filesystem::path primary_path_;
    std::wstring base_stem_;
    std::unordered_set<std::wstring> used_paths_lower_;
    ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    UINT dxgi_reset_token_{0};
    ComPtr<IMFSinkWriter> sink_writer_;
    std::vector<ComPtr<IMFMediaBuffer>> nv12_buffer_pool_;
    LosslessFloatWavWriter main_wav_writer_;
    std::vector<LosslessFloatWavWriter> sub_track_writers_;
    std::vector<int16_t> pcm16_scratch_;

    void OpenDynamicSubTrackLocked(std::wstring_view raw_label) {
        std::wstring clean_label = SanitizeFileComponent(raw_label);
        if (clean_label.empty()) {
            clean_label = TrZhEn(L"音轨", L"Audio Track");
        }

        std::error_code ec;
        std::filesystem::path sub_path;
        for (uint32_t suffix = 1;; ++suffix) {
            std::wstring filename = base_stem_ + L"_" + clean_label;
            if (suffix > 1) {
                filename += L"_" + std::to_wstring(suffix);
            }
            filename += L".wav";

            sub_path = session_dir_ / filename;
            const std::wstring key = ToLowerWide(sub_path.wstring());
            if (!used_paths_lower_.contains(key) && !std::filesystem::exists(sub_path, ec)) {
                used_paths_lower_.insert(key);
                break;
            }
        }

        LosslessFloatWavWriter sub_writer;
        if (sub_writer.Open(sub_path)) {
            if (total_audio_frames_written_ > 0 &&
                !sub_writer.WriteSilenceFrames(total_audio_frames_written_)) {
                sub_writer.Finalize(true);
            }
        }
        sub_track_writers_.push_back(std::move(sub_writer));
    }

    [[nodiscard]] ComPtr<IMFMediaBuffer> AcquireReusableNv12BufferLocked(
        DWORD required_bytes) noexcept {
        for (auto& slot : nv12_buffer_pool_) {
            IMFMediaBuffer* buf = slot.Get();
            if (buf == nullptr) {
                continue;
            }
            DWORD max_len = 0;
            if (SUCCEEDED(buf->GetMaxLength(&max_len)) && max_len >= required_bytes) {
                buf->AddRef();
                const ULONG rc = buf->Release();
                if (rc == 1u) {
                    return slot;
                }
            }
        }

        ComPtr<IMFMediaBuffer> created;
        if (FAILED(::MFCreateAlignedMemoryBuffer(
                required_bytes, MF_16_BYTE_ALIGNMENT, &created)) ||
            created == nullptr) {
            if (FAILED(::MFCreateMemoryBuffer(required_bytes, &created)) ||
                created == nullptr) {
                return nullptr;
            }
        }

        if (nv12_buffer_pool_.size() < kMaxNv12BufferPoolSize) {
            try {
                nv12_buffer_pool_.push_back(created);
            } catch (...) {
            }
        }
        return created;
    }

    [[nodiscard]] bool TryConfigureSinkWriter(
        IMFDXGIDeviceManager* dxgi_mgr,
        const GUID& video_out_subtype) noexcept {
        sink_writer_.Reset();
        if (!primary_path_.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(primary_path_, rm_ec);
        }

        auto fail_cleanup = [this]() noexcept -> bool {
            sink_writer_.Reset();
            if (!primary_path_.empty()) {
                std::error_code rm_ec;
                std::filesystem::remove(primary_path_, rm_ec);
            }
            return false;
        };

        ComPtr<IMFAttributes> attrs;
        if (FAILED(::MFCreateAttributes(&attrs, dxgi_mgr != nullptr ? 3u : 2u)) || attrs == nullptr) {
            return false;
        }
        (void)attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        (void)attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        if (dxgi_mgr != nullptr) {
            (void)attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgi_mgr);
        }

        if (FAILED(::MFCreateSinkWriterFromURL(
                primary_path_.c_str(),
                nullptr,
                attrs.Get(),
                &sink_writer_)) ||
            sink_writer_ == nullptr) {
            return fail_cleanup();
        }

        // Configure H.264 / HEVC output video stream
        ComPtr<IMFMediaType> video_out;
        if (FAILED(::MFCreateMediaType(&video_out)) || video_out == nullptr) {
            return fail_cleanup();
        }

        const uint64_t raw_bitrate =
            (static_cast<uint64_t>(video_width_) *
             static_cast<uint64_t>(video_height_) *
             static_cast<uint64_t>(kVideoFps)) /
            8ULL;
        const uint32_t target_bitrate = static_cast<uint32_t>(
            std::clamp<uint64_t>(raw_bitrate, 4'000'000ULL, 40'000'000ULL));

        (void)video_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)video_out->SetGUID(MF_MT_SUBTYPE, video_out_subtype);
        (void)video_out->SetUINT32(MF_MT_AVG_BITRATE, target_bitrate);
        (void)video_out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        (void)::MFSetAttributeSize(video_out.Get(), MF_MT_FRAME_SIZE, video_width_, video_height_);
        (void)::MFSetAttributeRatio(video_out.Get(), MF_MT_FRAME_RATE, kVideoFps, 1);
        (void)::MFSetAttributeRatio(video_out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (FAILED(sink_writer_->AddStream(video_out.Get(), &video_stream_index_))) {
            return fail_cleanup();
        }

        // Configure strictly top-down NV12 input video stream (universally top-down across all
        // hardware & software MFTs and natively supported at 2560x1440 / 4K).
        ComPtr<IMFMediaType> video_in;
        if (FAILED(::MFCreateMediaType(&video_in)) || video_in == nullptr) {
            return fail_cleanup();
        }
        (void)video_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)video_in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        (void)video_in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        (void)video_in->SetUINT32(MF_MT_DEFAULT_STRIDE, video_width_);
        (void)::MFSetAttributeSize(video_in.Get(), MF_MT_FRAME_SIZE, video_width_, video_height_);
        (void)::MFSetAttributeRatio(video_in.Get(), MF_MT_FRAME_RATE, kVideoFps, 1);
        (void)::MFSetAttributeRatio(video_in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (FAILED(sink_writer_->SetInputMediaType(video_stream_index_, video_in.Get(), nullptr))) {
            return fail_cleanup();
        }

        // Configure optional AAC audio stream
        if (has_audio_stream_) {
            ComPtr<IMFMediaType> audio_out;
            if (FAILED(::MFCreateMediaType(&audio_out)) || audio_out == nullptr) {
                return fail_cleanup();
            }
            (void)audio_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            (void)audio_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            (void)audio_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
            (void)audio_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
            (void)audio_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kAacPcmBitsPerSample);
            (void)audio_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAacAvgBytesPerSecond);

            if (FAILED(sink_writer_->AddStream(audio_out.Get(), &audio_stream_index_))) {
                return fail_cleanup();
            }

            ComPtr<IMFMediaType> audio_in;
            if (FAILED(::MFCreateMediaType(&audio_in)) || audio_in == nullptr) {
                return fail_cleanup();
            }
            const uint32_t block_align = kAudioChannels * (kAacPcmBitsPerSample / 8u);
            (void)audio_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            (void)audio_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            (void)audio_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
            (void)audio_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
            (void)audio_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kAacPcmBitsPerSample);
            (void)audio_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
            (void)audio_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioSampleRate * block_align);
            (void)audio_in->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);

            if (FAILED(sink_writer_->SetInputMediaType(audio_stream_index_, audio_in.Get(), nullptr))) {
                return fail_cleanup();
            }
        }

        if (FAILED(sink_writer_->BeginWriting())) {
            return fail_cleanup();
        }
        return true;
    }
};

MediaOutputMuxer::MediaOutputMuxer() : impl_(std::make_unique<Impl>()) {}

MediaOutputMuxer::~MediaOutputMuxer() noexcept {
    Finalize();
}

bool MediaOutputMuxer::Initialize(const MediaMuxerConfig& config) {
    Finalize();

    std::scoped_lock lock(impl_->mutex_, impl_->sub_track_mutex_);

    const std::filesystem::path save_root = ResolveScreenRecordingsSaveDir();
    if (save_root.empty()) {
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(save_root, ec);

    // Always create a dedicated timestamped folder named identically to the recording stem:
    // <Videos>\屏幕录制\屏幕录制_YYYYMMDD_HHMMSS\屏幕录制_YYYYMMDD_HHMMSS.mp4 (or .wav)
    const std::filesystem::path probe_path = BuildUniqueTimestampedFilePath(
        save_root,
        TrZhEn(L"屏幕录制", L"Screen Recording"),
        L"");
    if (probe_path.empty()) {
        return false;
    }

    impl_->base_stem_ = probe_path.filename().wstring();
    while (!impl_->base_stem_.empty() && impl_->base_stem_.back() == L'.') {
        impl_->base_stem_.pop_back();
    }
    if (impl_->base_stem_.empty()) {
        return false;
    }

    impl_->session_dir_ = save_root / impl_->base_stem_;
    ec.clear();
    std::filesystem::create_directories(impl_->session_dir_, ec);
    if (ec || !std::filesystem::is_directory(impl_->session_dir_, ec)) {
        impl_->session_dir_.clear();
        impl_->base_stem_.clear();
        return false;
    }

    impl_->is_audio_only_ = config.is_audio_only;
    impl_->primary_path_ =
        impl_->session_dir_ /
        (impl_->base_stem_ + (config.is_audio_only ? L".wav" : L".mp4"));

    auto fail_init = [&]() noexcept -> bool {
        impl_->main_wav_writer_.Finalize(true);
        if (impl_->sink_writer_ != nullptr) {
            impl_->sink_writer_.Reset();
        }
        if (!impl_->primary_path_.empty()) {
            std::filesystem::remove(impl_->primary_path_, ec);
            impl_->primary_path_.clear();
        }
        if (!impl_->session_dir_.empty()) {
            std::filesystem::remove(impl_->session_dir_, ec);
            impl_->session_dir_.clear();
        }
        impl_->base_stem_.clear();
        impl_->dxgi_manager_.Reset();
        impl_->dxgi_reset_token_ = 0;
        if (impl_->mf_started_) {
            (void)::MFShutdown();
            impl_->mf_started_ = false;
        }
        return false;
    };

    if (config.is_audio_only) {
        if (!config.has_audio) {
            return fail_init();
        }
        if (!impl_->main_wav_writer_.Open(impl_->primary_path_)) {
            return fail_init();
        }
    } else {
        if (config.video_width < 16 || config.video_height < 16) {
            return fail_init();
        }
        impl_->video_width_ = config.video_width & ~1u;
        impl_->video_height_ = config.video_height & ~1u;
        impl_->has_audio_stream_ = config.has_audio;

        if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            return fail_init();
        }
        impl_->mf_started_ = true;

        bool sink_ready = false;

        if (config.d3d_device != nullptr) {
            ComPtr<ID3D10Multithread> multithread;
            if (SUCCEEDED(config.d3d_device->QueryInterface(IID_PPV_ARGS(&multithread))) &&
                multithread != nullptr) {
                (void)multithread->SetMultithreadProtected(TRUE);
            }

            UINT reset_token = 0;
            ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
            if (SUCCEEDED(::MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) &&
                dxgi_mgr != nullptr &&
                SUCCEEDED(dxgi_mgr->ResetDevice(config.d3d_device, reset_token))) {
                impl_->dxgi_manager_ = std::move(dxgi_mgr);
                impl_->dxgi_reset_token_ = reset_token;

                sink_ready = impl_->TryConfigureSinkWriter(
                    impl_->dxgi_manager_.Get(), MFVideoFormat_H264);
                if (!sink_ready) {
                    sink_ready = impl_->TryConfigureSinkWriter(
                        impl_->dxgi_manager_.Get(), MFVideoFormat_HEVC);
                }
                if (!sink_ready) {
                    impl_->dxgi_manager_.Reset();
                    impl_->dxgi_reset_token_ = 0;
                }
            }
        }

        if (!sink_ready) {
            sink_ready = impl_->TryConfigureSinkWriter(nullptr, MFVideoFormat_H264);
        }
        if (!sink_ready) {
            sink_ready = impl_->TryConfigureSinkWriter(nullptr, MFVideoFormat_HEVC);
        }

        if (!sink_ready) {
            return fail_init();
        }
    }

    impl_->sub_track_writers_.clear();
    impl_->used_paths_lower_.clear();
    impl_->used_paths_lower_.insert(ToLowerWide(impl_->primary_path_.wstring()));
    impl_->video_samples_written_ = 0;
    impl_->audio_samples_written_ = 0;
    impl_->total_audio_frames_written_ = 0;
    impl_->initialized_ = true;
    return true;
}

bool MediaOutputMuxer::WriteVideoFrame(
    const uint8_t* bgra_top_down,
    uint32_t src_stride,
    int64_t timestamp_hns,
    int64_t duration_hns) {
    if (bgra_top_down == nullptr) {
        return false;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    DWORD total_nv12_bytes = 0;
    uint32_t y_plane_bytes = 0;
    ComPtr<IMFMediaBuffer> media_buffer;
    {
        std::scoped_lock lock(impl_->mutex_);
        if (!impl_->initialized_ || impl_->is_audio_only_ || impl_->sink_writer_ == nullptr) {
            return false;
        }
        width = impl_->video_width_;
        height = impl_->video_height_;
        const uint32_t min_src_stride = width * 4u;
        if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u ||
            src_stride < min_src_stride) {
            return false;
        }
        y_plane_bytes = width * height;
        const uint32_t uv_plane_bytes = width * (height / 2u);
        total_nv12_bytes = static_cast<DWORD>(y_plane_bytes + uv_plane_bytes);
        media_buffer = impl_->AcquireReusableNv12BufferLocked(total_nv12_bytes);
    }
    if (media_buffer == nullptr) {
        return false;
    }

    BYTE* dst_ptr = nullptr;
    if (FAILED(media_buffer->Lock(&dst_ptr, nullptr, nullptr)) || dst_ptr == nullptr) {
        return false;
    }

    // Convert top-down BGRA into strictly top-down BT.709 limited-range NV12 (16..235 Y, 16..240 UV)
    uint8_t* y_plane = dst_ptr;
    uint8_t* uv_plane = dst_ptr + y_plane_bytes;

    for (uint32_t y = 0; y < height; y += 2u) {
        const uint8_t* src_row0 =
            bgra_top_down + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        const uint8_t* src_row1 = src_row0 + static_cast<size_t>(src_stride);

        uint8_t* dst_y0 = y_plane + static_cast<size_t>(y) * static_cast<size_t>(width);
        uint8_t* dst_y1 = dst_y0 + static_cast<size_t>(width);
        uint8_t* dst_uv = uv_plane + static_cast<size_t>(y / 2u) * static_cast<size_t>(width);

        for (uint32_t x = 0; x < width; x += 2u) {
            const size_t px0 = static_cast<size_t>(x) * 4u;
            const size_t px1 = px0 + 4u;

            const int32_t b00 = src_row0[px0 + 0u];
            const int32_t g00 = src_row0[px0 + 1u];
            const int32_t r00 = src_row0[px0 + 2u];

            const int32_t b01 = src_row0[px1 + 0u];
            const int32_t g01 = src_row0[px1 + 1u];
            const int32_t r01 = src_row0[px1 + 2u];

            const int32_t b10 = src_row1[px0 + 0u];
            const int32_t g10 = src_row1[px0 + 1u];
            const int32_t r10 = src_row1[px0 + 2u];

            const int32_t b11 = src_row1[px1 + 0u];
            const int32_t g11 = src_row1[px1 + 1u];
            const int32_t r11 = src_row1[px1 + 2u];

            dst_y0[x + 0u] =
                static_cast<uint8_t>(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            dst_y0[x + 1u] =
                static_cast<uint8_t>(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            dst_y1[x + 0u] =
                static_cast<uint8_t>(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
            dst_y1[x + 1u] =
                static_cast<uint8_t>(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);

            const int32_t avg_r = (r00 + r01 + r10 + r11 + 2) >> 2;
            const int32_t avg_g = (g00 + g01 + g10 + g11 + 2) >> 2;
            const int32_t avg_b = (b00 + b01 + b10 + b11 + 2) >> 2;

            const int32_t u_val = ((-26 * avg_r - 87 * avg_g + 112 * avg_b + 128) >> 8) + 128;
            const int32_t v_val = ((112 * avg_r - 102 * avg_g - 10 * avg_b + 128) >> 8) + 128;

            dst_uv[x + 0u] = static_cast<uint8_t>(std::clamp(u_val, 16, 240));
            dst_uv[x + 1u] = static_cast<uint8_t>(std::clamp(v_val, 16, 240));
        }
    }

    (void)media_buffer->Unlock();
    (void)media_buffer->SetCurrentLength(total_nv12_bytes);

    ComPtr<IMFSample> sample;
    if (FAILED(::MFCreateSample(&sample)) || sample == nullptr) {
        return false;
    }
    (void)sample->AddBuffer(media_buffer.Get());
    (void)sample->SetSampleTime(timestamp_hns >= 0 ? timestamp_hns : 0);
    (void)sample->SetSampleDuration(duration_hns > 0 ? duration_hns : 166'667LL);

    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->initialized_ || impl_->is_audio_only_ || impl_->sink_writer_ == nullptr) {
        return false;
    }

    if (FAILED(impl_->sink_writer_->WriteSample(impl_->video_stream_index_, sample.Get()))) {
        return false;
    }
    ++impl_->video_samples_written_;
    return true;
}

bool MediaOutputMuxer::WriteAudioChunk(
    std::span<const float> mixed_stereo,
    std::span<const UnmixedAudioTrackView> unmixed_tracks,
    int64_t timestamp_hns,
    int64_t duration_hns) {
    if (mixed_stereo.empty()) {
        return true;
    }

    const uint64_t chunk_frames = mixed_stereo.size() / kAudioChannels;

    // 1. Write dynamic unmixed sub-files outside sink_writer_ lock so 60fps video never stalls.
    //    Newly enabled mid-recording tracks automatically backfill leading silence from t = 00:00.
    //    If only <= 1 track was ever used across the whole session, Finalize() discards it cleanly.
    {
        std::scoped_lock sub_lock(impl_->sub_track_mutex_);
        if (!impl_->initialized_) {
            return false;
        }

        while (impl_->sub_track_writers_.size() < unmixed_tracks.size()) {
            const size_t next_idx = impl_->sub_track_writers_.size();
            impl_->OpenDynamicSubTrackLocked(unmixed_tracks[next_idx].label);
        }

        for (size_t i = 0; i < impl_->sub_track_writers_.size(); ++i) {
            auto& writer = impl_->sub_track_writers_[i];
            if (!writer.IsOpen()) {
                continue;
            }
            if (i < unmixed_tracks.size()) {
                (void)writer.WriteInterleavedFloat(unmixed_tracks[i].stereo_samples);
            } else if (chunk_frames > 0) {
                (void)writer.WriteSilenceFrames(chunk_frames);
            }
        }

        impl_->total_audio_frames_written_ += chunk_frames;
    }

    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->initialized_) {
        return false;
    }

    // 2. Pure audio mode: stream mixed float32 directly into primary WAV
    if (impl_->is_audio_only_) {
        const bool ok = impl_->main_wav_writer_.WriteInterleavedFloat(mixed_stereo);
        if (ok) {
            ++impl_->audio_samples_written_;
        }
        return ok;
    }

    // 3. Video mode: convert mixed float32 [-1.0, 1.0] to 16-bit PCM for AAC stream
    if (!impl_->has_audio_stream_ || impl_->sink_writer_ == nullptr) {
        return true;
    }

    const size_t sample_count = mixed_stereo.size();
    impl_->pcm16_scratch_.resize(sample_count);
    for (size_t i = 0; i < sample_count; ++i) {
        const float raw = mixed_stereo[i];
        const float clean = std::isfinite(raw) ? std::clamp(raw, -1.0f, 1.0f) : 0.0f;
        const int32_t scaled = static_cast<int32_t>(std::lround(clean * 32767.0f));
        impl_->pcm16_scratch_[i] = static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
    }

    const DWORD byte_len = static_cast<DWORD>(sample_count * sizeof(int16_t));
    ComPtr<IMFMediaBuffer> media_buffer;
    if (FAILED(::MFCreateMemoryBuffer(byte_len, &media_buffer)) || media_buffer == nullptr) {
        return false;
    }

    BYTE* dst_ptr = nullptr;
    if (FAILED(media_buffer->Lock(&dst_ptr, nullptr, nullptr)) || dst_ptr == nullptr) {
        return false;
    }
    std::memcpy(dst_ptr, impl_->pcm16_scratch_.data(), byte_len);
    (void)media_buffer->Unlock();
    (void)media_buffer->SetCurrentLength(byte_len);

    ComPtr<IMFSample> sample;
    if (FAILED(::MFCreateSample(&sample)) || sample == nullptr) {
        return false;
    }
    (void)sample->AddBuffer(media_buffer.Get());
    (void)sample->SetSampleTime(timestamp_hns >= 0 ? timestamp_hns : 0);
    (void)sample->SetSampleDuration(duration_hns > 0 ? duration_hns : 100'000LL);

    if (FAILED(impl_->sink_writer_->WriteSample(impl_->audio_stream_index_, sample.Get()))) {
        return false;
    }
    ++impl_->audio_samples_written_;
    return true;
}

void MediaOutputMuxer::Finalize() noexcept {
    if (!impl_) {
        return;
    }

    std::scoped_lock lock(impl_->mutex_, impl_->sub_track_mutex_);

    bool session_failed = false;

    if (impl_->sink_writer_ != nullptr) {
        bool valid_mp4 = false;
        if (impl_->video_samples_written_ > 0) {
            // If an audio stream was configured on the MP4 sink but recording stopped before the
            // first 10ms audio tick arrived, feed one silent AAC frame (1024 stereo samples) so
            // IMFSinkWriter::Finalize() does not fail with MF_E_SINK_NO_SAMPLES_PROCESSED.
            if (impl_->has_audio_stream_ && impl_->audio_samples_written_ == 0) {
                constexpr DWORD kSilentBytes = 1024u * 2u * sizeof(int16_t);
                ComPtr<IMFMediaBuffer> sil_buf;
                if (SUCCEEDED(::MFCreateMemoryBuffer(kSilentBytes, &sil_buf)) && sil_buf != nullptr) {
                    BYTE* ptr = nullptr;
                    if (SUCCEEDED(sil_buf->Lock(&ptr, nullptr, nullptr)) && ptr != nullptr) {
                        std::memset(ptr, 0, kSilentBytes);
                        (void)sil_buf->Unlock();
                        (void)sil_buf->SetCurrentLength(kSilentBytes);
                        ComPtr<IMFSample> sil_sample;
                        if (SUCCEEDED(::MFCreateSample(&sil_sample)) && sil_sample != nullptr) {
                            (void)sil_sample->AddBuffer(sil_buf.Get());
                            (void)sil_sample->SetSampleTime(0);
                            (void)sil_sample->SetSampleDuration(213'333LL);
                            if (SUCCEEDED(impl_->sink_writer_->WriteSample(
                                    impl_->audio_stream_index_, sil_sample.Get()))) {
                                ++impl_->audio_samples_written_;
                            }
                        }
                    }
                }
            }
            valid_mp4 = SUCCEEDED(impl_->sink_writer_->Finalize());
        } else {
            (void)impl_->sink_writer_->Flush(impl_->video_stream_index_);
            if (impl_->has_audio_stream_) {
                (void)impl_->sink_writer_->Flush(impl_->audio_stream_index_);
            }
            ComPtr<IMFMediaSink> media_sink;
            if (SUCCEEDED(impl_->sink_writer_->GetServiceForStream(
                    static_cast<DWORD>(MF_SINK_WRITER_MEDIASINK),
                    GUID_NULL,
                    IID_PPV_ARGS(&media_sink))) &&
                media_sink != nullptr) {
                (void)media_sink->Shutdown();
            }
        }
        impl_->sink_writer_.Reset();
        if (!valid_mp4) {
            session_failed = true;
            if (!impl_->primary_path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(impl_->primary_path_, ec);
            }
        }
    }
    impl_->nv12_buffer_pool_.clear();
    impl_->nv12_buffer_pool_.shrink_to_fit();
    impl_->dxgi_manager_.Reset();
    impl_->dxgi_reset_token_ = 0;

    impl_->main_wav_writer_.Finalize();
    if (impl_->is_audio_only_ && impl_->audio_samples_written_ == 0) {
        session_failed = true;
    }

    // Only keep separate lossless WAV sub-files when >= 2 distinct audio tracks were used.
    const bool discard_sub_tracks = session_failed || (impl_->sub_track_writers_.size() < 2);
    for (auto& sub_writer : impl_->sub_track_writers_) {
        sub_writer.Finalize(discard_sub_tracks);
    }
    impl_->sub_track_writers_.clear();
    impl_->sub_track_writers_.shrink_to_fit();
    impl_->used_paths_lower_.clear();
    impl_->pcm16_scratch_.clear();
    impl_->pcm16_scratch_.shrink_to_fit();

    if (session_failed && !impl_->session_dir_.empty()) {
        std::error_code ec;
        std::filesystem::remove(impl_->session_dir_, ec);
    }

    if (impl_->mf_started_) {
        (void)::MFShutdown();
        impl_->mf_started_ = false;
    }

    impl_->initialized_ = false;
}

const std::filesystem::path& MediaOutputMuxer::GetPrimaryOutputPath() const noexcept {
    return impl_->primary_path_;
}

} // namespace liteshell::plugins::screen_capture
