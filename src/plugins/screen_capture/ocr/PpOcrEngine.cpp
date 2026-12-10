#include "plugins/screen_capture/ocr/PpOcrEngine.h"

#include "common/Logger.h"
#include "os/services/OcrModelManager.h"

#include "onnxruntime_c_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <thread>

namespace liteshell::plugins::screen_capture {

namespace {

constexpr uint32_t kOrtApiVersion = 17u;
constexpr int kDetPadPx = 16;
constexpr int kDetMaxSide = 1280;
constexpr float kDetPixelThresh = 0.30f;
constexpr float kDetBoxScoreThresh = 0.50f;
constexpr float kDetUnclipRatio = 1.60f;
constexpr int kRecInputHeight = 48;
constexpr int kRecMaxInputWidth = 2048;
constexpr float kRecMinConfidence = 0.50f;
constexpr float kRecSingleCharMinConfidence = 0.65f;

struct DetBox {
    float x0{0.0f};
    float y0{0.0f};
    float x1{0.0f};
    float y1{0.0f};
    float score{0.0f};
};

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

[[nodiscard]] bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    out.clear();
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0 || sz > 128LL * 1024LL * 1024LL) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

[[nodiscard]] bool LoadDictionary(
    const std::filesystem::path& dict_path,
    std::vector<std::wstring>& out_dict) {
    out_dict.clear();
    out_dict.emplace_back(); // index 0 = CTC blank

    std::ifstream ifs(dict_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::string line;
    bool first_line = true;
    while (std::getline(ifs, line)) {
        if (first_line) {
            first_line = false;
            if (line.size() >= 3 &&
                static_cast<uint8_t>(line[0]) == 0xEF &&
                static_cast<uint8_t>(line[1]) == 0xBB &&
                static_cast<uint8_t>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out_dict.push_back(Utf8ToWide(line));
    }
    // PP-OCRv5 CTC dictionary appends a trailing space token after dict lines.
    out_dict.emplace_back(L" ");
    return out_dict.size() > 100u;
}

void EstimateBorderBgr(
    const CpuDesktopSnapshot& img,
    uint8_t& out_b,
    uint8_t& out_g,
    uint8_t& out_r) noexcept {
    std::array<uint32_t, 256> hb{};
    std::array<uint32_t, 256> hg{};
    std::array<uint32_t, 256> hr{};
    uint32_t count = 0;

    auto sample = [&](uint32_t x, uint32_t y) noexcept {
        const uint8_t* px = img.pixels_pbgra.data() +
            static_cast<size_t>(y) * static_cast<size_t>(img.stride) +
            static_cast<size_t>(x) * 4u;
        ++hb[px[0]];
        ++hg[px[1]];
        ++hr[px[2]];
        ++count;
    };

    const uint32_t step_x = (std::max)(1u, img.width / 64u);
    const uint32_t step_y = (std::max)(1u, img.height / 64u);
    for (uint32_t x = 0; x < img.width; x += step_x) {
        sample(x, 0);
        if (img.height > 1u) {
            sample(x, img.height - 1u);
        }
    }
    for (uint32_t y = 0; y < img.height; y += step_y) {
        sample(0, y);
        if (img.width > 1u) {
            sample(img.width - 1u, y);
        }
    }

    auto median = [count](const std::array<uint32_t, 256>& h) noexcept -> uint8_t {
        if (count == 0) return 255u;
        const uint32_t half = count / 2u;
        uint32_t acc = 0;
        for (uint32_t i = 0; i < 256u; ++i) {
            acc += h[i];
            if (acc > half) return static_cast<uint8_t>(i);
        }
        return 255u;
    };

    out_b = median(hb);
    out_g = median(hg);
    out_r = median(hr);
}

[[nodiscard]] bool CreateSessionCompat(
    const OrtApi* api,
    OrtEnv* env,
    OrtSessionOptions* opts,
    const std::filesystem::path& model_path,
    OrtSession** out_session) {
    *out_session = nullptr;
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(model_path, bytes)) {
        return false;
    }

    OrtStatus* st = api->CreateSessionFromArray(
        env, bytes.data(), bytes.size(), opts, out_session);
    if (!st) {
        return true;
    }
    const std::string first_err = api->GetErrorMessage(st);
    api->ReleaseStatus(st);

    // Windows 11 24H2 inbox System32\onnxruntime.dll is ORT 1.17.1 (max IR version 9),
    // while RapidOCR v3.10 PP-OCRv5 ONNX files declare protobuf field 1 ir_version = 10
    // using only opset operators already supported by ORT 1.17.1.
    if (bytes.size() >= 2 && bytes[0] == 0x08u && bytes[1] == 0x0Au) {
        bytes[1] = 0x09u;
        st = api->CreateSessionFromArray(
            env, bytes.data(), bytes.size(), opts, out_session);
        if (!st) {
            return true;
        }
        LS_LOG_WARN(
            "PpOcrEngine",
            "CreateSessionFromArray failed after IR9 compat for {}: {}",
            model_path.filename().string(),
            api->GetErrorMessage(st));
        api->ReleaseStatus(st);
        return false;
    }

    LS_LOG_WARN(
        "PpOcrEngine",
        "CreateSessionFromArray failed for {}: {}",
        model_path.filename().string(),
        first_err);
    return false;
}

class OrtRuntimeContext final {
public:
    ~OrtRuntimeContext() { Release(); }

    [[nodiscard]] bool Initialize(const os::OcrModelPaths& paths) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(paths.custom_ort_dll, ec)) {
            module_ = ::LoadLibraryExW(
                paths.custom_ort_dll.c_str(),
                nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        }
        if (!module_) {
            module_ = ::LoadLibraryExW(L"onnxruntime.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!module_) {
            LS_LOG_WARN("PpOcrEngine", "Failed to load onnxruntime.dll");
            return false;
        }

        using GetApiBaseFn = const OrtApiBase* (ORT_API_CALL*)(void);
        const auto get_base = reinterpret_cast<GetApiBaseFn>(
            ::GetProcAddress(module_, "OrtGetApiBase"));
        if (!get_base) {
            return false;
        }
        const OrtApiBase* base = get_base();
        if (!base || !base->GetApi) {
            return false;
        }
        api_ = base->GetApi(kOrtApiVersion);
        if (!api_) {
            return false;
        }

        if (OrtStatus* st = api_->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "LiteShellPpOcr", &env_)) {
            api_->ReleaseStatus(st);
            return false;
        }
        if (OrtStatus* st = api_->CreateSessionOptions(&opts_)) {
            api_->ReleaseStatus(st);
            return false;
        }

        const unsigned int hw = std::thread::hardware_concurrency();
        const int intra_threads = static_cast<int>(std::clamp(hw > 0 ? (hw / 2u) : 2u, 2u, 4u));
        if (OrtStatus* st = api_->SetIntraOpNumThreads(opts_, intra_threads)) {
            api_->ReleaseStatus(st);
        }
        if (OrtStatus* st = api_->SetInterOpNumThreads(opts_, 1)) {
            api_->ReleaseStatus(st);
        }
        if (OrtStatus* st = api_->SetSessionGraphOptimizationLevel(opts_, ORT_ENABLE_ALL)) {
            api_->ReleaseStatus(st);
        }

        if (!CreateSessionCompat(api_, env_, opts_, paths.det_model, &det_sess_) ||
            !CreateSessionCompat(api_, env_, opts_, paths.rec_model, &rec_sess_)) {
            return false;
        }

        if (OrtStatus* st = api_->GetAllocatorWithDefaultOptions(&alloc_)) {
            api_->ReleaseStatus(st);
            return false;
        }
        if (OrtStatus* st = api_->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem_info_)) {
            api_->ReleaseStatus(st);
            return false;
        }

        if (!QueryIoNames(det_sess_, det_in_name_, det_out_name_) ||
            !QueryIoNames(rec_sess_, rec_in_name_, rec_out_name_)) {
            return false;
        }
        return true;
    }

    void Release() noexcept {
        if (api_) {
            if (mem_info_) { api_->ReleaseMemoryInfo(mem_info_); mem_info_ = nullptr; }
            if (rec_sess_) { api_->ReleaseSession(rec_sess_); rec_sess_ = nullptr; }
            if (det_sess_) { api_->ReleaseSession(det_sess_); det_sess_ = nullptr; }
            if (opts_) { api_->ReleaseSessionOptions(opts_); opts_ = nullptr; }
            if (env_) { api_->ReleaseEnv(env_); env_ = nullptr; }
            api_ = nullptr;
        }
        alloc_ = nullptr;
        if (module_) {
            ::FreeLibrary(module_);
            module_ = nullptr;
        }
    }

    [[nodiscard]] bool QueryIoNames(OrtSession* sess, std::string& in_name, std::string& out_name) {
        char* in_c = nullptr;
        char* out_c = nullptr;
        OrtStatus* st1 = api_->SessionGetInputName(sess, 0, alloc_, &in_c);
        if (st1) {
            api_->ReleaseStatus(st1);
            return false;
        }
        OrtStatus* st2 = api_->SessionGetOutputName(sess, 0, alloc_, &out_c);
        if (st2) {
            api_->AllocatorFree(alloc_, in_c);
            api_->ReleaseStatus(st2);
            return false;
        }
        in_name = in_c ? in_c : "";
        out_name = out_c ? out_c : "";
        api_->AllocatorFree(alloc_, in_c);
        api_->AllocatorFree(alloc_, out_c);
        return !in_name.empty() && !out_name.empty();
    }

    HMODULE module_{nullptr};
    const OrtApi* api_{nullptr};
    OrtEnv* env_{nullptr};
    OrtSessionOptions* opts_{nullptr};
    OrtSession* det_sess_{nullptr};
    OrtSession* rec_sess_{nullptr};
    OrtAllocator* alloc_{nullptr};
    OrtMemoryInfo* mem_info_{nullptr};
    std::string det_in_name_;
    std::string det_out_name_;
    std::string rec_in_name_;
    std::string rec_out_name_;
};

[[nodiscard]] bool RunDetection(
    OrtRuntimeContext& ort,
    const CpuDesktopSnapshot& img,
    std::vector<DetBox>& out_boxes) {
    out_boxes.clear();

    const int img_w = static_cast<int>(img.width);
    const int img_h = static_cast<int>(img.height);
    const int pw = img_w + 2 * kDetPadPx;
    const int ph = img_h + 2 * kDetPadPx;

    uint8_t border_b = 255, border_g = 255, border_r = 255;
    EstimateBorderBgr(img, border_b, border_g, border_r);

    const int max_side = (std::max)(pw, ph);
    float ratio = 1.0f;
    if (max_side > kDetMaxSide) {
        ratio = static_cast<float>(kDetMaxSide) / static_cast<float>(max_side);
    }

    int rw = static_cast<int>(std::lround(static_cast<double>(pw) * ratio / 32.0)) * 32;
    int rh = static_cast<int>(std::lround(static_cast<double>(ph) * ratio / 32.0)) * 32;
    rw = (std::max)(32, rw);
    rh = (std::max)(32, rh);

    const size_t plane_sz = static_cast<size_t>(rw) * static_cast<size_t>(rh);
    std::vector<float> det_in(3u * plane_sz);
    constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
    constexpr float kInvStd[3] = {1.0f / 0.229f, 1.0f / 0.224f, 1.0f / 0.225f};
    const float border_f[3] = {
        static_cast<float>(border_b),
        static_cast<float>(border_g),
        static_cast<float>(border_r),
    };

    const float scale_x = static_cast<float>(pw) / static_cast<float>(rw);
    const float scale_y = static_cast<float>(ph) / static_cast<float>(rh);
    const uint8_t* src_base = img.pixels_pbgra.data();
    const size_t src_stride = static_cast<size_t>(img.stride);

    auto sample_ch = [&](int sx, int sy, int c) noexcept -> float {
        if (sx < 0 || sy < 0 || sx >= img_w || sy >= img_h) {
            return border_f[c];
        }
        return static_cast<float>(src_base[static_cast<size_t>(sy) * src_stride + static_cast<size_t>(sx) * 4u + c]);
    };

    for (int y = 0; y < rh; ++y) {
        const float py = (static_cast<float>(y) + 0.5f) * scale_y - 0.5f;
        const int sy0 = static_cast<int>(std::floor(py)) - kDetPadPx;
        const int sy1 = sy0 + 1;
        const float fy = py - std::floor(py);
        const float ify = 1.0f - fy;

        for (int x = 0; x < rw; ++x) {
            const float px = (static_cast<float>(x) + 0.5f) * scale_x - 0.5f;
            const int sx0 = static_cast<int>(std::floor(px)) - kDetPadPx;
            const int sx1 = sx0 + 1;
            const float fx = px - std::floor(px);
            const float ifx = 1.0f - fx;

            const size_t off = static_cast<size_t>(y) * static_cast<size_t>(rw) + static_cast<size_t>(x);
            for (int c = 0; c < 3; ++c) {
                const float v00 = sample_ch(sx0, sy0, c);
                const float v10 = sample_ch(sx1, sy0, c);
                const float v01 = sample_ch(sx0, sy1, c);
                const float v11 = sample_ch(sx1, sy1, c);
                const float v = (v00 * ifx + v10 * fx) * ify + (v01 * ifx + v11 * fx) * fy;
                det_in[static_cast<size_t>(c) * plane_sz + off] = (v * (1.0f / 255.0f) - kMean[c]) * kInvStd[c];
            }
        }
    }

    const int64_t det_shape[4] = {1, 3, rh, rw};
    OrtValue* in_val = nullptr;
    if (OrtStatus* st = ort.api_->CreateTensorWithDataAsOrtValue(
            ort.mem_info_,
            det_in.data(),
            det_in.size() * sizeof(float),
            det_shape,
            4,
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
            &in_val)) {
        ort.api_->ReleaseStatus(st);
        return false;
    }

    const char* in_names[1] = {ort.det_in_name_.c_str()};
    const char* out_names[1] = {ort.det_out_name_.c_str()};
    OrtValue* out_val = nullptr;
    OrtStatus* run_st = ort.api_->Run(
        ort.det_sess_, nullptr, in_names, &in_val, 1, out_names, 1, &out_val);
    ort.api_->ReleaseValue(in_val);
    if (run_st) {
        ort.api_->ReleaseStatus(run_st);
        return false;
    }

    float* prob = nullptr;
    if (OrtStatus* st = ort.api_->GetTensorMutableData(out_val, reinterpret_cast<void**>(&prob))) {
        ort.api_->ReleaseStatus(st);
        ort.api_->ReleaseValue(out_val);
        return false;
    }

    std::vector<uint8_t> visited(plane_sz, 0u);
    std::vector<std::pair<int, int>> queue;
    queue.reserve(1024);

    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(rw) + static_cast<size_t>(x);
            if (visited[idx] || prob[idx] < kDetPixelThresh) {
                continue;
            }
            visited[idx] = 1u;
            queue.clear();
            queue.emplace_back(x, y);

            int min_x = x, max_x = x, min_y = y, max_y = y;
            size_t head = 0;
            while (head < queue.size()) {
                const auto [cx, cy] = queue[head++];
                min_x = (std::min)(min_x, cx);
                max_x = (std::max)(max_x, cx);
                min_y = (std::min)(min_y, cy);
                max_y = (std::max)(max_y, cy);

                static constexpr int kDx[4] = {1, -1, 0, 0};
                static constexpr int kDy[4] = {0, 0, 1, -1};
                for (int k = 0; k < 4; ++k) {
                    const int nx = cx + kDx[k];
                    const int ny = cy + kDy[k];
                    if (nx >= 0 && nx < rw && ny >= 0 && ny < rh) {
                        const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(rw) + static_cast<size_t>(nx);
                        if (!visited[nidx] && prob[nidx] >= kDetPixelThresh) {
                            visited[nidx] = 1u;
                            queue.emplace_back(nx, ny);
                        }
                    }
                }
            }

            const int bw = max_x - min_x + 1;
            const int bh = max_y - min_y + 1;
            if (bw < 3 || bh < 3) {
                continue;
            }

            double sum_prob = 0.0;
            for (int yy = min_y; yy <= max_y; ++yy) {
                const float* row = prob + static_cast<size_t>(yy) * static_cast<size_t>(rw);
                for (int xx = min_x; xx <= max_x; ++xx) {
                    sum_prob += static_cast<double>(row[xx]);
                }
            }
            const float box_score = static_cast<float>(sum_prob / (static_cast<double>(bw) * static_cast<double>(bh)));
            if (box_score < kDetBoxScoreThresh) {
                continue;
            }

            const float area = static_cast<float>(bw * bh);
            const float perim = 2.0f * static_cast<float>(bw + bh);
            const float unclip = area * kDetUnclipRatio / perim;

            const float ex0 = (std::max)(0.0f, static_cast<float>(min_x) - unclip);
            const float ey0 = (std::max)(0.0f, static_cast<float>(min_y) - unclip);
            const float ex1 = (std::min)(static_cast<float>(rw), static_cast<float>(max_x + 1) + unclip);
            const float ey1 = (std::min)(static_cast<float>(rh), static_cast<float>(max_y + 1) + unclip);

            const float ox0 = std::clamp(ex0 * scale_x - static_cast<float>(kDetPadPx), 0.0f, static_cast<float>(img_w));
            const float oy0 = std::clamp(ey0 * scale_y - static_cast<float>(kDetPadPx), 0.0f, static_cast<float>(img_h));
            const float ox1 = std::clamp(ex1 * scale_x - static_cast<float>(kDetPadPx), 0.0f, static_cast<float>(img_w));
            const float oy1 = std::clamp(ey1 * scale_y - static_cast<float>(kDetPadPx), 0.0f, static_cast<float>(img_h));

            if (ox1 - ox0 >= 3.0f && oy1 - oy0 >= 3.0f) {
                out_boxes.push_back(DetBox{ox0, oy0, ox1, oy1, box_score});
            }
        }
    }

    ort.api_->ReleaseValue(out_val);

    // Sort in natural reading order (top-to-bottom, left-to-right on same visual row).
    std::sort(out_boxes.begin(), out_boxes.end(), [](const DetBox& a, const DetBox& b) noexcept {
        const float cy_a = 0.5f * (a.y0 + a.y1);
        const float cy_b = 0.5f * (b.y0 + b.y1);
        const float min_h = (std::min)(a.y1 - a.y0, b.y1 - b.y0);
        if (std::abs(cy_a - cy_b) > 0.5f * min_h) {
            return cy_a < cy_b;
        }
        return a.x0 < b.x0;
    });
    return true;
}

[[nodiscard]] bool RunRecognitionOnBox(
    OrtRuntimeContext& ort,
    const CpuDesktopSnapshot& img,
    const DetBox& box,
    const RectF& sel_bounds_f,
    const std::vector<std::wstring>& dict,
    PpOcrTextBox& out_box) {
    out_box = {};
    const int img_w = static_cast<int>(img.width);
    const int img_h = static_cast<int>(img.height);

    const int cx0 = std::clamp(static_cast<int>(std::floor(box.x0)), 0, img_w - 1);
    const int cy0 = std::clamp(static_cast<int>(std::floor(box.y0)), 0, img_h - 1);
    const int cx1 = std::clamp(static_cast<int>(std::ceil(box.x1)), cx0 + 1, img_w);
    const int cy1 = std::clamp(static_cast<int>(std::ceil(box.y1)), cy0 + 1, img_h);
    const int cw = cx1 - cx0;
    const int ch = cy1 - cy0;
    if (cw < 2 || ch < 2) {
        return false;
    }

    const int rec_w = std::clamp(
        static_cast<int>(std::ceil(static_cast<double>(kRecInputHeight) * static_cast<double>(cw) / static_cast<double>(ch))),
        8,
        kRecMaxInputWidth);

    const size_t plane_sz = static_cast<size_t>(kRecInputHeight) * static_cast<size_t>(rec_w);
    std::vector<float> rec_in(3u * plane_sz, 0.0f);

    const uint8_t* src_base = img.pixels_pbgra.data();
    const size_t src_stride = static_cast<size_t>(img.stride);
    const float sx_step = static_cast<float>(cw) / static_cast<float>(rec_w);
    const float sy_step = static_cast<float>(ch) / static_cast<float>(kRecInputHeight);

    for (int y = 0; y < kRecInputHeight; ++y) {
        const float sy = static_cast<float>(cy0) + (static_cast<float>(y) + 0.5f) * sy_step - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, img_h - 1);
        const int y1 = std::clamp(y0 + 1, 0, img_h - 1);
        const float fy = sy - std::floor(sy);
        const float ify = 1.0f - fy;

        const uint8_t* row0 = src_base + static_cast<size_t>(y0) * src_stride;
        const uint8_t* row1 = src_base + static_cast<size_t>(y1) * src_stride;

        for (int x = 0; x < rec_w; ++x) {
            const float sx = static_cast<float>(cx0) + (static_cast<float>(x) + 0.5f) * sx_step - 0.5f;
            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, img_w - 1);
            const int x1 = std::clamp(x0 + 1, 0, img_w - 1);
            const float fx = sx - std::floor(sx);
            const float ifx = 1.0f - fx;

            const size_t off = static_cast<size_t>(y) * static_cast<size_t>(rec_w) + static_cast<size_t>(x);
            const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4u;
            const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4u;
            const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4u;
            const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4u;

            for (int c = 0; c < 3; ++c) {
                const float v = (static_cast<float>(p00[c]) * ifx + static_cast<float>(p10[c]) * fx) * ify +
                                (static_cast<float>(p01[c]) * ifx + static_cast<float>(p11[c]) * fx) * fy;
                rec_in[static_cast<size_t>(c) * plane_sz + off] = v * (1.0f / 127.5f) - 1.0f;
            }
        }
    }

    const int64_t rec_shape[4] = {1, 3, kRecInputHeight, rec_w};
    OrtValue* in_val = nullptr;
    if (OrtStatus* st = ort.api_->CreateTensorWithDataAsOrtValue(
            ort.mem_info_,
            rec_in.data(),
            rec_in.size() * sizeof(float),
            rec_shape,
            4,
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
            &in_val)) {
        ort.api_->ReleaseStatus(st);
        return false;
    }

    const char* in_names[1] = {ort.rec_in_name_.c_str()};
    const char* out_names[1] = {ort.rec_out_name_.c_str()};
    OrtValue* out_val = nullptr;
    OrtStatus* run_st = ort.api_->Run(
        ort.rec_sess_, nullptr, in_names, &in_val, 1, out_names, 1, &out_val);
    ort.api_->ReleaseValue(in_val);
    if (run_st) {
        ort.api_->ReleaseStatus(run_st);
        return false;
    }

    OrtTensorTypeAndShapeInfo* info = nullptr;
    if (OrtStatus* st = ort.api_->GetTensorTypeAndShape(out_val, &info)) {
        ort.api_->ReleaseStatus(st);
        ort.api_->ReleaseValue(out_val);
        return false;
    }
    size_t ndims = 0;
    ort.api_->GetDimensionsCount(info, &ndims);
    std::vector<int64_t> dims(ndims, 0);
    if (ndims > 0) {
        ort.api_->GetDimensions(info, dims.data(), ndims);
    }
    ort.api_->ReleaseTensorTypeAndShapeInfo(info);

    if (ndims != 3 || dims[1] <= 0 || dims[2] <= 0) {
        ort.api_->ReleaseValue(out_val);
        return false;
    }

    float* probs = nullptr;
    if (OrtStatus* st = ort.api_->GetTensorMutableData(out_val, reinterpret_cast<void**>(&probs))) {
        ort.api_->ReleaseStatus(st);
        ort.api_->ReleaseValue(out_val);
        return false;
    }

    const int64_t T = dims[1];
    const int64_t C = dims[2];

    struct DecodedStep {
        std::wstring token;
        float prob{0.0f};
        int64_t t_start{0};
        int64_t t_end{0};
    };
    std::vector<DecodedStep> steps;
    steps.reserve(static_cast<size_t>(T));

    int64_t prev_idx = -1;
    for (int64_t t = 0; t < T; ++t) {
        const float* row = probs + t * C;
        int64_t best_idx = 0;
        float best_val = row[0];
        for (int64_t c = 1; c < C; ++c) {
            if (row[c] > best_val) {
                best_val = row[c];
                best_idx = c;
            }
        }
        if (best_idx != 0 && static_cast<size_t>(best_idx) < dict.size()) {
            if (best_idx != prev_idx) {
                const std::wstring& tok = dict[static_cast<size_t>(best_idx)];
                if (!tok.empty()) {
                    steps.push_back(DecodedStep{tok, best_val, t, t + 1});
                }
            } else if (!steps.empty()) {
                steps.back().t_end = t + 1;
                steps.back().prob = (std::max)(steps.back().prob, best_val);
            }
        }
        prev_idx = best_idx;
    }
    ort.api_->ReleaseValue(out_val);

    // Trim leading/trailing spaces emitted by CTC.
    while (!steps.empty() && steps.front().token == L" ") {
        steps.erase(steps.begin());
    }
    while (!steps.empty() && steps.back().token == L" ") {
        steps.pop_back();
    }
    if (steps.empty()) {
        return false;
    }

    double sum_conf = 0.0;
    for (const auto& s : steps) {
        sum_conf += static_cast<double>(s.prob);
    }
    const float avg_conf = static_cast<float>(sum_conf / static_cast<double>(steps.size()));
    const float min_req = (steps.size() == 1u) ? kRecSingleCharMinConfidence : kRecMinConfidence;
    if (avg_conf < min_req) {
        return false;
    }

    const RectF box_local{
        sel_bounds_f.left + box.x0,
        sel_bounds_f.top + box.y0,
        sel_bounds_f.left + box.x1,
        sel_bounds_f.top + box.y1,
    };
    const float box_w = (std::max)(1.0f, box_local.Width());
    const float inv_t = 1.0f / static_cast<float>(T);

    // Compute per-glyph horizontal intervals using CTC step midpoints so interactive
    // character selection highlights accurately even on mixed CJK + narrow ASCII text.
    std::vector<float> centers(steps.size(), 0.0f);
    for (size_t i = 0; i < steps.size(); ++i) {
        const float mid_t = 0.5f * static_cast<float>(steps[i].t_start + steps[i].t_end);
        centers[i] = box_local.left + std::clamp(mid_t * inv_t, 0.0f, 1.0f) * box_w;
    }

    out_box.box_local_px = box_local;
    out_box.confidence = avg_conf;
    out_box.glyphs.reserve(steps.size());
    for (size_t i = 0; i < steps.size(); ++i) {
        const float gx0 = (i == 0) ? box_local.left : 0.5f * (centers[i - 1] + centers[i]);
        const float gx1 = (i + 1 == steps.size()) ? box_local.right : 0.5f * (centers[i] + centers[i + 1]);
        const float clamped_x0 = std::clamp(gx0, box_local.left, box_local.right - 0.5f);
        const float clamped_x1 = std::clamp((std::max)(clamped_x0 + 0.5f, gx1), clamped_x0 + 0.5f, box_local.right);

        out_box.text.append(steps[i].token);
        out_box.glyphs.push_back(PpOcrGlyphSpan{
            steps[i].token,
            RectF{clamped_x0, box_local.top, clamped_x1, box_local.bottom},
        });
    }
    return !out_box.text.empty();
}

} // namespace

bool RunPpOcrOnSnapshotWithPaths(
    const os::OcrModelPaths& paths,
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag,
    std::vector<PpOcrTextBox>& out_boxes) {
    out_boxes.clear();
    if (!cropped.IsValid() || !alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    std::vector<std::wstring> dict;
    if (!LoadDictionary(paths.dict_file, dict)) {
        LS_LOG_WARN("PpOcrEngine", "Failed to load PP-OCRv5 dictionary");
        return false;
    }
    if (!alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    OrtRuntimeContext ort;
    if (!ort.Initialize(paths)) {
        return false;
    }
    if (!alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    std::vector<DetBox> det_boxes;
    if (!RunDetection(ort, cropped, det_boxes)) {
        return false;
    }

    const RectF sel_bounds_f{
        static_cast<float>(selection_local_px.left),
        static_cast<float>(selection_local_px.top),
        static_cast<float>(selection_local_px.right),
        static_cast<float>(selection_local_px.bottom),
    };

    out_boxes.reserve(det_boxes.size());
    for (const DetBox& db : det_boxes) {
        if (!alive_flag.load(std::memory_order_acquire)) {
            out_boxes.clear();
            return false;
        }
        PpOcrTextBox rec_box;
        if (RunRecognitionOnBox(ort, cropped, db, sel_bounds_f, dict, rec_box)) {
            out_boxes.push_back(std::move(rec_box));
        }
    }

    return true;
}

bool RunPpOcrOnSnapshot(
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag,
    std::vector<PpOcrTextBox>& out_boxes) {
    auto& mgr = os::OcrModelManager::Instance();
    if (!mgr.IsReady()) {
        return false;
    }
    return RunPpOcrOnSnapshotWithPaths(
        mgr.ResolvePaths(),
        cropped,
        selection_local_px,
        alive_flag,
        out_boxes);
}

} // namespace liteshell::plugins::screen_capture
