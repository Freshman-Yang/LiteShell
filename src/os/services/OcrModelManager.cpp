#include "os/services/OcrModelManager.h"

#include "common/I18n.h"
#include "common/Logger.h"
#include "common/WorkerProtocol.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/WorkerProcess.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <fstream>
#include <vector>

namespace liteshell::os {

namespace {

struct ModelFileSpec {
    const wchar_t* file_name;
    const wchar_t* github_url;
    const wchar_t* modelscope_tag_url;
    const wchar_t* modelscope_master_url;
    const char* sha256_lower;
    uint64_t approx_bytes;
};

constexpr std::array<ModelFileSpec, 3> kPpOcrV5Specs = {{
    {
        L"ch_PP-OCRv5_det_mobile.onnx",
        L"https://github.com/Freshman-Yang/LiteShell/releases/download/ocr-models-v1/ch_PP-OCRv5_det_mobile.onnx",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/v3.10.0/onnx/PP-OCRv5/det/ch_PP-OCRv5_det_mobile.onnx",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/master/onnx/PP-OCRv5/det/ch_PP-OCRv5_det_mobile.onnx",
        "4d97c44a20d30a81aad087d6a396b08f786c4635742afc391f6621f5c6ae78ae",
        4820000ULL,
    },
    {
        L"ch_PP-OCRv5_rec_mobile.onnx",
        L"https://github.com/Freshman-Yang/LiteShell/releases/download/ocr-models-v1/ch_PP-OCRv5_rec_mobile.onnx",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/v3.10.0/onnx/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile.onnx",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/master/onnx/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile.onnx",
        "5825fc7ebf84ae7a412be049820b4d86d77620f204a041697b0494669b1742c5",
        16630000ULL,
    },
    {
        L"ppocrv5_dict.txt",
        L"https://github.com/Freshman-Yang/LiteShell/releases/download/ocr-models-v1/ppocrv5_dict.txt",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/v3.10.0/paddle/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile/ppocrv5_dict.txt",
        L"https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/master/paddle/PP-OCRv5/rec/ch_PP-OCRv5_rec_mobile/ppocrv5_dict.txt",
        "d1979e9f794c464c0d2e0b70a7fe14dd978e9dc644c0e71f14158cdf8342af1b",
        74000ULL,
    },
}};

constexpr uint64_t kTotalApproxBytes = 4820000ULL + 16630000ULL + 74000ULL;

struct WinHttpHandle {
    HINTERNET handle{nullptr};
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() {
        if (handle) {
            ::WinHttpCloseHandle(handle);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    explicit operator bool() const noexcept { return handle != nullptr; }
};

[[nodiscard]] bool OpenWinHttpSession(WinHttpHandle& out_session) noexcept {
    constexpr wchar_t kUserAgent[] = L"LiteShell-OcrDownloader/1.0";
    const DWORD access_modes[] = {
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_ACCESS_TYPE_NO_PROXY,
    };
    for (DWORD mode : access_modes) {
        HINTERNET h = ::WinHttpOpen(
            kUserAgent,
            mode,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (h) {
            ::WinHttpSetTimeouts(h, 10000, 15000, 20000, 60000);
            DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            ::WinHttpSetOption(h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
            ::WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
            out_session.handle = h;
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool ComputeFileSha256Hex(
    const std::filesystem::path& path,
    std::string& out_hex) noexcept {
    out_hex.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return false;
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    struct AlgGuard {
        BCRYPT_ALG_HANDLE h;
        ~AlgGuard() { if (h) ::BCryptCloseAlgorithmProvider(h, 0); }
    } alg_guard{alg};

    DWORD obj_len = 0;
    DWORD cb_data = 0;
    if (!BCRYPT_SUCCESS(::BCryptGetProperty(
            alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_data, 0)) ||
        obj_len == 0) {
        return false;
    }

    std::vector<uint8_t> hash_obj(obj_len);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(::BCryptCreateHash(
            alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0))) {
        return false;
    }
    struct HashGuard {
        BCRYPT_HASH_HANDLE h;
        ~HashGuard() { if (h) ::BCryptDestroyHash(h); }
    } hash_guard{hash};

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::array<char, 65536> buf{};
    while (ifs.good()) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (!BCRYPT_SUCCESS(::BCryptHashData(
                    hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(got), 0))) {
                return false;
            }
        }
    }

    std::array<uint8_t, 32> digest{};
    if (!BCRYPT_SUCCESS(::BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0))) {
        return false;
    }

    static constexpr char kHex[] = "0123456789abcdef";
    out_hex.resize(64);
    for (size_t i = 0; i < 32; ++i) {
        out_hex[i * 2] = kHex[(digest[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    return true;
}

[[nodiscard]] bool VerifyFileSha256(
    const std::filesystem::path& path,
    const char* expected_lower_hex) noexcept {
    std::string actual;
    if (!ComputeFileSha256Hex(path, actual)) {
        return false;
    }
    return actual == expected_lower_hex;
}

[[nodiscard]] bool ProbeOrtDll(const wchar_t* path, DWORD flags) noexcept {
    HMODULE mod = ::LoadLibraryExW(path, nullptr, flags);
    if (!mod) {
        return false;
    }
    struct OrtApiBaseMini {
        const void* (__stdcall* GetApi)(uint32_t version);
        const char* (__stdcall* GetVersionString)(void);
    };
    using GetApiBaseFn = const OrtApiBaseMini* (__stdcall*)(void);
    const auto fn = reinterpret_cast<GetApiBaseFn>(::GetProcAddress(mod, "OrtGetApiBase"));
    bool ok = false;
    if (fn) {
        const OrtApiBaseMini* base = fn();
        if (base && base->GetApi && base->GetApi(17) != nullptr) {
            ok = true;
        }
    }
    ::FreeLibrary(mod);
    return ok;
}

[[nodiscard]] bool DownloadUrlToFile(
    HINTERNET session,
    const wchar_t* url,
    const std::filesystem::path& tmp_path,
    const std::atomic<bool>& cancel_requested,
    const std::function<void(uint64_t file_done, uint64_t file_total)>& on_chunk,
    std::wstring& out_error) {
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path_buf[2048]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path_buf));

    if (!::WinHttpCrackUrl(url, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        out_error = L"Invalid HTTPS download URL";
        return false;
    }

    WinHttpHandle conn(::WinHttpConnect(session, host, uc.nPort, 0));
    if (!conn) {
        out_error = L"Failed to connect to download server";
        return false;
    }

    WinHttpHandle req(::WinHttpOpenRequest(
        conn.handle,
        L"GET",
        path_buf,
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE));
    if (!req) {
        out_error = L"Failed to open HTTP request";
        return false;
    }

    if (!::WinHttpSendRequest(req.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !::WinHttpReceiveResponse(req.handle, nullptr)) {
        const DWORD err = ::GetLastError();
        out_error = L"Network request failed (code " + std::to_wstring(err) + L")";
        return false;
    }

    DWORD status_code = 0;
    DWORD status_sz = sizeof(status_code);
    if (!::WinHttpQueryHeaders(
            req.handle,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_sz,
            WINHTTP_NO_HEADER_INDEX) ||
        status_code != 200) {
        out_error = L"Server returned HTTP " + std::to_wstring(status_code);
        return false;
    }

    uint64_t content_length = 0;
    wchar_t len_buf[64]{};
    DWORD len_sz = sizeof(len_buf);
    if (::WinHttpQueryHeaders(
            req.handle,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            len_buf,
            &len_sz,
            WINHTTP_NO_HEADER_INDEX)) {
        content_length = _wcstoui64(len_buf, nullptr, 10);
    }

    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        out_error = L"Failed to create local file";
        return false;
    }

    std::vector<char> buf(65536);
    uint64_t received = 0;
    for (;;) {
        if (cancel_requested.load(std::memory_order_acquire)) {
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            out_error = L"Download cancelled";
            return false;
        }

        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(req.handle, &avail)) {
            const DWORD err = ::GetLastError();
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            out_error = L"Connection interrupted (code " + std::to_wstring(err) + L")";
            return false;
        }
        if (avail == 0) {
            break;
        }

        const DWORD to_read = (std::min)(avail, static_cast<DWORD>(buf.size()));
        DWORD read_bytes = 0;
        if (!::WinHttpReadData(req.handle, buf.data(), to_read, &read_bytes)) {
            const DWORD err = ::GetLastError();
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            out_error = L"Download read error (code " + std::to_wstring(err) + L")";
            return false;
        }
        if (read_bytes == 0) {
            break;
        }

        ofs.write(buf.data(), static_cast<std::streamsize>(read_bytes));
        if (!ofs.good()) {
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            out_error = L"Disk write error";
            return false;
        }

        received += read_bytes;
        if (on_chunk) {
            on_chunk(received, content_length);
        }
    }

    ofs.flush();
    ofs.close();
    if (content_length > 0 && received < content_length) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        out_error = L"Incomplete download";
        return false;
    }
    return true;
}

} // namespace

OcrModelManager& OcrModelManager::Instance() {
    static OcrModelManager instance;
    return instance;
}

OcrModelManager::~OcrModelManager() {
    cancel_requested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

OcrModelPaths OcrModelManager::ResolvePaths() const {
    OcrModelPaths paths{};
    paths.root_dir = FileSystemUtils::ResolveDataRootDirectory() / L"ocr";
    paths.det_model = paths.root_dir / kPpOcrV5Specs[0].file_name;
    paths.rec_model = paths.root_dir / kPpOcrV5Specs[1].file_name;
    paths.dict_file = paths.root_dir / kPpOcrV5Specs[2].file_name;
    paths.custom_ort_dll = paths.root_dir / L"onnxruntime.dll";
    return paths;
}

bool OcrModelManager::ProbeRuntimeInProcess(const OcrModelPaths& paths) noexcept {
    try {
        std::error_code ec;
        if (!paths.custom_ort_dll.empty() &&
            std::filesystem::is_regular_file(paths.custom_ort_dll, ec)) {
            if (ProbeOrtDll(
                    paths.custom_ort_dll.c_str(),
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
                return true;
            }
        }
        return ProbeOrtDll(L"onnxruntime.dll", LOAD_LIBRARY_SEARCH_SYSTEM32);
    } catch (...) {
        return false;
    }
}

std::optional<bool> OcrModelManager::GetCachedRuntimeAvailable() const noexcept {
    const int cached = runtime_available_cache_.load(std::memory_order_acquire);
    if (cached < 0) {
        return std::nullopt;
    }
    return cached != 0;
}

bool OcrModelManager::IsRuntimeAvailable() const noexcept {
    const int cached = runtime_available_cache_.load(std::memory_order_acquire);
    if (cached >= 0) {
        return cached != 0;
    }

    bool ok = false;
    try {
        const OcrModelPaths paths = ResolvePaths();
        WorkerProcess worker;
        if (worker.Launch(L"--probe-ocr")) {
            worker::ByteWriter w;
            w.WriteWString(paths.custom_ort_dll.wstring());
            if (worker.SendFrame(worker::WorkerMessageType::ProbeOcrRequest, w.Data())) {
                worker.CloseWritePipe();
                worker::WorkerMessageType resp_type{};
                std::vector<uint8_t> resp_payload;
                if (worker.ReadFrameWithTimeout(resp_type, resp_payload, 4000u) &&
                    resp_type == worker::WorkerMessageType::ProbeOcrResponse) {
                    worker::ByteReader r(resp_payload);
                    uint8_t avail = 0;
                    if (r.ReadU8(avail)) {
                        ok = (avail != 0);
                    }
                }
            }
            (void)worker.WaitAndShutdown(1000u);
        }
    } catch (...) {
        ok = false;
    }

    runtime_available_cache_.store(ok ? 1 : 0, std::memory_order_release);
    return ok;
}

bool OcrModelManager::AreModelsInstalled() const noexcept {
    const OcrModelPaths paths = ResolvePaths();
    std::error_code ec;
    auto check_file = [&](const std::filesystem::path& p, uint64_t min_bytes) noexcept {
        return std::filesystem::is_regular_file(p, ec) &&
               std::filesystem::file_size(p, ec) >= min_bytes;
    };
    return check_file(paths.det_model, 1000000ULL) &&
           check_file(paths.rec_model, 4000000ULL) &&
           check_file(paths.dict_file, 10000ULL);
}

bool OcrModelManager::IsReady() const noexcept {
    return IsRuntimeAvailable() && AreModelsInstalled();
}

uint64_t OcrModelManager::QueryInstalledBytes() const noexcept {
    const OcrModelPaths paths = ResolvePaths();
    std::error_code ec;
    uint64_t total = 0;
    const std::filesystem::path files[3] = {paths.det_model, paths.rec_model, paths.dict_file};
    for (const auto& f : files) {
        if (std::filesystem::is_regular_file(f, ec)) {
            total += std::filesystem::file_size(f, ec);
        }
    }
    return total;
}

OcrDownloadSnapshot OcrModelManager::GetSnapshot() const {
    std::scoped_lock lock(mutex_);
    return snapshot_;
}

void OcrModelManager::SetProgressCallback(ProgressCallback cb) {
    std::scoped_lock lock(mutex_);
    callback_ = std::move(cb);
}

void OcrModelManager::PublishSnapshot(const OcrDownloadSnapshot& snap) {
    ProgressCallback cb;
    {
        std::scoped_lock lock(mutex_);
        snapshot_ = snap;
        cb = callback_;
    }
    if (cb) {
        cb(snap);
    }
}

bool OcrModelManager::StartDownload(ProgressCallback on_progress) {
    bool expected = false;
    if (!downloading_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        if (on_progress) {
            SetProgressCallback(std::move(on_progress));
        }
        return false;
    }

    if (worker_.joinable()) {
        worker_.join();
    }

    cancel_requested_.store(false, std::memory_order_release);
    if (on_progress) {
        SetProgressCallback(std::move(on_progress));
    }

    OcrDownloadSnapshot init{};
    init.state = OcrDownloadState::Downloading;
    init.current_file_index = 0;
    init.total_files = static_cast<uint32_t>(kPpOcrV5Specs.size());
    init.bytes_total = kTotalApproxBytes;
    init.progress = 0.01f;
    PublishSnapshot(init);

    worker_ = std::thread([this]() { RunDownloadWorker(); });
    return true;
}

void OcrModelManager::CancelDownload() {
    cancel_requested_.store(true, std::memory_order_release);
}

bool OcrModelManager::DeleteModels() noexcept {
    if (downloading_.load(std::memory_order_acquire)) {
        return false;
    }
    const OcrModelPaths paths = ResolvePaths();
    std::error_code ec;
    const std::filesystem::path files[3] = {paths.det_model, paths.rec_model, paths.dict_file};
    for (const auto& f : files) {
        std::filesystem::remove(f, ec);
        std::filesystem::remove(std::filesystem::path(f.wstring() + L".tmp"), ec);
    }
    OcrDownloadSnapshot snap{};
    snap.state = OcrDownloadState::Idle;
    PublishSnapshot(snap);
    return true;
}

void OcrModelManager::RunDownloadWorker() {
    struct FinishGuard {
        std::atomic<bool>& flag;
        ~FinishGuard() { flag.store(false, std::memory_order_release); }
    } guard{downloading_};

    if (!IsRuntimeAvailable()) {
        OcrDownloadSnapshot fail{};
        fail.state = OcrDownloadState::Failed;
        fail.error_message = L"System ONNX Runtime (onnxruntime.dll) is unavailable";
        PublishSnapshot(fail);
        return;
    }

    const OcrModelPaths paths = ResolvePaths();
    if (!FileSystemUtils::EnsureDirectoryExists(paths.root_dir)) {
        OcrDownloadSnapshot fail{};
        fail.state = OcrDownloadState::Failed;
        fail.error_message = L"Failed to create OCR model directory";
        PublishSnapshot(fail);
        return;
    }

    WinHttpHandle session;
    if (!OpenWinHttpSession(session)) {
        OcrDownloadSnapshot fail{};
        fail.state = OcrDownloadState::Failed;
        fail.error_message = L"Failed to initialize WinHTTP session";
        PublishSnapshot(fail);
        return;
    }

    uint64_t completed_bytes_base = 0;
    uint64_t est_total_bytes = kTotalApproxBytes;

    for (size_t i = 0; i < kPpOcrV5Specs.size(); ++i) {
        const auto& spec = kPpOcrV5Specs[i];
        const std::filesystem::path dst_path = paths.root_dir / spec.file_name;
        const std::filesystem::path tmp_path(dst_path.wstring() + L".tmp");

        if (cancel_requested_.load(std::memory_order_acquire)) {
            OcrDownloadSnapshot cancel_snap{};
            cancel_snap.state = OcrDownloadState::Cancelled;
            PublishSnapshot(cancel_snap);
            return;
        }

        // Reuse valid already-downloaded file (resume support).
        if (VerifyFileSha256(dst_path, spec.sha256_lower)) {
            std::error_code ec;
            const uint64_t fsz = std::filesystem::file_size(dst_path, ec);
            completed_bytes_base += (fsz > 0 ? fsz : spec.approx_bytes);
            OcrDownloadSnapshot snap{};
            snap.state = OcrDownloadState::Downloading;
            snap.current_file_index = static_cast<uint32_t>(i + 1);
            snap.total_files = static_cast<uint32_t>(kPpOcrV5Specs.size());
            snap.bytes_downloaded = completed_bytes_base;
            snap.bytes_total = (std::max)(est_total_bytes, completed_bytes_base);
            snap.progress = std::clamp(
                static_cast<float>(snap.bytes_downloaded) / static_cast<float>((std::max)(snap.bytes_total, 1ULL)),
                0.02f, 0.98f);
            snap.current_file_name = spec.file_name;
            PublishSnapshot(snap);
            continue;
        }

        std::wstring dl_err;
        bool verified_ok = false;
        const bool prefer_github = I18n::IsEnglish();
        const std::array<const wchar_t*, 3> urls = prefer_github
            ? std::array<const wchar_t*, 3>{spec.github_url, spec.modelscope_tag_url, spec.modelscope_master_url}
            : std::array<const wchar_t*, 3>{spec.modelscope_tag_url, spec.github_url, spec.modelscope_master_url};

        for (const wchar_t* candidate_url : urls) {
            if (!candidate_url || *candidate_url == L'\0') {
                continue;
            }
            dl_err.clear();
            uint64_t last_report_bytes = 0;
            const bool fetched = DownloadUrlToFile(
                session.handle,
                candidate_url,
                tmp_path,
                cancel_requested_,
                [&](uint64_t file_done, uint64_t file_total) {
                    if (file_done - last_report_bytes < 131072ULL && file_done != file_total) {
                        return;
                    }
                    last_report_bytes = file_done;
                    const uint64_t cur_done = completed_bytes_base + file_done;
                    const uint64_t cur_total = (std::max)(est_total_bytes, cur_done);
                    OcrDownloadSnapshot snap{};
                    snap.state = OcrDownloadState::Downloading;
                    snap.current_file_index = static_cast<uint32_t>(i + 1);
                    snap.total_files = static_cast<uint32_t>(kPpOcrV5Specs.size());
                    snap.bytes_downloaded = cur_done;
                    snap.bytes_total = cur_total;
                    snap.progress = std::clamp(
                        static_cast<float>(cur_done) / static_cast<float>((std::max)(cur_total, 1ULL)),
                        0.02f, 0.98f);
                    snap.current_file_name = spec.file_name;
                    PublishSnapshot(snap);
                },
                dl_err);
            if (!fetched) {
                if (cancel_requested_.load(std::memory_order_acquire)) {
                    break;
                }
                continue;
            }

            OcrDownloadSnapshot ver_snap{};
            ver_snap.state = OcrDownloadState::Verifying;
            ver_snap.current_file_index = static_cast<uint32_t>(i + 1);
            ver_snap.total_files = static_cast<uint32_t>(kPpOcrV5Specs.size());
            ver_snap.bytes_downloaded = completed_bytes_base + spec.approx_bytes;
            ver_snap.bytes_total = (std::max)(est_total_bytes, ver_snap.bytes_downloaded);
            ver_snap.progress = std::clamp(
                static_cast<float>(ver_snap.bytes_downloaded) / static_cast<float>((std::max)(ver_snap.bytes_total, 1ULL)),
                0.05f, 0.99f);
            ver_snap.current_file_name = spec.file_name;
            PublishSnapshot(ver_snap);

            if (VerifyFileSha256(tmp_path, spec.sha256_lower)) {
                verified_ok = true;
                break;
            }

            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            dl_err = L"SHA-256 verification failed";
            LS_LOG_WARN("OcrModelManager", "SHA-256 mismatch for {} from mirror, retrying fallback",
                FileSystemUtils::WideToUtf8(spec.file_name));
        }

        if (!verified_ok) {
            if (cancel_requested_.load(std::memory_order_acquire)) {
                OcrDownloadSnapshot cancel_snap{};
                cancel_snap.state = OcrDownloadState::Cancelled;
                PublishSnapshot(cancel_snap);
            } else {
                LS_LOG_WARN("OcrModelManager", "Failed to download {}: {}",
                    FileSystemUtils::WideToUtf8(spec.file_name),
                    FileSystemUtils::WideToUtf8(dl_err));
                OcrDownloadSnapshot fail{};
                fail.state = OcrDownloadState::Failed;
                fail.error_message = dl_err;
                PublishSnapshot(fail);
            }
            return;
        }

        if (!::MoveFileExW(
                tmp_path.c_str(),
                dst_path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            OcrDownloadSnapshot fail{};
            fail.state = OcrDownloadState::Failed;
            fail.error_message = L"Failed to finalize model file";
            PublishSnapshot(fail);
            return;
        }

        std::error_code ec;
        const uint64_t final_sz = std::filesystem::file_size(dst_path, ec);
        completed_bytes_base += (final_sz > 0 ? final_sz : spec.approx_bytes);
    }

    OcrDownloadSnapshot ready{};
    ready.state = OcrDownloadState::Ready;
    ready.current_file_index = static_cast<uint32_t>(kPpOcrV5Specs.size());
    ready.total_files = static_cast<uint32_t>(kPpOcrV5Specs.size());
    ready.bytes_downloaded = completed_bytes_base;
    ready.bytes_total = completed_bytes_base;
    ready.progress = 1.0f;
    PublishSnapshot(ready);
    LS_LOG_INFO("OcrModelManager", "PP-OCRv5 models ready ({} bytes)", completed_bytes_base);
}

} // namespace liteshell::os
