#pragma once

// ============================================================================
// LiteShell Shared Precompiled Header (L1 LiteShell.OS -> Reused by L2~L5)
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef UNICODE
#define UNICODE
#endif

#ifndef _UNICODE
#define _UNICODE
#endif

#define SECURITY_WIN32

// Windows & System Headers
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <knownfolders.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <wtsapi32.h>
#include <powrprof.h>
#include <security.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <restartmanager.h>
#include <cfgmgr32.h>
#include <imm.h>

// Graphics, Direct2D, DirectWrite & WIC Headers
#include <d2d1_3.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>

// WIL Headers (when available in third_party/wil/include)
#if __has_include(<wil/resource.h>)
#include <wil/resource.h>
#endif
#if __has_include(<wil/com.h>)
#include <wil/com.h>
#endif
#if __has_include(<wil/result.h>)
#include <wil/result.h>
#endif

// Standard C++20 Library Headers
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

// L0 Common Contracts
#include "common/Constants.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "common/Types.h"
