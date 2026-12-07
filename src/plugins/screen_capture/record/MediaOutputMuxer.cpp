#include "os/pch.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"

#include "common/I18n.h"
#include "common/Logger.h"
#include "os/services/GpuEncoderDiscovery.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <strmif.h>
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
constexpr size_t kMaxNv12GpuPoolSize = 8u;

[[nodiscard]] bool TryQueryDeviceAdapterDesc(
    ID3D11Device* device,
    DXGI_ADAPTER_DESC1& out_desc) noexcept {
    if (device == nullptr) {
        return false;
    }
    ComPtr<IDXGIDevice> dxgi_dev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || dxgi_dev == nullptr) {
        return false;
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(&adapter)) || adapter == nullptr) {
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter1;
    if (FAILED(adapter.As(&adapter1)) || adapter1 == nullptr) {
        return false;
    }
    return SUCCEEDED(adapter1->GetDesc1(&out_desc));
}

[[nodiscard]] bool SameLuid(const LUID& a, const LUID& b) noexcept {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

[[nodiscard]] bool CreateDedicatedEncodeD3DDevice(
    IDXGIAdapter1* adapter,
    ComPtr<ID3D11Device>& out_device,
    ComPtr<ID3D11DeviceContext>& out_context) noexcept {
    static constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_DRIVER_TYPE drv =
        (adapter != nullptr) ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;

    if (FAILED(::D3D11CreateDevice(
            adapter,
            drv,
            nullptr,
            flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &out_device,
            &fl,
            &out_context)) ||
        out_device == nullptr || out_context == nullptr) {
        return false;
    }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(out_device.As(&multithread)) && multithread != nullptr) {
        (void)multithread->SetMultithreadProtected(TRUE);
    }
    return true;
}

[[nodiscard]] const char* CodecGuidToName(const GUID& subtype) noexcept {
    if (subtype == MFVideoFormat_HEVC) {
        return "H.265";
    }
    if (subtype == MFVideoFormat_AV1) {
        return "AV1";
    }
    return "H.264";
}

[[nodiscard]] std::wstring GetMfAttrString(IMFAttributes* attrs, REFGUID key) {
    if (attrs == nullptr) {
        return {};
    }
    UINT32 len = 0;
    if (FAILED(attrs->GetStringLength(key, &len)) || len == 0) {
        return {};
    }
    std::wstring out(len + 1u, L'\0');
    if (FAILED(attrs->GetString(key, out.data(), len + 1u, &len))) {
        return {};
    }
    out.resize(len);
    return out;
}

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
    uint32_t video_fps_{kVideoFps};
    std::string video_quality_{"original"};
    DWORD video_stream_index_{0};
    DWORD audio_stream_index_{0};
    uint64_t video_samples_written_{0};
    uint64_t audio_samples_written_{0};
    uint64_t total_audio_frames_written_{0};

    std::filesystem::path session_dir_;
    std::filesystem::path primary_path_;
    std::wstring base_stem_;
    std::unordered_set<std::wstring> used_paths_lower_;
    ComPtr<ID3D11Device> encode_device_;
    ComPtr<ID3D11DeviceContext> encode_context_;
    bool owns_encode_device_{false};
    bool same_gpu_zero_copy_{false};
    bool use_gpu_video_processor_{false};
    bool active_hw_encoder_{false};
    std::string active_codec_name_{"H.264"};
    std::wstring active_gpu_name_;

    // Hardware BGRA -> NV12 D3D11 VideoProcessor & bounded NV12 texture pool
    ComPtr<ID3D11VideoDevice> video_device_;
    ComPtr<ID3D11VideoContext> video_context_;
    ComPtr<ID3D11VideoContext1> video_context1_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> video_processor_;
    ComPtr<ID3D11Texture2D> cached_input_tex_;
    ComPtr<ID3D11VideoProcessorInputView> cached_input_view_;
    ComPtr<ID3D11Texture2D> upload_bgra_tex_;
    ComPtr<ID3D11VideoProcessorInputView> upload_input_view_;

    struct GpuNv12Slot {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11VideoProcessorOutputView> out_view;
        ULONG idle_ref_count{0};
    };
    std::vector<GpuNv12Slot> nv12_gpu_pool_;

    ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
    UINT dxgi_reset_token_{0};
    ComPtr<IMFSinkWriter> sink_writer_;
    std::vector<ComPtr<IMFMediaBuffer>> nv12_buffer_pool_;
    LosslessFloatWavWriter main_wav_writer_;
    std::vector<LosslessFloatWavWriter> sub_track_writers_;
    std::vector<int16_t> pcm16_scratch_;

    void ReleaseGpuVideoResourcesLocked() noexcept {
        nv12_gpu_pool_.clear();
        nv12_gpu_pool_.shrink_to_fit();
        upload_input_view_.Reset();
        upload_bgra_tex_.Reset();
        cached_input_view_.Reset();
        cached_input_tex_.Reset();
        video_processor_.Reset();
        vp_enum_.Reset();
        video_context1_.Reset();
        video_context_.Reset();
        video_device_.Reset();
        use_gpu_video_processor_ = false;
        same_gpu_zero_copy_ = false;
    }

    void ReleaseEncodeDeviceLocked() noexcept {
        ReleaseGpuVideoResourcesLocked();
        dxgi_manager_.Reset();
        dxgi_reset_token_ = 0;

        if (owns_encode_device_) {
            if (encode_context_ != nullptr) {
                encode_context_->ClearState();
                encode_context_->Flush();
            }
            if (encode_device_ != nullptr) {
                ComPtr<IDXGIDevice3> dxgi_dev3;
                if (SUCCEEDED(encode_device_.As(&dxgi_dev3)) && dxgi_dev3 != nullptr) {
                    dxgi_dev3->Trim();
                }
            }
        }
        encode_context_.Reset();
        encode_device_.Reset();
        owns_encode_device_ = false;
    }

    [[nodiscard]] bool InitGpuVideoProcessorLocked() noexcept {
        ReleaseGpuVideoResourcesLocked();
        if (encode_device_ == nullptr || encode_context_ == nullptr ||
            video_width_ < 2u || video_height_ < 2u) {
            return false;
        }

        if (FAILED(encode_device_.As(&video_device_)) || video_device_ == nullptr ||
            FAILED(encode_context_.As(&video_context_)) || video_context_ == nullptr) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }
        (void)encode_context_.As(&video_context1_);

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputFrameRate = {video_fps_, 1u};
        cdesc.InputWidth = video_width_;
        cdesc.InputHeight = video_height_;
        cdesc.OutputFrameRate = {video_fps_, 1u};
        cdesc.OutputWidth = video_width_;
        cdesc.OutputHeight = video_height_;
        cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(video_device_->CreateVideoProcessorEnumerator(&cdesc, &vp_enum_)) ||
            vp_enum_ == nullptr) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }

        UINT bgra_support = 0;
        UINT nv12_support = 0;
        if (FAILED(vp_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &bgra_support)) ||
            (bgra_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0u ||
            FAILED(vp_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &nv12_support)) ||
            (nv12_support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0u) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }

        if (FAILED(video_device_->CreateVideoProcessor(vp_enum_.Get(), 0u, &video_processor_)) ||
            video_processor_ == nullptr) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }

        // Disable driver video post-processing (sharpening/denoise/contrast) to keep desktop text crisp.
        video_context_->VideoProcessorSetStreamAutoProcessingMode(video_processor_.Get(), 0u, FALSE);

        if (video_context1_ != nullptr) {
            video_context1_->VideoProcessorSetStreamColorSpace1(
                video_processor_.Get(), 0u, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            video_context1_->VideoProcessorSetOutputColorSpace1(
                video_processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
            in_cs.Usage = 0; // Playback
            in_cs.RGB_Range = 0; // Full 0-255
            in_cs.YCbCr_Matrix = 1; // BT.709
            in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            video_context_->VideoProcessorSetStreamColorSpace(video_processor_.Get(), 0u, &in_cs);

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
            out_cs.Usage = 0;
            out_cs.RGB_Range = 1; // Studio 16-235
            out_cs.YCbCr_Matrix = 1; // BT.709
            out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            video_context_->VideoProcessorSetOutputColorSpace(video_processor_.Get(), &out_cs);
        }

        // Verify NV12 output view creation works on this device before committing to GPU path.
        D3D11_TEXTURE2D_DESC nv12_desc{};
        nv12_desc.Width = video_width_;
        nv12_desc.Height = video_height_;
        nv12_desc.MipLevels = 1u;
        nv12_desc.ArraySize = 1u;
        nv12_desc.Format = DXGI_FORMAT_NV12;
        nv12_desc.SampleDesc.Count = 1u;
        nv12_desc.Usage = D3D11_USAGE_DEFAULT;
        nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        GpuNv12Slot first_slot{};
        if (FAILED(encode_device_->CreateTexture2D(&nv12_desc, nullptr, &first_slot.tex)) ||
            first_slot.tex == nullptr) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(video_device_->CreateVideoProcessorOutputView(
                first_slot.tex.Get(), vp_enum_.Get(), &ovd, &first_slot.out_view)) ||
            first_slot.out_view == nullptr) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }
        first_slot.tex->AddRef();
        first_slot.idle_ref_count = first_slot.tex->Release();
        try {
            nv12_gpu_pool_.push_back(std::move(first_slot));
        } catch (...) {
            ReleaseGpuVideoResourcesLocked();
            return false;
        }

        use_gpu_video_processor_ = true;
        return true;
    }

    [[nodiscard]] bool AcquireNv12GpuTargetLocked(
        ComPtr<ID3D11Texture2D>& out_tex,
        ComPtr<ID3D11VideoProcessorOutputView>& out_view) noexcept {
        for (auto& slot : nv12_gpu_pool_) {
            if (slot.tex == nullptr || slot.out_view == nullptr) {
                continue;
            }
            slot.tex->AddRef();
            const ULONG refs = slot.tex->Release();
            if (refs <= slot.idle_ref_count) {
                out_tex = slot.tex;
                out_view = slot.out_view;
                return true;
            }
        }

        if (encode_device_ == nullptr || video_device_ == nullptr || vp_enum_ == nullptr) {
            return false;
        }

        D3D11_TEXTURE2D_DESC nv12_desc{};
        nv12_desc.Width = video_width_;
        nv12_desc.Height = video_height_;
        nv12_desc.MipLevels = 1u;
        nv12_desc.ArraySize = 1u;
        nv12_desc.Format = DXGI_FORMAT_NV12;
        nv12_desc.SampleDesc.Count = 1u;
        nv12_desc.Usage = D3D11_USAGE_DEFAULT;
        nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

        GpuNv12Slot created{};
        if (FAILED(encode_device_->CreateTexture2D(&nv12_desc, nullptr, &created.tex)) ||
            created.tex == nullptr) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(video_device_->CreateVideoProcessorOutputView(
                created.tex.Get(), vp_enum_.Get(), &ovd, &created.out_view)) ||
            created.out_view == nullptr) {
            return false;
        }
        created.tex->AddRef();
        created.idle_ref_count = created.tex->Release();

        out_tex = created.tex;
        out_view = created.out_view;
        if (nv12_gpu_pool_.size() < kMaxNv12GpuPoolSize) {
            try {
                nv12_gpu_pool_.push_back(std::move(created));
            } catch (...) {
            }
        }
        return true;
    }

    [[nodiscard]] bool ConvertAndWriteGpuTextureLocked(
        ID3D11Texture2D* bgra_tex,
        ID3D11VideoProcessorInputView* input_view,
        int64_t timestamp_hns,
        int64_t duration_hns) noexcept {
        if (bgra_tex == nullptr || input_view == nullptr || !use_gpu_video_processor_ ||
            video_context_ == nullptr || video_processor_ == nullptr || sink_writer_ == nullptr) {
            return false;
        }

        ComPtr<ID3D11Texture2D> nv12_tex;
        ComPtr<ID3D11VideoProcessorOutputView> nv12_out_view;
        if (!AcquireNv12GpuTargetLocked(nv12_tex, nv12_out_view)) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input_view;
        if (FAILED(video_context_->VideoProcessorBlt(
                video_processor_.Get(), nv12_out_view.Get(), 0u, 1u, &stream))) {
            return false;
        }
        encode_context_->Flush();

        ComPtr<IMFMediaBuffer> media_buffer;
        if (FAILED(::MFCreateDXGISurfaceBuffer(
                __uuidof(ID3D11Texture2D), nv12_tex.Get(), 0u, FALSE, &media_buffer)) ||
            media_buffer == nullptr) {
            return false;
        }

        ComPtr<IMF2DBuffer> buf2d;
        DWORD contig_len = 0;
        if (SUCCEEDED(media_buffer.As(&buf2d)) && buf2d != nullptr &&
            SUCCEEDED(buf2d->GetContiguousLength(&contig_len)) && contig_len > 0) {
            (void)media_buffer->SetCurrentLength(contig_len);
        } else {
            const DWORD fallback_len = static_cast<DWORD>(
                static_cast<size_t>(video_width_) * static_cast<size_t>(video_height_) * 3u / 2u);
            (void)media_buffer->SetCurrentLength(fallback_len);
        }

        ComPtr<IMFSample> sample;
        if (FAILED(::MFCreateSample(&sample)) || sample == nullptr) {
            return false;
        }
        (void)sample->AddBuffer(media_buffer.Get());
        (void)sample->SetSampleTime(timestamp_hns >= 0 ? timestamp_hns : 0);
        const int64_t default_dur_hns =
            10'000'000LL / static_cast<int64_t>((std::max)(video_fps_, 1u));
        (void)sample->SetSampleDuration(duration_hns > 0 ? duration_hns : default_dur_hns);

        if (FAILED(sink_writer_->WriteSample(video_stream_index_, sample.Get()))) {
            return false;
        }
        ++video_samples_written_;
        return true;
    }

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
        const GUID& video_out_subtype,
        bool enable_hardware,
        bool require_hardware_mft,
        bool dxgi_surface_input,
        bool& out_is_hw_mft,
        std::wstring& out_mft_info) noexcept {
        out_is_hw_mft = false;
        out_mft_info.clear();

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
        (void)attrs->SetUINT32(
            MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enable_hardware ? TRUE : FALSE);
        (void)attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        if (enable_hardware && dxgi_mgr != nullptr) {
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

        // Configure H.264 / HEVC / AV1 output video stream
        ComPtr<IMFMediaType> video_out;
        if (FAILED(::MFCreateMediaType(&video_out)) || video_out == nullptr) {
            return fail_cleanup();
        }

        const bool high_fps = (video_fps_ > 60u);
        uint64_t divisor = 6ULL;
        uint64_t min_bitrate = 8'000'000ULL;
        uint64_t max_bitrate = high_fps ? 80'000'000ULL : 60'000'000ULL;
        if (video_quality_ == "standard") {
            divisor = 16ULL;
            min_bitrate = 2'000'000ULL;
            max_bitrate = high_fps ? 24'000'000ULL : 16'000'000ULL;
        } else if (video_quality_ == "high") {
            divisor = 10ULL;
            min_bitrate = 4'000'000ULL;
            max_bitrate = high_fps ? 40'000'000ULL : 28'000'000ULL;
        }
        uint64_t raw_bitrate =
            (static_cast<uint64_t>(video_width_) *
             static_cast<uint64_t>(video_height_) *
             static_cast<uint64_t>(video_fps_)) /
            divisor;
        // Scale bitrate by codec compression efficiency so H.265 / AV1 deliver smaller files at similar quality.
        if (video_out_subtype == MFVideoFormat_AV1) {
            raw_bitrate = (raw_bitrate * 65ULL) / 100ULL;
        } else if (video_out_subtype == MFVideoFormat_HEVC) {
            raw_bitrate = (raw_bitrate * 75ULL) / 100ULL;
        }
        const uint32_t target_bitrate = static_cast<uint32_t>(
            std::clamp<uint64_t>(raw_bitrate, min_bitrate, max_bitrate));

        (void)video_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)video_out->SetGUID(MF_MT_SUBTYPE, video_out_subtype);
        (void)video_out->SetUINT32(MF_MT_AVG_BITRATE, target_bitrate);
        (void)video_out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (video_out_subtype == MFVideoFormat_H264) {
            (void)video_out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        }
        (void)video_out->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        (void)video_out->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        (void)video_out->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        (void)video_out->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        (void)::MFSetAttributeSize(video_out.Get(), MF_MT_FRAME_SIZE, video_width_, video_height_);
        (void)::MFSetAttributeRatio(video_out.Get(), MF_MT_FRAME_RATE, video_fps_, 1);
        (void)::MFSetAttributeRatio(video_out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (FAILED(sink_writer_->AddStream(video_out.Get(), &video_stream_index_))) {
            return fail_cleanup();
        }

        // Configure strictly top-down NV12 input video stream (BT.709 limited range).
        auto build_nv12_input = [&](bool include_color_tags) -> ComPtr<IMFMediaType> {
            ComPtr<IMFMediaType> mt;
            if (FAILED(::MFCreateMediaType(&mt)) || mt == nullptr) {
                return nullptr;
            }
            (void)mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            (void)mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (include_color_tags) {
                (void)mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                (void)mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                (void)mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                (void)mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            }
            if (!dxgi_surface_input) {
                (void)mt->SetUINT32(MF_MT_DEFAULT_STRIDE, video_width_);
            }
            (void)::MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, video_width_, video_height_);
            (void)::MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, video_fps_, 1);
            (void)::MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            return mt;
        };

        ComPtr<IMFMediaType> video_in = build_nv12_input(true);
        if (video_in == nullptr) {
            return fail_cleanup();
        }
        if (FAILED(sink_writer_->SetInputMediaType(video_stream_index_, video_in.Get(), nullptr))) {
            // Some vendor/ARM64 MFTs reject optional color metadata on input media types.
            video_in = build_nv12_input(false);
            if (video_in == nullptr ||
                FAILED(sink_writer_->SetInputMediaType(video_stream_index_, video_in.Get(), nullptr))) {
                return fail_cleanup();
            }
        }

        // Verify whether the instantiated video encoder MFT is genuinely hardware-accelerated.
        ComPtr<IMFSinkWriterEx> writer_ex;
        if (SUCCEEDED(sink_writer_.As(&writer_ex)) && writer_ex != nullptr) {
            for (DWORD t_idx = 0u; t_idx < 8u; ++t_idx) {
                GUID cat{};
                ComPtr<IMFTransform> mft;
                if (FAILED(writer_ex->GetTransformForStream(
                        video_stream_index_, t_idx, &cat, &mft)) ||
                    mft == nullptr) {
                    break;
                }
                if (cat != MFT_CATEGORY_VIDEO_ENCODER) {
                    continue;
                }
                ComPtr<IMFAttributes> mft_attrs;
                if (SUCCEEDED(mft->GetAttributes(&mft_attrs)) && mft_attrs != nullptr) {
                    const std::wstring hw_url =
                        GetMfAttrString(mft_attrs.Get(), MFT_ENUM_HARDWARE_URL_Attribute);
                    const std::wstring friendly =
                        GetMfAttrString(mft_attrs.Get(), MFT_FRIENDLY_NAME_Attribute);
                    UINT32 d3d11_aware = 0;
                    UINT32 mft_flags = 0;
                    (void)mft_attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware);
                    (void)mft_attrs->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &mft_flags);
                    out_is_hw_mft =
                        !hw_url.empty() ||
                        (mft_flags & MFT_ENUM_FLAG_HARDWARE) != 0u ||
                        (d3d11_aware != 0u);
                    out_mft_info = !friendly.empty() ? friendly : hw_url;
                }
                break;
            }
        }

        if (require_hardware_mft && !out_is_hw_mft) {
            return fail_cleanup();
        }

        // Apply OBS / ScreenRecorderLib-style low-latency VBR + 2s GOP tuning via ICodecAPI.
        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(sink_writer_->GetServiceForStream(
                video_stream_index_, GUID_NULL, IID_PPV_ARGS(&codec_api))) &&
            codec_api != nullptr) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
            (void)codec_api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

            v.vt = VT_UI4;
            v.ulVal = target_bitrate;
            (void)codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);

            v.vt = VT_UI4;
            v.ulVal = video_fps_ * 2u;
            (void)codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);

            if (out_is_hw_mft) {
                v.vt = VT_BOOL;
                v.boolVal = VARIANT_TRUE;
                (void)codec_api->SetValue(&CODECAPI_AVEncCommonLowLatency, &v);
            }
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

    const std::filesystem::path save_root = ResolveScreenRecordingsSaveDir(config.custom_save_dir);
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
        impl_->ReleaseEncodeDeviceLocked();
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
        const bool want_hardware = (config.encoder_mode != "software");
        impl_->video_fps_ = want_hardware
            ? ((config.video_fps <= 45u) ? 30u : ((config.video_fps <= 90u) ? 60u : 120u))
            : ((config.video_fps <= 45u) ? 30u : 60u);
        impl_->video_quality_ =
            (config.video_quality == "standard" || config.video_quality == "high")
                ? config.video_quality
                : std::string("original");
        impl_->has_audio_stream_ = config.has_audio;
        impl_->active_hw_encoder_ = false;
        impl_->active_codec_name_ = "H.264";
        impl_->active_gpu_name_.clear();

        if (FAILED(::MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            return fail_init();
        }
        impl_->mf_started_ = true;

        // Build ordered codec attempt list starting with the user's preferred codec.
        std::vector<GUID> codec_order;
        if (config.video_codec == "av1") {
            codec_order = {MFVideoFormat_AV1, MFVideoFormat_HEVC, MFVideoFormat_H264};
        } else if (config.video_codec == "hevc" || config.video_codec == "h265") {
            codec_order = {MFVideoFormat_HEVC, MFVideoFormat_H264};
        } else {
            codec_order = {MFVideoFormat_H264, MFVideoFormat_HEVC};
        }

        bool sink_ready = false;
        std::wstring mft_info;

        if (want_hardware) {
            // Resolve target encoding GPU adapter:
            // - Empty preferred_gpu_id: reuse capture_d3d_device (zero-copy same GPU).
            // - Bound preferred_gpu_id: if same LUID as capture device, reuse (zero-copy);
            //   otherwise create a dedicated D3D11 encode device on the bound adapter.
            DXGI_ADAPTER_DESC1 capture_desc{};
            const bool has_capture_desc =
                TryQueryDeviceAdapterDesc(config.d3d_device, capture_desc);

            ComPtr<IDXGIAdapter1> bound_adapter;
            DXGI_ADAPTER_DESC1 bound_desc{};
            bool has_bound_adapter = false;
            if (!config.preferred_gpu_id.empty()) {
                bound_adapter = os::FindGpuAdapterByPersistentId(config.preferred_gpu_id);
                if (bound_adapter != nullptr && SUCCEEDED(bound_adapter->GetDesc1(&bound_desc))) {
                    has_bound_adapter = true;
                }
            }

            bool share_capture_device = false;
            if (has_bound_adapter) {
                if (has_capture_desc && SameLuid(bound_desc.AdapterLuid, capture_desc.AdapterLuid)) {
                    share_capture_device = true;
                }
            } else if (config.d3d_device != nullptr && has_capture_desc &&
                       (capture_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                share_capture_device = true;
            }

            if (share_capture_device && config.d3d_device != nullptr) {
                impl_->encode_device_ = config.d3d_device;
                impl_->encode_device_->GetImmediateContext(&impl_->encode_context_);
                impl_->owns_encode_device_ = false;
                impl_->active_gpu_name_ = capture_desc.Description;
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(impl_->encode_device_.As(&mt)) && mt != nullptr) {
                    (void)mt->SetMultithreadProtected(TRUE);
                }
            } else {
                IDXGIAdapter1* target_ad = has_bound_adapter ? bound_adapter.Get() : nullptr;
                if (CreateDedicatedEncodeD3DDevice(
                        target_ad, impl_->encode_device_, impl_->encode_context_)) {
                    impl_->owns_encode_device_ = true;
                    DXGI_ADAPTER_DESC1 enc_desc{};
                    if (TryQueryDeviceAdapterDesc(impl_->encode_device_.Get(), enc_desc)) {
                        impl_->active_gpu_name_ = enc_desc.Description;
                    }
                } else if (config.d3d_device != nullptr && has_capture_desc &&
                           (capture_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    // Fallback to capture device if dedicated bound device creation failed.
                    impl_->encode_device_ = config.d3d_device;
                    impl_->encode_device_->GetImmediateContext(&impl_->encode_context_);
                    impl_->owns_encode_device_ = false;
                    share_capture_device = true;
                    impl_->active_gpu_name_ = capture_desc.Description;
                }
            }

            auto try_hw_on_current_device = [&](bool allow_zero_copy) -> bool {
                if (impl_->encode_device_ == nullptr || impl_->encode_context_ == nullptr) {
                    return false;
                }
                const bool vp_ok = impl_->InitGpuVideoProcessorLocked();
                UINT reset_token = 0;
                ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
                if (FAILED(::MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) ||
                    dxgi_mgr == nullptr ||
                    FAILED(dxgi_mgr->ResetDevice(impl_->encode_device_.Get(), reset_token))) {
                    impl_->ReleaseGpuVideoResourcesLocked();
                    return false;
                }
                impl_->dxgi_manager_ = std::move(dxgi_mgr);
                impl_->dxgi_reset_token_ = reset_token;

                // Try requested hardware codecs first, requiring a genuine hardware MFT.
                for (const GUID& subtype : codec_order) {
                    bool is_hw = false;
                    std::wstring info;
                    if (impl_->TryConfigureSinkWriter(
                            impl_->dxgi_manager_.Get(),
                            subtype,
                            true,
                            true,
                            vp_ok,
                            is_hw,
                            info)) {
                        impl_->active_hw_encoder_ = is_hw;
                        impl_->active_codec_name_ = CodecGuidToName(subtype);
                        impl_->same_gpu_zero_copy_ = vp_ok && allow_zero_copy;
                        mft_info = std::move(info);
                        return true;
                    }
                }

                // If GPU surface path wasn't accepted by a vendor MFT, retry HW MFT with CPU NV12 buffers.
                if (vp_ok) {
                    impl_->ReleaseGpuVideoResourcesLocked();
                    for (const GUID& subtype : codec_order) {
                        bool is_hw = false;
                        std::wstring info;
                        if (impl_->TryConfigureSinkWriter(
                                impl_->dxgi_manager_.Get(),
                                subtype,
                                true,
                                true,
                                false,
                                is_hw,
                                info)) {
                            impl_->active_hw_encoder_ = is_hw;
                            impl_->active_codec_name_ = CodecGuidToName(subtype);
                            impl_->same_gpu_zero_copy_ = false;
                            mft_info = std::move(info);
                            return true;
                        }
                    }
                }
                return false;
            };

            sink_ready = try_hw_on_current_device(share_capture_device);
            if (!sink_ready) {
                DXGI_ADAPTER_DESC1 tried_desc{};
                const bool had_tried_desc =
                    TryQueryDeviceAdapterDesc(impl_->encode_device_.Get(), tried_desc);
                impl_->ReleaseEncodeDeviceLocked();

                // In Auto mode, if the display's capture GPU lacks hardware encoding (e.g. virtual
                // display adapter or render-only node), try other physical GPUs before CPU fallback.
                if (!has_bound_adapter) {
                    const auto alt_gpus = os::EnumerateEncodingGpuAdapters(false);
                    for (const auto& alt : alt_gpus) {
                        if (had_tried_desc && SameLuid(alt.luid, tried_desc.AdapterLuid)) {
                            continue;
                        }
                        ComPtr<IDXGIAdapter1> alt_adapter =
                            os::FindGpuAdapterByPersistentId(alt.id);
                        if (alt_adapter == nullptr) {
                            continue;
                        }
                        if (!CreateDedicatedEncodeD3DDevice(
                                alt_adapter.Get(), impl_->encode_device_, impl_->encode_context_)) {
                            continue;
                        }
                        impl_->owns_encode_device_ = true;
                        impl_->active_gpu_name_ = alt.name;
                        if (try_hw_on_current_device(false)) {
                            sink_ready = true;
                            break;
                        }
                        impl_->ReleaseEncodeDeviceLocked();
                    }
                }
            }
        }

        // Software encoding path (either explicitly requested by user, or fallback when HW unavailable).
        if (!sink_ready) {
            impl_->ReleaseEncodeDeviceLocked();
            std::vector<GUID> sw_codecs;
            if (config.video_codec == "hevc" || config.video_codec == "h265") {
                sw_codecs = {MFVideoFormat_HEVC, MFVideoFormat_H264};
            } else {
                sw_codecs = {MFVideoFormat_H264, MFVideoFormat_HEVC};
            }
            for (const GUID& subtype : sw_codecs) {
                bool is_hw = false;
                std::wstring info;
                if (impl_->TryConfigureSinkWriter(
                        nullptr, subtype, false, false, false, is_hw, info)) {
                    sink_ready = true;
                    impl_->active_hw_encoder_ = false;
                    impl_->active_codec_name_ = CodecGuidToName(subtype);
                    impl_->active_gpu_name_ = L"CPU";
                    mft_info = std::move(info);
                    break;
                }
            }
        }

        if (!sink_ready) {
            return fail_init();
        }

        Logger::Instance().Log(
            LogLevel::Info,
            "ScreenRecord",
            std::format(
                "Encoder initialized: mode={} (requested={}), codec={}, gpu='{}', zero_copy_gpu={}, vp_gpu={}, size={}x{}@{}fps, mft='{}'",
                impl_->active_hw_encoder_ ? "hardware" : "software",
                config.encoder_mode,
                impl_->active_codec_name_,
                Logger::WideToUtf8(impl_->active_gpu_name_),
                impl_->same_gpu_zero_copy_,
                impl_->use_gpu_video_processor_,
                impl_->video_width_,
                impl_->video_height_,
                impl_->video_fps_,
                Logger::WideToUtf8(mft_info)));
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

bool MediaOutputMuxer::IsZeroCopyGpuInputSupported() const noexcept {
    std::scoped_lock lock(impl_->mutex_);
    return impl_->initialized_ && !impl_->is_audio_only_ && impl_->same_gpu_zero_copy_ &&
           impl_->use_gpu_video_processor_;
}

bool MediaOutputMuxer::WriteVideoFrameTexture(
    ID3D11Texture2D* bgra_texture,
    int64_t timestamp_hns,
    int64_t duration_hns) {
    if (bgra_texture == nullptr) {
        return false;
    }

    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->initialized_ || impl_->is_audio_only_ || impl_->sink_writer_ == nullptr ||
        !impl_->same_gpu_zero_copy_ || !impl_->use_gpu_video_processor_ ||
        impl_->video_device_ == nullptr || impl_->vp_enum_ == nullptr) {
        return false;
    }

    if (impl_->cached_input_tex_.Get() != bgra_texture || impl_->cached_input_view_ == nullptr) {
        impl_->cached_input_view_.Reset();
        impl_->cached_input_tex_ = bgra_texture;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(impl_->video_device_->CreateVideoProcessorInputView(
                bgra_texture, impl_->vp_enum_.Get(), &ivd, &impl_->cached_input_view_)) ||
            impl_->cached_input_view_ == nullptr) {
            impl_->cached_input_tex_.Reset();
            return false;
        }
    }

    return impl_->ConvertAndWriteGpuTextureLocked(
        bgra_texture, impl_->cached_input_view_.Get(), timestamp_hns, duration_hns);
}

bool MediaOutputMuxer::WriteVideoFrame(
    const uint8_t* bgra_top_down,
    uint32_t src_stride,
    int64_t timestamp_hns,
    int64_t duration_hns) {
    if (bgra_top_down == nullptr) {
        return false;
    }

    // Cross-GPU bound hardware encoding or GDI fallback with hardware GPU encoder:
    // Upload BGRA into a GPU texture on the bound encode device and run hardware VideoProcessor
    // (BGRA -> NV12) + hardware encoder directly, avoiding CPU scalar YUV conversion completely.
    {
        std::scoped_lock lock(impl_->mutex_);
        if (!impl_->initialized_ || impl_->is_audio_only_ || impl_->sink_writer_ == nullptr) {
            return false;
        }
        if (impl_->use_gpu_video_processor_ && impl_->encode_device_ != nullptr &&
            impl_->encode_context_ != nullptr && impl_->video_device_ != nullptr &&
            impl_->vp_enum_ != nullptr) {
            const uint32_t min_src_stride = impl_->video_width_ * 4u;
            if (impl_->video_width_ < 2u || impl_->video_height_ < 2u ||
                src_stride < min_src_stride) {
                return false;
            }
            if (impl_->upload_bgra_tex_ == nullptr || impl_->upload_input_view_ == nullptr) {
                impl_->upload_input_view_.Reset();
                impl_->upload_bgra_tex_.Reset();
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = impl_->video_width_;
                desc.Height = impl_->video_height_;
                desc.MipLevels = 1u;
                desc.ArraySize = 1u;
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.SampleDesc.Count = 1u;
                desc.Usage = D3D11_USAGE_DEFAULT;
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(impl_->encode_device_->CreateTexture2D(
                        &desc, nullptr, &impl_->upload_bgra_tex_)) ||
                    impl_->upload_bgra_tex_ == nullptr) {
                    return false;
                }
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                if (FAILED(impl_->video_device_->CreateVideoProcessorInputView(
                        impl_->upload_bgra_tex_.Get(),
                        impl_->vp_enum_.Get(),
                        &ivd,
                        &impl_->upload_input_view_)) ||
                    impl_->upload_input_view_ == nullptr) {
                    impl_->upload_bgra_tex_.Reset();
                    return false;
                }
            }
            impl_->encode_context_->UpdateSubresource(
                impl_->upload_bgra_tex_.Get(), 0u, nullptr, bgra_top_down, src_stride, 0u);
            return impl_->ConvertAndWriteGpuTextureLocked(
                impl_->upload_bgra_tex_.Get(),
                impl_->upload_input_view_.Get(),
                timestamp_hns,
                duration_hns);
        }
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
    const int64_t default_dur_hns =
        10'000'000LL / static_cast<int64_t>((std::max)(impl_->video_fps_, 1u));
    (void)sample->SetSampleDuration(duration_hns > 0 ? duration_hns : default_dur_hns);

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
    impl_->ReleaseEncodeDeviceLocked();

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
