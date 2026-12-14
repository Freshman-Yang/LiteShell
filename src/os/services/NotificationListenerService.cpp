#include "os/pch.h"
#include "os/services/NotificationListenerService.h"
#include "os/system/ProcessLauncher.h"

#include <NotificationActivationCallback.h>
#include <propsys.h>
#include <roapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/Windows.UI.Notifications.Management.h>

#include <unordered_set>

namespace liteshell::os {

namespace {

constexpr DWORD kFallbackPollMsWithoutEvents = 1500;
constexpr DWORD kFallbackPollMsWithEvents = 5000;
constexpr uint64_t kShmSafetyReconcileMs = 60000ULL;
constexpr uint32_t kMaxDecodedLogoDim = 64;

struct WpnShmStamp {
    bool valid = false;
    std::array<uint8_t, 48> header{};
    bool operator==(const WpnShmStamp& other) const noexcept {
        return valid == other.valid && header == other.header;
    }
};

[[nodiscard]] std::wstring ResolveWpnShmPath() {
    PWSTR local_app_data = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) ||
        local_app_data == nullptr) {
        return {};
    }
    std::wstring path(local_app_data);
    ::CoTaskMemFree(local_app_data);
    path += L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db-shm";
    return path;
}

// Reads the 48-byte SQLite WAL-index header (iChange / mxFrame) from OS page cache
// without holding the handle open, avoiding COM/RPC GetNotificationsAsync wakeups when idle.
[[nodiscard]] WpnShmStamp ReadWpnShmStamp(const std::wstring& shm_path) noexcept {
    WpnShmStamp stamp{};
    if (shm_path.empty()) {
        return stamp;
    }
    HANDLE file = ::CreateFileW(
        shm_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return stamp;
    }
    DWORD bytes_read = 0;
    const BOOL ok = ::ReadFile(
        file,
        stamp.header.data(),
        static_cast<DWORD>(stamp.header.size()),
        &bytes_read,
        nullptr);
    ::CloseHandle(file);
    if (ok != FALSE && bytes_read == stamp.header.size()) {
        stamp.valid = true;
    }
    return stamp;
}

[[nodiscard]] uint64_t ComputeFnv1a64(const uint8_t* data, size_t size) noexcept {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view text) {
    size_t start = 0;
    while (start < text.size() && std::iswspace(text[start]) != 0) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && std::iswspace(text[end - 1]) != 0) {
        --end;
    }
    return std::wstring(text.substr(start, end - start));
}

[[nodiscard]] DecodedIconBitmap DecodeStreamBytesToPbgra(
    IWICImagingFactory* wic_factory,
    const std::vector<uint8_t>& encoded_bytes) noexcept {
    DecodedIconBitmap out{};
    if (wic_factory == nullptr || encoded_bytes.empty()) {
        return out;
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic_factory->CreateStream(&stream)) || !stream) {
        return out;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(encoded_bytes.data()),
            static_cast<DWORD>(encoded_bytes.size())))) {
        return out;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        !decoder) {
        return out;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return out;
    }

    UINT src_w = 0;
    UINT src_h = 0;
    if (FAILED(frame->GetSize(&src_w, &src_h)) || src_w == 0 || src_h == 0) {
        return out;
    }

    Microsoft::WRL::ComPtr<IWICBitmapSource> source = frame;
    UINT dst_w = src_w;
    UINT dst_h = src_h;
    if (src_w > kMaxDecodedLogoDim || src_h > kMaxDecodedLogoDim) {
        const double scale = (std::min)(
            static_cast<double>(kMaxDecodedLogoDim) / static_cast<double>(src_w),
            static_cast<double>(kMaxDecodedLogoDim) / static_cast<double>(src_h));
        dst_w = (std::max)(1u, static_cast<UINT>(std::lround(src_w * scale)));
        dst_h = (std::max)(1u, static_cast<UINT>(std::lround(src_h * scale)));
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic_factory->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(
                frame.Get(), dst_w, dst_h, WICBitmapInterpolationModeFant))) {
            source = scaler;
        } else {
            dst_w = src_w;
            dst_h = src_h;
        }
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_factory->CreateFormatConverter(&converter)) || !converter) {
        return out;
    }
    if (FAILED(converter->Initialize(
            source.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeMedianCut))) {
        return out;
    }

    const size_t stride = static_cast<size_t>(dst_w) * 4u;
    const size_t total_bytes = stride * static_cast<size_t>(dst_h);
    if (total_bytes == 0 || total_bytes > 4u * 1024u * 1024u) {
        return out;
    }

    std::vector<uint8_t> pixels(total_bytes);
    if (FAILED(converter->CopyPixels(
            nullptr,
            static_cast<UINT>(stride),
            static_cast<UINT>(total_bytes),
            pixels.data()))) {
        return out;
    }

    out.width = static_cast<int32_t>(dst_w);
    out.height = static_cast<int32_t>(dst_h);
    out.pixel_hash = ComputeFnv1a64(pixels.data(), pixels.size());
    out.premultiplied_bgra = std::move(pixels);
    return out;
}

[[nodiscard]] DecodedIconBitmap ExtractAppLogoBitmap(
    IWICImagingFactory* wic_factory,
    const winrt::Windows::ApplicationModel::AppInfo& app_info) noexcept {
    if (wic_factory == nullptr || !app_info) {
        return {};
    }
    try {
        auto display_info = app_info.DisplayInfo();
        if (!display_info) {
            return {};
        }
        auto logo_ref = display_info.GetLogo(winrt::Windows::Foundation::Size{48.0f, 48.0f});
        if (!logo_ref) {
            return {};
        }
        auto stream = logo_ref.OpenReadAsync().get();
        if (!stream) {
            return {};
        }
        const uint64_t size64 = stream.Size();
        if (size64 == 0 || size64 > 2u * 1024u * 1024u) {
            return {};
        }
        const uint32_t size32 = static_cast<uint32_t>(size64);
        winrt::Windows::Storage::Streams::DataReader reader(stream);
        const uint32_t loaded = reader.LoadAsync(size32).get();
        if (loaded == 0) {
            return {};
        }
        std::vector<uint8_t> encoded(loaded);
        reader.ReadBytes(encoded);
        reader.Close();
        stream.Close();
        return DecodeStreamBytesToPbgra(wic_factory, encoded);
    } catch (...) {
        return {};
    }
}

[[nodiscard]] bool ExtractToastPayload(
    IWICImagingFactory* wic_factory,
    const winrt::Windows::UI::Notifications::UserNotification& user_notif,
    SystemToastNotification& out) noexcept {
    try {
        out = SystemToastNotification{};
        out.id = user_notif.Id();

        try {
            const auto dt = user_notif.CreationTime();
            const int64_t ticks = dt.time_since_epoch().count();
            if (ticks > 0) {
                out.created_filetime = static_cast<uint64_t>(ticks);
            }
        } catch (...) {
        }
        if (out.created_filetime == 0) {
            FILETIME ft{};
            ::GetSystemTimeAsFileTime(&ft);
            ULARGE_INTEGER uli{};
            uli.LowPart = ft.dwLowDateTime;
            uli.HighPart = ft.dwHighDateTime;
            out.created_filetime = uli.QuadPart;
        }

        winrt::Windows::ApplicationModel::AppInfo app_info{nullptr};
        try {
            app_info = user_notif.AppInfo();
            if (app_info) {
                out.app_id = TrimWhitespace(app_info.AppUserModelId().c_str());
                if (auto disp = app_info.DisplayInfo()) {
                    out.app_name = TrimWhitespace(disp.DisplayName().c_str());
                }
            }
        } catch (...) {
        }

        if (out.app_name.empty()) {
            out.app_name = out.app_id;
        }
        if (out.app_id.empty()) {
            out.app_id = out.app_name;
        }

        auto notif = user_notif.Notification();
        if (!notif) {
            return false;
        }
        auto visual = notif.Visual();
        if (!visual) {
            return false;
        }

        winrt::Windows::UI::Notifications::NotificationBinding binding{nullptr};
        binding = visual.GetBinding(
            winrt::Windows::UI::Notifications::KnownNotificationBindings::ToastGeneric());
        if (!binding) {
            auto bindings = visual.Bindings();
            if (bindings && bindings.Size() > 0) {
                binding = bindings.GetAt(0);
            }
        }

        if (binding) {
            auto texts = binding.GetTextElements();
            std::vector<std::wstring> lines;
            if (texts) {
                lines.reserve(texts.Size());
                for (uint32_t i = 0; i < texts.Size(); ++i) {
                    std::wstring line = TrimWhitespace(texts.GetAt(i).Text().c_str());
                    if (!line.empty()) {
                        lines.push_back(std::move(line));
                    }
                }
            }
            if (!lines.empty()) {
                out.title = std::move(lines[0]);
                for (size_t i = 1; i < lines.size(); ++i) {
                    if (!out.body.empty()) {
                        out.body += L"\n";
                    }
                    out.body += lines[i];
                }
            }
        }

        if (out.title.empty() && out.body.empty()) {
            return false;
        }

        if (app_info) {
            out.app_icon = ExtractAppLogoBitmap(wic_factory, app_info);
        }
        return true;
    } catch (...) {
        return false;
    }
}

// ----------------------------------------------------------------------------
// Lightweight Read-Only WPN SQLite Payload Reader (winsqlite3.dll)
// Extracts <toast launch="..." activationType="..."> & authoritative PrimaryId
// without holding open WAL locks or introducing third-party dependencies.
// ----------------------------------------------------------------------------

[[nodiscard]] std::wstring Utf8ToWideLocal(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const int written = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<size_t>(written));
    return out;
}

[[nodiscard]] std::string WideToUtf8Local(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    const int written = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<size_t>(written));
    return out;
}

[[nodiscard]] std::wstring ToLowerWideLocal(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] bool EqualsAsciiI(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EqualsWideI(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool StartsWithWideI(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    return EqualsWideI(text.substr(0, prefix.size()), prefix);
}

void AppendUtf8CodePoint(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return;
    }
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

[[nodiscard]] std::string UnescapeXmlUtf8(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '&') {
            const size_t semi = src.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 10) {
                const std::string_view ent = src.substr(i + 1, semi - i - 1);
                if (ent == "amp") {
                    out.push_back('&');
                    i = semi;
                    continue;
                }
                if (ent == "lt") {
                    out.push_back('<');
                    i = semi;
                    continue;
                }
                if (ent == "gt") {
                    out.push_back('>');
                    i = semi;
                    continue;
                }
                if (ent == "quot") {
                    out.push_back('"');
                    i = semi;
                    continue;
                }
                if (ent == "apos") {
                    out.push_back('\'');
                    i = semi;
                    continue;
                }
                if (ent.size() >= 2 && ent[0] == '#') {
                    uint32_t cp = 0;
                    bool valid = false;
                    if (ent.size() >= 3 && (ent[1] == 'x' || ent[1] == 'X')) {
                        valid = true;
                        for (size_t k = 2; k < ent.size(); ++k) {
                            const char c = ent[k];
                            uint32_t d = 0;
                            if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
                            else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
                            else { valid = false; break; }
                            cp = (cp << 4) | d;
                        }
                    } else {
                        valid = true;
                        for (size_t k = 1; k < ent.size(); ++k) {
                            const char c = ent[k];
                            if (c < '0' || c > '9') { valid = false; break; }
                            cp = cp * 10u + static_cast<uint32_t>(c - '0');
                        }
                    }
                    if (valid && cp > 0 && cp <= 0x10FFFFu) {
                        AppendUtf8CodePoint(out, cp);
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(src[i]);
    }
    return out;
}

void ParseToastRootAttributes(
    std::string_view xml,
    std::wstring& out_launch,
    std::wstring& out_activation_type) {
    if (xml.size() >= 3 &&
        static_cast<unsigned char>(xml[0]) == 0xEF &&
        static_cast<unsigned char>(xml[1]) == 0xBB &&
        static_cast<unsigned char>(xml[2]) == 0xBF) {
        xml.remove_prefix(3);
    }

    size_t pos = 0;
    size_t attr_start = std::string_view::npos;
    while (pos < xml.size()) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos || lt + 1 >= xml.size()) {
            return;
        }
        if (xml.compare(lt, 4, "<!--") == 0) {
            const size_t end = xml.find("-->", lt + 4);
            if (end == std::string_view::npos) {
                return;
            }
            pos = end + 3;
            continue;
        }
        if (xml[lt + 1] == '?' || xml[lt + 1] == '!') {
            const size_t end = xml.find('>', lt + 2);
            if (end == std::string_view::npos) {
                return;
            }
            pos = end + 1;
            continue;
        }
        if (lt + 6 <= xml.size() && EqualsAsciiI(xml.substr(lt + 1, 5), "toast")) {
            const size_t after = lt + 6;
            if (after == xml.size() ||
                xml[after] == ' ' || xml[after] == '\t' ||
                xml[after] == '\r' || xml[after] == '\n' ||
                xml[after] == '>' || xml[after] == '/') {
                attr_start = after;
                break;
            }
        }
        return; // Root element is not <toast>
    }

    if (attr_start == std::string_view::npos) {
        return;
    }

    size_t i = attr_start;
    while (i < xml.size()) {
        while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
            ++i;
        }
        if (i >= xml.size() || xml[i] == '>' || xml[i] == '/') {
            break;
        }

        const size_t name_start = i;
        while (i < xml.size() &&
               xml[i] != '=' && xml[i] != '>' && xml[i] != '/' &&
               xml[i] != ' ' && xml[i] != '\t' && xml[i] != '\r' && xml[i] != '\n') {
            ++i;
        }
        const std::string_view attr_name = xml.substr(name_start, i - name_start);

        while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
            ++i;
        }
        if (i >= xml.size() || xml[i] != '=') {
            break;
        }
        ++i;
        while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
            ++i;
        }
        if (i >= xml.size() || (xml[i] != '"' && xml[i] != '\'')) {
            break;
        }
        const char quote = xml[i++];
        const size_t val_start = i;
        const size_t val_end = xml.find(quote, val_start);
        if (val_end == std::string_view::npos) {
            break;
        }
        const std::string_view raw_val = xml.substr(val_start, val_end - val_start);
        i = val_end + 1;

        if (EqualsAsciiI(attr_name, "launch")) {
            out_launch = Utf8ToWideLocal(UnescapeXmlUtf8(raw_val));
        } else if (EqualsAsciiI(attr_name, "activationType")) {
            out_activation_type = Utf8ToWideLocal(UnescapeXmlUtf8(raw_val));
        }
    }
}

void ParseToastAudioAttributes(
    std::string_view xml,
    bool& out_silent,
    std::wstring& out_src) {
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos || lt + 1 >= xml.size()) {
            return;
        }
        if (xml.compare(lt, 4, "<!--") == 0) {
            const size_t end = xml.find("-->", lt + 4);
            if (end == std::string_view::npos) {
                return;
            }
            pos = end + 3;
            continue;
        }
        if (lt + 6 <= xml.size() && EqualsAsciiI(xml.substr(lt + 1, 5), "audio")) {
            const size_t after = lt + 6;
            if (after == xml.size() ||
                xml[after] == ' ' || xml[after] == '\t' ||
                xml[after] == '\r' || xml[after] == '\n' ||
                xml[after] == '>' || xml[after] == '/') {
                size_t i = after;
                while (i < xml.size()) {
                    while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
                        ++i;
                    }
                    if (i >= xml.size() || xml[i] == '>' || xml[i] == '/') {
                        return;
                    }
                    const size_t name_start = i;
                    while (i < xml.size() &&
                           xml[i] != '=' && xml[i] != '>' && xml[i] != '/' &&
                           xml[i] != ' ' && xml[i] != '\t' && xml[i] != '\r' && xml[i] != '\n') {
                        ++i;
                    }
                    const std::string_view attr_name = xml.substr(name_start, i - name_start);
                    while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
                        ++i;
                    }
                    if (i >= xml.size() || xml[i] != '=') {
                        return;
                    }
                    ++i;
                    while (i < xml.size() && (xml[i] == ' ' || xml[i] == '\t' || xml[i] == '\r' || xml[i] == '\n')) {
                        ++i;
                    }
                    if (i >= xml.size() || (xml[i] != '"' && xml[i] != '\'')) {
                        return;
                    }
                    const char quote = xml[i++];
                    const size_t val_start = i;
                    const size_t val_end = xml.find(quote, val_start);
                    if (val_end == std::string_view::npos) {
                        return;
                    }
                    const std::string_view raw_val = xml.substr(val_start, val_end - val_start);
                    i = val_end + 1;

                    if (EqualsAsciiI(attr_name, "silent")) {
                        out_silent = EqualsAsciiI(raw_val, "true") || raw_val == "1";
                    } else if (EqualsAsciiI(attr_name, "src")) {
                        out_src = Utf8ToWideLocal(UnescapeXmlUtf8(raw_val));
                    }
                }
                return;
            }
        }
        pos = lt + 1;
    }
}

class WpnPayloadReader {
public:
    WpnPayloadReader() = default;
    ~WpnPayloadReader() noexcept {
        if (dll_ != nullptr) {
            ::FreeLibrary(dll_);
            dll_ = nullptr;
        }
    }

    WpnPayloadReader(const WpnPayloadReader&) = delete;
    WpnPayloadReader& operator=(const WpnPayloadReader&) = delete;

    void QueryToastMetadata(
        uint32_t notification_id,
        std::wstring& out_launch,
        std::wstring& out_activation_type,
        std::wstring& out_primary_id,
        bool& out_audio_silent,
        std::wstring& out_audio_src) noexcept {
        if (notification_id == 0 || !EnsureLoaded()) {
            return;
        }

        sqlite3* db = nullptr;
        if (fn_open_v2_(db_path_utf8_.c_str(), &db, kSqliteOpenReadOnly, nullptr) != kSqliteOk ||
            db == nullptr) {
            if (db != nullptr) {
                CloseDb(db);
            }
            return;
        }

        if (fn_busy_timeout_ != nullptr) {
            (void)fn_busy_timeout_(db, 50);
        }

        static constexpr char kSql[] =
            "SELECT n.Payload, h.PrimaryId "
            "FROM Notification n "
            "LEFT JOIN NotificationHandler h ON n.HandlerId = h.RecordId "
            "WHERE n.Id = ?1 LIMIT 1";

        sqlite3_stmt* stmt = nullptr;
        if (fn_prepare_v2_(db, kSql, -1, &stmt, nullptr) == kSqliteOk && stmt != nullptr) {
            try {
                if (fn_bind_int64_(stmt, 1, static_cast<int64_t>(notification_id)) == kSqliteOk &&
                    fn_step_(stmt) == kSqliteRow) {
                    const void* payload_ptr = fn_column_blob_(stmt, 0);
                    const int payload_len = fn_column_bytes_(stmt, 0);
                    if (payload_ptr != nullptr && payload_len > 0 && payload_len <= 262144) {
                        const std::string_view xml_sv(
                            static_cast<const char*>(payload_ptr),
                            static_cast<size_t>(payload_len));
                        ParseToastRootAttributes(
                            xml_sv,
                            out_launch,
                            out_activation_type);
                        ParseToastAudioAttributes(
                            xml_sv,
                            out_audio_silent,
                            out_audio_src);
                    }

                    const unsigned char* primary_ptr = fn_column_text_(stmt, 1);
                    const int primary_len = fn_column_bytes_(stmt, 1);
                    if (primary_ptr != nullptr && primary_len > 0 && primary_len <= 1024) {
                        out_primary_id = Utf8ToWideLocal(std::string_view(
                            reinterpret_cast<const char*>(primary_ptr),
                            static_cast<size_t>(primary_len)));
                    }
                }
            } catch (...) {
            }
            (void)fn_finalize_(stmt);
        }

        CloseDb(db);
    }

private:
    struct sqlite3;
    struct sqlite3_stmt;

    static constexpr int kSqliteOk = 0;
    static constexpr int kSqliteRow = 100;
    static constexpr int kSqliteOpenReadOnly = 0x00000001;

    using FnOpenV2 = int (*)(const char*, sqlite3**, int, const char*);
    using FnBusyTimeout = int (*)(sqlite3*, int);
    using FnPrepareV2 = int (*)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    using FnBindInt64 = int (*)(sqlite3_stmt*, int, int64_t);
    using FnStep = int (*)(sqlite3_stmt*);
    using FnColumnBlob = const void* (*)(sqlite3_stmt*, int);
    using FnColumnText = const unsigned char* (*)(sqlite3_stmt*, int);
    using FnColumnBytes = int (*)(sqlite3_stmt*, int);
    using FnFinalize = int (*)(sqlite3_stmt*);
    using FnClose = int (*)(sqlite3*);

    void CloseDb(sqlite3* db) noexcept {
        if (fn_close_v2_ != nullptr) {
            (void)fn_close_v2_(db);
        } else if (fn_close_ != nullptr) {
            (void)fn_close_(db);
        }
    }

    bool EnsureLoaded() noexcept {
        if (initialized_) {
            return ready_;
        }
        initialized_ = true;

        PWSTR local_app_data = nullptr;
        if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) ||
            local_app_data == nullptr) {
            return false;
        }
        std::wstring db_path(local_app_data);
        ::CoTaskMemFree(local_app_data);
        db_path += L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
        db_path_utf8_ = WideToUtf8Local(db_path);
        if (db_path_utf8_.empty()) {
            return false;
        }

        dll_ = ::LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dll_ == nullptr) {
            return false;
        }

        fn_open_v2_ = reinterpret_cast<FnOpenV2>(::GetProcAddress(dll_, "sqlite3_open_v2"));
        fn_busy_timeout_ = reinterpret_cast<FnBusyTimeout>(::GetProcAddress(dll_, "sqlite3_busy_timeout"));
        fn_prepare_v2_ = reinterpret_cast<FnPrepareV2>(::GetProcAddress(dll_, "sqlite3_prepare_v2"));
        fn_bind_int64_ = reinterpret_cast<FnBindInt64>(::GetProcAddress(dll_, "sqlite3_bind_int64"));
        fn_step_ = reinterpret_cast<FnStep>(::GetProcAddress(dll_, "sqlite3_step"));
        fn_column_blob_ = reinterpret_cast<FnColumnBlob>(::GetProcAddress(dll_, "sqlite3_column_blob"));
        fn_column_text_ = reinterpret_cast<FnColumnText>(::GetProcAddress(dll_, "sqlite3_column_text"));
        fn_column_bytes_ = reinterpret_cast<FnColumnBytes>(::GetProcAddress(dll_, "sqlite3_column_bytes"));
        fn_finalize_ = reinterpret_cast<FnFinalize>(::GetProcAddress(dll_, "sqlite3_finalize"));
        fn_close_v2_ = reinterpret_cast<FnClose>(::GetProcAddress(dll_, "sqlite3_close_v2"));
        fn_close_ = reinterpret_cast<FnClose>(::GetProcAddress(dll_, "sqlite3_close"));

        ready_ = (fn_open_v2_ != nullptr && fn_prepare_v2_ != nullptr &&
                  fn_bind_int64_ != nullptr && fn_step_ != nullptr &&
                  fn_column_blob_ != nullptr && fn_column_text_ != nullptr &&
                  fn_column_bytes_ != nullptr && fn_finalize_ != nullptr &&
                  (fn_close_v2_ != nullptr || fn_close_ != nullptr));
        if (!ready_) {
            ::FreeLibrary(dll_);
            dll_ = nullptr;
        }
        return ready_;
    }

    bool initialized_ = false;
    bool ready_ = false;
    HMODULE dll_ = nullptr;
    std::string db_path_utf8_;
    FnOpenV2 fn_open_v2_ = nullptr;
    FnBusyTimeout fn_busy_timeout_ = nullptr;
    FnPrepareV2 fn_prepare_v2_ = nullptr;
    FnBindInt64 fn_bind_int64_ = nullptr;
    FnStep fn_step_ = nullptr;
    FnColumnBlob fn_column_blob_ = nullptr;
    FnColumnText fn_column_text_ = nullptr;
    FnColumnBytes fn_column_bytes_ = nullptr;
    FnFinalize fn_finalize_ = nullptr;
    FnClose fn_close_v2_ = nullptr;
    FnClose fn_close_ = nullptr;
};

// ----------------------------------------------------------------------------
// WinRT Toast Click Activation Helpers
// ----------------------------------------------------------------------------

constexpr PROPERTYKEY kPkeyAppUserModelId = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    5};

constexpr PROPERTYKEY kPkeyAppUserModelToastActivatorClsid = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    26};

[[nodiscard]] bool TryReadCustomActivatorAtKey(
    HKEY root,
    const std::wstring& aumid_variant,
    CLSID& out_clsid) noexcept {
    if (aumid_variant.empty()) {
        return false;
    }
    std::wstring subkey = L"Software\\Classes\\AppUserModelId\\";
    subkey += aumid_variant;

    wchar_t buf[128]{};
    DWORD cb = sizeof(buf);
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey.c_str(),
        L"CustomActivator",
        RRF_RT_REG_SZ,
        nullptr,
        buf,
        &cb);
    if (st != ERROR_SUCCESS || buf[0] == L'\0') {
        return false;
    }
    return SUCCEEDED(::CLSIDFromString(buf, &out_clsid)) && out_clsid != GUID_NULL;
}

[[nodiscard]] bool TryResolveToastActivatorFromRegistry(
    HKEY root,
    const std::wstring& aumid,
    CLSID& out_clsid) noexcept {
    if (TryReadCustomActivatorAtKey(root, aumid, out_clsid)) {
        return true;
    }
    if (aumid.find(L'\\') != std::wstring::npos) {
        std::wstring fwd = aumid;
        std::replace(fwd.begin(), fwd.end(), L'\\', L'/');
        if (TryReadCustomActivatorAtKey(root, fwd, out_clsid)) {
            return true;
        }
    }
    if (aumid.find(L'/') != std::wstring::npos) {
        std::wstring back = aumid;
        std::replace(back.begin(), back.end(), L'/', L'\\');
        if (TryReadCustomActivatorAtKey(root, back, out_clsid)) {
            return true;
        }
    }
    return false;
}

bool ScanStartMenuDirForAumid(
    const std::wstring& dir,
    int depth,
    const std::wstring& target_aumid,
    CLSID& out_clsid,
    std::wstring& out_lnk_path) {
    if (depth > 4 || dir.empty()) {
        return false;
    }
    std::wstring pattern = dir;
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern.push_back(L'\\');
    }
    pattern += L"*";

    WIN32_FIND_DATAW ffd{};
    HANDLE hfind = ::FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &ffd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hfind == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool found = false;
    do {
        const std::wstring_view name(ffd.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }

        std::wstring full = dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') {
            full.push_back(L'\\');
        }
        full.append(name);

        if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                if (ScanStartMenuDirForAumid(full, depth + 1, target_aumid, out_clsid, out_lnk_path)) {
                    found = true;
                    break;
                }
            }
            continue;
        }

        if (name.size() <= 4 || !EqualsWideI(name.substr(name.size() - 4), L".lnk")) {
            continue;
        }

        Microsoft::WRL::ComPtr<IPropertyStore> store;
        if (FAILED(::SHGetPropertyStoreFromParsingName(
                full.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))) ||
            !store) {
            continue;
        }

        PROPVARIANT pv_id;
        ::PropVariantInit(&pv_id);
        bool id_matched = false;
        if (SUCCEEDED(store->GetValue(kPkeyAppUserModelId, &pv_id))) {
            if (pv_id.vt == VT_LPWSTR && pv_id.pwszVal != nullptr) {
                id_matched = EqualsWideI(pv_id.pwszVal, target_aumid);
            }
            ::PropVariantClear(&pv_id);
        }
        if (!id_matched) {
            continue;
        }

        out_lnk_path = full;
        PROPVARIANT pv_clsid;
        ::PropVariantInit(&pv_clsid);
        if (SUCCEEDED(store->GetValue(kPkeyAppUserModelToastActivatorClsid, &pv_clsid))) {
            if (pv_clsid.vt == VT_CLSID && pv_clsid.puuid != nullptr) {
                out_clsid = *pv_clsid.puuid;
            } else if (pv_clsid.vt == VT_LPWSTR && pv_clsid.pwszVal != nullptr) {
                (void)::CLSIDFromString(pv_clsid.pwszVal, &out_clsid);
            }
            ::PropVariantClear(&pv_clsid);
        }
        found = true;
        break;
    } while (::FindNextFileW(hfind, &ffd) != FALSE);

    ::FindClose(hfind);
    return found;
}

void ResolveStartMenuShortcutForAumid(
    const std::wstring& target_aumid,
    CLSID& out_clsid,
    std::wstring& out_lnk_path) {
    const KNOWNFOLDERID roots[2] = {FOLDERID_Programs, FOLDERID_CommonPrograms};
    for (const KNOWNFOLDERID& folder_id : roots) {
        PWSTR path = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(folder_id, 0, nullptr, &path)) && path != nullptr) {
            const std::wstring root_dir(path);
            ::CoTaskMemFree(path);
            if (ScanStartMenuDirForAumid(root_dir, 0, target_aumid, out_clsid, out_lnk_path)) {
                return;
            }
        }
    }
}

void BringWindowToForegroundReliable(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    DWORD target_pid = 0;
    (void)::GetWindowThreadProcessId(hwnd, &target_pid);
    if (target_pid != 0) {
        (void)::AllowSetForegroundWindow(target_pid);
    }

    if (::IsIconic(hwnd) != FALSE) {
        ::SwitchToThisWindow(hwnd, TRUE);
        return;
    }

    // Cross-thread SetForegroundWindow posts QEVENT_ACTIVATE asynchronously, so trust a TRUE
    // return from Win32k instead of polling GetForegroundWindow() synchronously and falling into
    // AttachThreadInput.
    if (::SetForegroundWindow(hwnd) != FALSE) {
        return;
    }

    // Last-resort async shell switch + single-pair AttachThreadInput (never attach target_tid
    // into a 3-thread PQ chain, and restore cursor via WM_SETCURSOR after detach).
    const HWND fg_hwnd = ::GetForegroundWindow();
    const DWORD fg_tid = (fg_hwnd != nullptr) ? ::GetWindowThreadProcessId(fg_hwnd, nullptr) : 0;
    const DWORD cur_tid = ::GetCurrentThreadId();

    bool attached_fg = false;
    if (fg_tid != 0 && fg_tid != cur_tid && fg_hwnd != nullptr && !::IsHungAppWindow(fg_hwnd)) {
        DWORD_PTR probe = 0;
        if (::SendMessageTimeoutW(
                fg_hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 50, &probe) != 0) {
            attached_fg = (::AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
        }
    }

    if (::SetForegroundWindow(hwnd) == FALSE) {
        ::SwitchToThisWindow(hwnd, TRUE);
    }

    if (attached_fg) {
        (void)::AttachThreadInput(cur_tid, fg_tid, FALSE);
        if (fg_hwnd != nullptr && ::IsWindow(fg_hwnd)) {
            (void)::PostMessageW(
                fg_hwnd,
                WM_SETCURSOR,
                reinterpret_cast<WPARAM>(fg_hwnd),
                MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        }
    }
}

[[nodiscard]] std::wstring ExtractExeStemLowerLocal(const std::wstring& full_path) {
    if (full_path.empty()) {
        return {};
    }
    const size_t slash = full_path.find_last_of(L"\\/");
    std::wstring_view name = (slash == std::wstring::npos)
        ? std::wstring_view(full_path)
        : std::wstring_view(full_path).substr(slash + 1);
    const size_t dot = name.rfind(L'.');
    if (dot != std::wstring_view::npos) {
        name = name.substr(0, dot);
    }
    return ToLowerWideLocal(name);
}

[[nodiscard]] std::wstring QueryProcessImagePathLocal(DWORD pid) {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring path;
    if (::QueryFullProcessImageNameW(proc, 0, buf, &len) != FALSE && len > 0) {
        path.assign(buf, len);
    }
    ::CloseHandle(proc);
    return path;
}

[[nodiscard]] bool TryActivateExistingAppWindow(
    std::wstring_view app_id,
    std::wstring_view app_name) noexcept {
    if (app_id.empty() && app_name.empty()) {
        return false;
    }

    const std::wstring id_low = ToLowerWideLocal(app_id);
    const std::wstring name_low = ToLowerWideLocal(app_name);
    if (id_low.rfind(L"windows.systemtoast.", 0) == 0) {
        return false;
    }

    struct SearchCtx {
        const std::wstring* id_low;
        const std::wstring* name_low;
        HWND best_hwnd = nullptr;
    } search{&id_low, &name_low, nullptr};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* ctx = reinterpret_cast<SearchCtx*>(lp);
            if (!::IsWindowVisible(hwnd) || ::GetWindow(hwnd, GW_OWNER) != nullptr) {
                return TRUE;
            }
            const LONG_PTR ex = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) != 0) {
                return TRUE;
            }
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == ::GetCurrentProcessId()) {
                return TRUE;
            }

            const std::wstring stem = ExtractExeStemLowerLocal(QueryProcessImagePathLocal(pid));
            if (stem.size() >= 2) {
                if ((!ctx->id_low->empty() &&
                     (stem == *ctx->id_low || ctx->id_low->find(stem) != std::wstring::npos)) ||
                    (!ctx->name_low->empty() &&
                     (stem == *ctx->name_low || ctx->name_low->find(stem) != std::wstring::npos))) {
                    ctx->best_hwnd = hwnd;
                    return FALSE;
                }
            }

            wchar_t title[128]{};
            const int tlen = ::GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
            if (tlen > 0 && ctx->name_low->size() >= 2) {
                const std::wstring title_low = ToLowerWideLocal(std::wstring_view(title, tlen));
                if (title_low.find(*ctx->name_low) != std::wstring::npos) {
                    ctx->best_hwnd = hwnd;
                    return FALSE;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));

    if (search.best_hwnd != nullptr && ::IsWindow(search.best_hwnd)) {
        BringWindowToForegroundReliable(search.best_hwnd);
        return true;
    }
    return false;
}

void ActivateToastSync(const ToastActivationRequest& req) noexcept {
    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_inited = SUCCEEDED(com_hr);

    auto cleanup = [&]() noexcept {
        if (com_inited) {
            ::CoUninitialize();
        }
    };

    try {
        (void)::AllowSetForegroundWindow(ASFW_ANY);

        // 1. Protocol activation (<toast activationType="protocol" launch="https://..." / "ms-settings:...">)
        if (EqualsWideI(req.activation_type, L"protocol") && !req.launch_args.empty()) {
            LaunchRequest lr{};
            lr.target = req.launch_args;
            lr.kind = LaunchTargetKind::UriScheme;
            if (ProcessLauncher::LaunchSync(lr).IsOk()) {
                cleanup();
                return;
            }
        }

        // 2. Documented COM INotificationActivationCallback (CustomActivator / Start Menu .lnk)
        CLSID activator_clsid = GUID_NULL;
        std::wstring matched_lnk_path;
        const bool has_aumid = !req.app_id.empty();
        const bool is_system_toast = StartsWithWideI(req.app_id, L"windows.systemtoast.");
        const bool is_legacy_tray_aumid = StartsWithWideI(req.app_id, L"notifyicongeneratedaumid_");
        const bool looks_like_packaged = has_aumid && (req.app_id.find(L'!') != std::wstring::npos);

        if (has_aumid && !is_legacy_tray_aumid) {
            if (!TryResolveToastActivatorFromRegistry(HKEY_CURRENT_USER, req.app_id, activator_clsid) &&
                !TryResolveToastActivatorFromRegistry(HKEY_LOCAL_MACHINE, req.app_id, activator_clsid) &&
                !looks_like_packaged && !is_system_toast) {
                ResolveStartMenuShortcutForAumid(req.app_id, activator_clsid, matched_lnk_path);
            }
        }

        if (activator_clsid != GUID_NULL) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
            Microsoft::WRL::ComPtr<INotificationActivationCallback> callback;
            const HRESULT create_hr = ::CoCreateInstance(
                activator_clsid,
                nullptr,
                CLSCTX_LOCAL_SERVER,
                IID_PPV_ARGS(&callback));
            if (SUCCEEDED(create_hr) && callback) {
                const HRESULT act_hr = callback->Activate(
                    req.app_id.c_str(),
                    req.launch_args.c_str(),
                    nullptr,
                    0);
                if (SUCCEEDED(act_hr)) {
                    cleanup();
                    return;
                }
            }
        }

        // 3. Packaged UWP / MSIX activation via IApplicationActivationManager
        if (looks_like_packaged && !is_system_toast) {
            LaunchRequest lr{};
            lr.target = req.app_id;
            lr.arguments = req.launch_args;
            lr.kind = LaunchTargetKind::UwpApp;
            if (ProcessLauncher::LaunchSync(lr).IsOk()) {
                cleanup();
                return;
            }
        }

        // 4. Fallback: focus an existing visible top-level window of the app
        if (TryActivateExistingAppWindow(req.app_id, req.app_name)) {
            cleanup();
            return;
        }

        // 5. Fallback: launch matched Start Menu shortcut if app is not currently showing a window
        if (!matched_lnk_path.empty()) {
            LaunchRequest lr{};
            lr.target = matched_lnk_path;
            lr.kind = LaunchTargetKind::Win32App;
            ProcessLauncher::LaunchAsync(std::move(lr));
        }
    } catch (...) {
    }

    cleanup();
}

} // namespace

struct NotificationListenerService::Impl {
    mutable std::mutex callback_mutex;
    ToastAddedCallback on_added;
    ToastRemovedCallback on_removed;

    std::mutex remove_mutex;
    std::vector<uint32_t> pending_removes;

    HANDLE stop_event = nullptr;
    HANDLE wake_event = nullptr;
    std::thread worker_thread;
    std::atomic<bool> event_fired{false};

    ~Impl() noexcept {
        CloseEvents();
    }

    void CloseEvents() noexcept {
        if (wake_event != nullptr) {
            ::CloseHandle(wake_event);
            wake_event = nullptr;
        }
        if (stop_event != nullptr) {
            ::CloseHandle(stop_event);
            stop_event = nullptr;
        }
    }

    void EmitAdded(SystemToastNotification&& notif) {
        ToastAddedCallback cb;
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            cb = on_added;
        }
        if (cb) {
            cb(std::move(notif));
        }
    }

    void EmitRemoved(uint32_t id) {
        ToastRemovedCallback cb;
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            cb = on_removed;
        }
        if (cb) {
            cb(id);
        }
    }

    void DrainPendingRemovals(
        const winrt::Windows::UI::Notifications::Management::UserNotificationListener& listener) {
        std::vector<uint32_t> batch;
        {
            std::lock_guard<std::mutex> lock(remove_mutex);
            batch.swap(pending_removes);
        }
        for (uint32_t id : batch) {
            if (id == 0) {
                continue;
            }
            try {
                listener.RemoveNotification(id);
            } catch (...) {
            }
        }
    }

    void WorkerLoop(std::atomic<bool>& running_flag) {
        const HRESULT ro_hr = ::RoInitialize(RO_INIT_MULTITHREADED);
        const bool ro_inited = SUCCEEDED(ro_hr);

        Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory;
        (void)::CoCreateInstance(
            CLSID_WICImagingFactory2,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&wic_factory));
        if (!wic_factory) {
            (void)::CoCreateInstance(
                CLSID_WICImagingFactory,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&wic_factory));
        }

        using namespace winrt::Windows::UI::Notifications;
        using namespace winrt::Windows::UI::Notifications::Management;

        UserNotificationListener listener{nullptr};
        winrt::event_token changed_token{};
        bool subscribed = false;

        try {
            listener = UserNotificationListener::Current();
            if (listener) {
                auto status = listener.RequestAccessAsync().get();
                if (status != UserNotificationListenerAccessStatus::Allowed) {
                    status = listener.GetAccessStatus();
                }
                if (status != UserNotificationListenerAccessStatus::Allowed) {
                    listener = nullptr;
                }
            }
        } catch (...) {
            listener = nullptr;
        }

        std::unordered_set<uint32_t> seen_ids;
        WpnPayloadReader wpn_reader;

        if (listener) {
            // Snapshot pre-existing notifications on boot so stale toasts do not spam startup.
            try {
                auto initial = listener.GetNotificationsAsync(NotificationKinds::Toast).get();
                if (initial) {
                    for (uint32_t i = 0; i < initial.Size(); ++i) {
                        seen_ids.insert(initial.GetAt(i).Id());
                    }
                }
            } catch (...) {
            }

            try {
                changed_token = listener.NotificationChanged(
                    [this](
                        const UserNotificationListener&,
                        const UserNotificationChangedEventArgs& args) {
                        event_fired.store(true, std::memory_order_release);
                        try {
                            if (args.ChangeKind() == UserNotificationChangedKind::Removed) {
                                const uint32_t removed_id = args.UserNotificationId();
                                if (removed_id != 0) {
                                    EmitRemoved(removed_id);
                                }
                            }
                        } catch (...) {
                        }
                        if (wake_event != nullptr) {
                            ::SetEvent(wake_event);
                        }
                    });
                subscribed = true;
            } catch (...) {
                subscribed = false;
            }

            const std::wstring wpn_shm_path = ResolveWpnShmPath();
            WpnShmStamp last_shm_stamp = ReadWpnShmStamp(wpn_shm_path);
            uint64_t last_full_query_tick = ::GetTickCount64();

            HANDLE wait_handles[2] = {stop_event, wake_event};
            while (running_flag.load(std::memory_order_acquire)) {
                const DWORD timeout_ms = event_fired.load(std::memory_order_acquire)
                    ? kFallbackPollMsWithEvents
                    : kFallbackPollMsWithoutEvents;
                const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, timeout_ms);
                if (wait_res == WAIT_OBJECT_0 || !running_flag.load(std::memory_order_acquire)) {
                    break;
                }

                DrainPendingRemovals(listener);

                const uint64_t now_tick = ::GetTickCount64();
                const WpnShmStamp cur_shm_stamp = ReadWpnShmStamp(wpn_shm_path);
                const bool woken_by_event = (wait_res == WAIT_OBJECT_0 + 1);
                const bool shm_unchanged =
                    cur_shm_stamp.valid && last_shm_stamp.valid && (cur_shm_stamp == last_shm_stamp);
                const bool safety_reconcile_due =
                    (now_tick - last_full_query_tick) >= kShmSafetyReconcileMs;

                if (!woken_by_event && shm_unchanged && !safety_reconcile_due) {
                    continue;
                }
                last_shm_stamp = cur_shm_stamp;
                last_full_query_tick = now_tick;

                try {
                    auto current = listener.GetNotificationsAsync(NotificationKinds::Toast).get();
                    if (!current) {
                        continue;
                    }

                    std::unordered_set<uint32_t> active_ids;
                    const uint32_t count = current.Size();
                    active_ids.reserve(count);

                    for (uint32_t i = 0; i < count; ++i) {
                        auto item = current.GetAt(i);
                        const uint32_t id = item.Id();
                        active_ids.insert(id);
                        if (seen_ids.find(id) != seen_ids.end()) {
                            continue;
                        }
                        seen_ids.insert(id);

                        SystemToastNotification parsed{};
                        if (ExtractToastPayload(wic_factory.Get(), item, parsed)) {
                            std::wstring primary_id;
                            wpn_reader.QueryToastMetadata(
                                parsed.id,
                                parsed.launch_args,
                                parsed.activation_type,
                                primary_id,
                                parsed.audio_silent,
                                parsed.audio_src);
                            if (!primary_id.empty() &&
                                !StartsWithWideI(primary_id, L"notifyicongeneratedaumid_") &&
                                (parsed.app_id.empty() || parsed.app_id == parsed.app_name)) {
                                parsed.app_id = std::move(primary_id);
                            }
                            EmitAdded(std::move(parsed));
                        }
                    }

                    // Prune IDs no longer in the system queue
                    for (auto it = seen_ids.begin(); it != seen_ids.end();) {
                        if (active_ids.find(*it) == active_ids.end()) {
                            it = seen_ids.erase(it);
                        } else {
                            ++it;
                        }
                    }
                } catch (...) {
                }

                DrainPendingRemovals(listener);
            }

            if (subscribed) {
                try {
                    listener.NotificationChanged(changed_token);
                } catch (...) {
                }
            }
            listener = nullptr;
        }

        wic_factory.Reset();
        if (ro_inited) {
            ::RoUninitialize();
        }
        running_flag.store(false, std::memory_order_release);
    }
};

NotificationListenerService::NotificationListenerService()
    : impl_(std::make_unique<Impl>()) {}

NotificationListenerService::~NotificationListenerService() noexcept {
    Stop();
}

bool NotificationListenerService::Start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return true;
    }

    impl_->stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl_->wake_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (impl_->stop_event == nullptr || impl_->wake_event == nullptr) {
        impl_->CloseEvents();
        running_.store(false, std::memory_order_release);
        return false;
    }

    impl_->event_fired.store(false, std::memory_order_release);
    impl_->worker_thread = std::thread([this]() {
        impl_->WorkerLoop(running_);
    });
    return true;
}

void NotificationListenerService::Stop() noexcept {
    running_.store(false, std::memory_order_release);
    if (impl_) {
        if (impl_->stop_event != nullptr) {
            ::SetEvent(impl_->stop_event);
        }
        if (impl_->worker_thread.joinable()) {
            impl_->worker_thread.join();
        }
        impl_->CloseEvents();
        {
            std::lock_guard<std::mutex> lock(impl_->callback_mutex);
            impl_->on_added = nullptr;
            impl_->on_removed = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(impl_->remove_mutex);
            impl_->pending_removes.clear();
        }
    }
}

void NotificationListenerService::SetCallbacks(
    ToastAddedCallback on_added,
    ToastRemovedCallback on_removed) {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->on_added = std::move(on_added);
    impl_->on_removed = std::move(on_removed);
}

void NotificationListenerService::RemoveNotificationAsync(uint32_t notification_id) {
    if (notification_id == 0 || !impl_ || !running_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->remove_mutex);
        if (impl_->pending_removes.size() < 256) {
            impl_->pending_removes.push_back(notification_id);
        }
    }
    if (impl_->wake_event != nullptr) {
        ::SetEvent(impl_->wake_event);
    }
}

void NotificationListenerService::ActivateToastAsync(ToastActivationRequest request) {
    if (request.app_id.empty() && request.app_name.empty() && request.launch_args.empty()) {
        return;
    }
    try {
        std::thread([req = std::move(request)]() noexcept {
            ActivateToastSync(req);
        }).detach();
    } catch (...) {
    }
}

} // namespace liteshell::os
