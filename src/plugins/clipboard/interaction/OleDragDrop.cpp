#include "plugins/clipboard/interaction/OleDragDrop.h"

#include "os/system/GlobalMemoryGuard.h"
#include "plugins/clipboard/clipboard/ImageCodecWic.h"
#include <atomic>
#include <cstring>
#include <ole2.h>
#include <shlobj.h>
#include <utility>
#include <vector>

namespace liteshell::plugins::clipboard {

namespace {

bool g_isOverInternalPinnedArea = false;

void EnsureThreadOleInitialized() noexcept {
    thread_local bool s_checked = false;
    if (!s_checked) {
        const HRESULT hr = ::OleInitialize(nullptr);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            s_checked = true;
        }
    }
}

class InternalWindowDropTarget final : public IDropTarget {
public:
    explicit InternalWindowDropTarget(InternalDropCallbacks callbacks)
        : callbacks_(std::move(callbacks)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = --refCount_;
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(
        IDataObject* /*pDataObj*/,
        DWORD /*grfKeyState*/,
        POINTL pt,
        DWORD* pdwEffect) override {
        if (!pdwEffect) {
            return E_POINTER;
        }
        const POINT screenPt{ pt.x, pt.y };
        if (callbacks_.onDragOver && callbacks_.onDragOver(screenPt)) {
            g_isOverInternalPinnedArea = true;
            *pdwEffect = DROPEFFECT_COPY;
        } else {
            g_isOverInternalPinnedArea = false;
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(
        DWORD /*grfKeyState*/,
        POINTL pt,
        DWORD* pdwEffect) override {
        if (!pdwEffect) {
            return E_POINTER;
        }
        const POINT screenPt{ pt.x, pt.y };
        if (callbacks_.onDragOver && callbacks_.onDragOver(screenPt)) {
            g_isOverInternalPinnedArea = true;
            *pdwEffect = DROPEFFECT_COPY;
        } else {
            g_isOverInternalPinnedArea = false;
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        g_isOverInternalPinnedArea = false;
        if (callbacks_.onDragLeave) {
            callbacks_.onDragLeave();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(
        IDataObject* /*pDataObj*/,
        DWORD /*grfKeyState*/,
        POINTL pt,
        DWORD* pdwEffect) override {
        g_isOverInternalPinnedArea = false;
        if (!pdwEffect) {
            return E_POINTER;
        }
        const POINT screenPt{ pt.x, pt.y };
        if (callbacks_.onDrop && callbacks_.onDrop(screenPt)) {
            *pdwEffect = DROPEFFECT_COPY;
        } else {
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    InternalDropCallbacks callbacks_;
};

class ClipFormatEnumerator final : public IEnumFORMATETC {
public:
    ClipFormatEnumerator(std::vector<FORMATETC> formats, size_t index = 0)
        : formats_(std::move(formats)), currentIndex_(index) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppvObject = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = --refCount_;
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, FORMATETC* rgelt, ULONG* pceltFetched) override {
        if (!rgelt) {
            return E_POINTER;
        }
        if (celt != 1 && !pceltFetched) {
            return E_POINTER;
        }

        ULONG fetched = 0;
        while (fetched < celt && currentIndex_ < formats_.size()) {
            rgelt[fetched] = formats_[currentIndex_];
            rgelt[fetched].ptd = nullptr;
            ++fetched;
            ++currentIndex_;
        }
        if (pceltFetched) {
            *pceltFetched = fetched;
        }
        return (fetched == celt) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        currentIndex_ += celt;
        if (currentIndex_ > formats_.size()) {
            currentIndex_ = formats_.size();
            return S_FALSE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        currentIndex_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppenum) override {
        if (!ppenum) {
            return E_POINTER;
        }
        *ppenum = new ClipFormatEnumerator(formats_, currentIndex_);
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::vector<FORMATETC> formats_;
    size_t currentIndex_ = 0;
};

class ClipDropDataObject final : public IDataObject {
public:
    ClipDropDataObject() = default;

    ~ClipDropDataObject() {
        for (auto& entry : entries_) {
            if (entry.hGlobal) {
                ::GlobalFree(entry.hGlobal);
            }
        }
    }

    void AddGlobalFormat(CLIPFORMAT cf, HGLOBAL hGlobal) {
        if (cf == 0 || !hGlobal) {
            return;
        }
        FORMATETC fmt{};
        fmt.cfFormat = cf;
        fmt.ptd = nullptr;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;
        entries_.push_back(FormatEntry{ fmt, hGlobal });
    }

    bool Empty() const noexcept {
        return entries_.empty();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppvObject = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = --refCount_;
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* pformatetcIn, STGMEDIUM* pmedium) override {
        if (!pformatetcIn || !pmedium) {
            return E_POINTER;
        }
        std::memset(pmedium, 0, sizeof(STGMEDIUM));

        const FormatEntry* match = FindMatchingEntry(pformatetcIn);
        if (!match) {
            return DV_E_FORMATETC;
        }

        const SIZE_T bytes = ::GlobalSize(match->hGlobal);
        if (bytes == 0) {
            return E_FAIL;
        }
        const void* srcPtr = ::GlobalLock(match->hGlobal);
        if (!srcPtr) {
            return E_OUTOFMEMORY;
        }

        HGLOBAL hClone = os::CreateGlobalBuffer(srcPtr, bytes);
        ::GlobalUnlock(match->hGlobal);
        if (!hClone) {
            return E_OUTOFMEMORY;
        }

        pmedium->tymed = TYMED_HGLOBAL;
        pmedium->hGlobal = hClone;
        pmedium->pUnkForRelease = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC* /*pformatetc*/, STGMEDIUM* /*pmedium*/) override {
        return DATA_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* pformatetc) override {
        if (!pformatetc) {
            return E_POINTER;
        }
        return FindMatchingEntry(pformatetc) ? S_OK : DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(
        FORMATETC* /*pformatectIn*/,
        FORMATETC* pformatetcOut) override {
        if (!pformatetcOut) {
            return E_POINTER;
        }
        pformatetcOut->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    HRESULT STDMETHODCALLTYPE SetData(
        FORMATETC* pformatetc,
        STGMEDIUM* pmedium,
        BOOL fRelease) override {
        if (!pformatetc || !pmedium) {
            return E_POINTER;
        }
        if (pformatetc->tymed != TYMED_HGLOBAL || pmedium->tymed != TYMED_HGLOBAL || !pmedium->hGlobal) {
            return DV_E_TYMED;
        }

        const SIZE_T size = ::GlobalSize(pmedium->hGlobal);
        if (size == 0 || size > 1024 * 1024) {
            if (fRelease) {
                ::ReleaseStgMedium(pmedium);
            }
            return E_OUTOFMEMORY;
        }

        const void* src = ::GlobalLock(pmedium->hGlobal);
        if (!src) {
            if (fRelease) {
                ::ReleaseStgMedium(pmedium);
            }
            return E_FAIL;
        }

        HGLOBAL hCopy = os::CreateGlobalBuffer(src, size);
        ::GlobalUnlock(pmedium->hGlobal);

        if (fRelease) {
            ::ReleaseStgMedium(pmedium);
        }
        if (!hCopy) {
            return E_OUTOFMEMORY;
        }

        for (auto& entry : entries_) {
            if (entry.fmt.cfFormat == pformatetc->cfFormat) {
                if (entry.hGlobal) {
                    ::GlobalFree(entry.hGlobal);
                }
                entry.hGlobal = hCopy;
                return S_OK;
            }
        }

        AddGlobalFormat(pformatetc->cfFormat, hCopy);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(
        DWORD dwDirection,
        IEnumFORMATETC** ppenumFormatEtc) override {
        if (!ppenumFormatEtc) {
            return E_POINTER;
        }
        if (dwDirection != DATADIR_GET) {
            *ppenumFormatEtc = nullptr;
            return E_NOTIMPL;
        }

        std::vector<FORMATETC> fmts;
        fmts.reserve(entries_.size());
        for (const auto& entry : entries_) {
            fmts.push_back(entry.fmt);
        }
        *ppenumFormatEtc = new ClipFormatEnumerator(std::move(fmts));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DAdvise(
        FORMATETC* /*pformatetc*/,
        DWORD /*advf*/,
        IAdviseSink* /*pAdvSink*/,
        DWORD* /*pdwConnection*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD /*dwConnection*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA** /*ppenumAdvise*/) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    struct FormatEntry {
        FORMATETC fmt{};
        HGLOBAL hGlobal = nullptr;
    };

    const FormatEntry* FindMatchingEntry(const FORMATETC* req) const noexcept {
        if ((req->tymed & TYMED_HGLOBAL) == 0) {
            return nullptr;
        }
        if (req->dwAspect != 0 && (req->dwAspect & DVASPECT_CONTENT) == 0) {
            return nullptr;
        }
        if (req->lindex != -1) {
            return nullptr;
        }
        for (const auto& entry : entries_) {
            if (entry.fmt.cfFormat == req->cfFormat) {
                return &entry;
            }
        }
        return nullptr;
    }

    std::atomic<ULONG> refCount_{1};
    std::vector<FormatEntry> entries_;
};

class ClipDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppvObject = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++refCount_;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = --refCount_;
        if (count == 0) {
            delete this;
        }
        return count;
    }

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(
        BOOL fEscapePressed,
        DWORD grfKeyState) override {
        if (fEscapePressed || (grfKeyState & MK_RBUTTON) != 0) {
            return DRAGDROP_S_CANCEL;
        }
        if ((grfKeyState & MK_LBUTTON) == 0) {
            return DRAGDROP_S_DROP;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD /*dwEffect*/) override {
        if (g_isOverInternalPinnedArea) {
            ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEALL));
            return S_OK;
        }
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    std::atomic<ULONG> refCount_{1};
};

} // namespace

bool OleDragDrop::RegisterInternalDropTarget(HWND hwnd, InternalDropCallbacks callbacks) {
    if (!hwnd) {
        return false;
    }
    EnsureThreadOleInitialized();
    auto* target = new InternalWindowDropTarget(std::move(callbacks));
    HRESULT hr = ::RegisterDragDrop(hwnd, target);
    if (hr == CO_E_NOTINITIALIZED) {
        (void)::OleInitialize(nullptr);
        hr = ::RegisterDragDrop(hwnd, target);
    }
    target->Release();
    return SUCCEEDED(hr) || hr == DRAGDROP_E_ALREADYREGISTERED;
}

void OleDragDrop::RevokeInternalDropTarget(HWND hwnd) {
    g_isOverInternalPinnedArea = false;
    if (hwnd) {
        ::RevokeDragDrop(hwnd);
    }
}

bool OleDragDrop::PerformDragDrop(
    const RawClipboardPayload& payload,
    const std::wstring& imageFilePath) {
    EnsureThreadOleInitialized();

    auto* dataObj = new ClipDropDataObject();
    const auto cfHtml = static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(L"HTML Format"));
    const auto cfRtf = static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(L"Rich Text Format"));
    const auto cfPng = static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(L"PNG"));
    const auto cfPrefDropEffect = static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));

    std::vector<uint8_t> restoredHtml;
    if (!payload.html_bytes.empty()) {
        restoredHtml = payload.html_bytes;
        HtmlFormatProcessor::RewriteStoredHtmlForClipboard(restoredHtml);
    }

    if (payload.kind == ClipPayloadKind::Files) {
        if (!payload.file_paths.empty()) {
            if (HGLOBAL hDrop = os::CreateMultiFilesHDropGlobal(payload.file_paths)) {
                dataObj->AddGlobalFormat(CF_HDROP, hDrop);
            }
            if (cfPrefDropEffect != 0) {
                if (HGLOBAL hEffect = os::CreateDwordGlobal(DROPEFFECT_COPY)) {
                    dataObj->AddGlobalFormat(cfPrefDropEffect, hEffect);
                }
            }
            std::wstring joined = payload.plain_text;
            if (joined.empty()) {
                for (size_t i = 0; i < payload.file_paths.size(); ++i) {
                    if (i > 0) joined.push_back(L'\n');
                    joined.append(payload.file_paths[i]);
                }
            }
            if (!joined.empty()) {
                if (HGLOBAL hUni = os::CreateUnicodeTextGlobal(joined)) {
                    dataObj->AddGlobalFormat(CF_UNICODETEXT, hUni);
                }
            }
        }
    } else if (payload.kind == ClipPayloadKind::Image) {
        if (!restoredHtml.empty() && cfHtml != 0) {
            if (HGLOBAL hHtml = os::CreateNullTerminatedBytesGlobal(restoredHtml)) {
                dataObj->AddGlobalFormat(cfHtml, hHtml);
            }
        }
        if (!payload.rtf_bytes.empty() && cfRtf != 0) {
            if (HGLOBAL hRtf = os::CreateNullTerminatedBytesGlobal(payload.rtf_bytes)) {
                dataObj->AddGlobalFormat(cfRtf, hRtf);
            }
        }
        if (!payload.png_bytes.empty()) {
            if (cfPng != 0) {
                if (HGLOBAL hPng = os::CreateGlobalBuffer(payload.png_bytes.data(), payload.png_bytes.size(), false)) {
                    dataObj->AddGlobalFormat(cfPng, hPng);
                }
            }
            ImageCodecWic codec;
            (void)codec.EnsureWicFactory();
            if (HGLOBAL hDib = ImageCodecWic::DecodePngToDibGlobal(
                    payload.png_bytes.data(), payload.png_bytes.size(), codec.GetFactory())) {
                dataObj->AddGlobalFormat(CF_DIB, hDib);
            }
        }
        if (!imageFilePath.empty()) {
            if (HGLOBAL hDrop = os::CreateHDropGlobal(imageFilePath)) {
                dataObj->AddGlobalFormat(CF_HDROP, hDrop);
            }
        }
        if (cfPrefDropEffect != 0) {
            if (HGLOBAL hEffect = os::CreateDwordGlobal(DROPEFFECT_COPY)) {
                dataObj->AddGlobalFormat(cfPrefDropEffect, hEffect);
            }
        }
    } else if (payload.kind == ClipPayloadKind::PlainText || payload.kind == ClipPayloadKind::RichText) {
        if (!payload.plain_text.empty()) {
            if (HGLOBAL hUni = os::CreateUnicodeTextGlobal(payload.plain_text)) {
                dataObj->AddGlobalFormat(CF_UNICODETEXT, hUni);
            }
        }
        if (payload.kind == ClipPayloadKind::RichText) {
            if (!restoredHtml.empty() && cfHtml != 0) {
                if (HGLOBAL hHtml = os::CreateNullTerminatedBytesGlobal(restoredHtml)) {
                    dataObj->AddGlobalFormat(cfHtml, hHtml);
                }
            }
            if (!payload.rtf_bytes.empty() && cfRtf != 0) {
                if (HGLOBAL hRtf = os::CreateNullTerminatedBytesGlobal(payload.rtf_bytes)) {
                    dataObj->AddGlobalFormat(cfRtf, hRtf);
                }
            }
        }
    }

    if (dataObj->Empty()) {
        dataObj->Release();
        return false;
    }

    auto* dropSrc = new ClipDropSource();
    DWORD dwEffect = DROPEFFECT_NONE;

    g_isOverInternalPinnedArea = false;
    // Strictly DROPEFFECT_COPY so external apps never cut/delete our local clips/ PNGs!
    const HRESULT hr = ::DoDragDrop(dataObj, dropSrc, DROPEFFECT_COPY, &dwEffect);
    g_isOverInternalPinnedArea = false;

    dropSrc->Release();
    dataObj->Release();
    return hr == DRAGDROP_S_DROP;
}

} // namespace liteshell::plugins::clipboard
