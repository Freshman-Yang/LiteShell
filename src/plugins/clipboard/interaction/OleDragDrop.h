#pragma once

#include "os/pch.h"
#include "plugins/clipboard/clipboard/HtmlFormatProcessor.h"
#include <functional>
#include <string>

namespace liteshell::plugins::clipboard {

struct InternalDropCallbacks {
    std::function<bool(POINT screenPt)> onDragOver; // Return true if inside active Pinned reorder area
    std::function<void()> onDragLeave;
    std::function<bool(POINT screenPt)> onDrop;
};

class OleDragDrop {
public:
    static bool RegisterInternalDropTarget(HWND hwnd, InternalDropCallbacks callbacks);
    static void RevokeInternalDropTarget(HWND hwnd);

    static bool PerformDragDrop(const RawClipboardPayload& payload, const std::wstring& imageFilePath);
};

} // namespace liteshell::plugins::clipboard
