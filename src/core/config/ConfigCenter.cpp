#include "os/pch.h"
#include "common/Logger.h"
#include "core/config/ConfigCenter.h"
#include "os/system/ProcessLauncher.h"
#include <KnownFolders.h>
#include <shlobj.h>

#pragma warning(push, 0)
#define TOML_EXCEPTIONS 1
#include <toml++/toml.hpp>
#pragma warning(pop)

namespace liteshell::core {

namespace {

inline constexpr uint64_t kSelfWriteSuppressionWindowMs = 800;
inline constexpr DWORD kHotReloadDebounceWindowMs = 300;
inline constexpr uintmax_t kMaxTomlFileBytes = 4ULL * 1024ULL * 1024ULL; // 4 MB safety cap

inline constexpr std::string_view kDefaultConfigTomlTemplate = R"([general]
language = "zh-CN"                              # 界面语言: "zh-CN" | "zh-TW" | "en-US" (首次部署自动扫描系统语言写入)
log_level = "info"                              # 日志级别: "off" | "error" | "warn" | "info" | "debug"
auto_check_updates = true                       # 启动时自动联网检查更新
ignored_update_version = ""                     # 已忽略提醒的版本号 (如 "1.0.1")
power_saver_auto_disable_on_ac = true           # 笔记本接通电源后自动关闭节电模式

[desktop]
# 注：桌面图标尺寸/排序/对齐等高频交互开关在首次启动时由此处初始化，运行期动态变更独立持久化于 state/desktop_state.toml [view]
default_show_icons = true                       # 初始默认是否显示桌面图标
default_auto_arrange = false                    # 初始默认是否自动排列图标
default_align_to_grid = true                    # 初始默认是否将图标与网格对齐
default_icon_size_tier = "medium"               # 初始默认图标档位: "small" (32) | "medium" (48) | "large" (64) | "extra_large" (96)
default_sort_by = "name"                        # 初始默认排序字段: "name" | "size" | "type" | "date_modified"
default_sort_ascending = true                   # 初始默认排序方向: true = 递增, false = 递减
show_this_pc = false                            # 桌面显示“此电脑”虚拟节点
show_recycle_bin = false                        # 桌面显示“回收站”虚拟节点
show_control_panel = false                      # 桌面显示“控制面板”虚拟节点
show_user_folder = false                        # 桌面显示“用户个人文件夹”虚拟节点
show_network = false                            # 桌面显示“网络”虚拟节点

[taskbar]
visibility_mode = "always_visible"              # 可见性三态: "always_visible" (常驻48DIP) | "half_hidden" (Surface半隐藏24DIP) | "auto_hide" (全隐藏)
alignment = "center"                            # 应用图标对齐: "center" | "left"
height_dip = 48                                 # 常驻/展开态任务栏高度 (DIP)
half_hidden_height_dip = 24                     # 自动半隐藏态折叠高度 (DIP)
auto_hide_delay_ms = 400                        # 鼠标离开后延迟折叠/隐藏毫秒数
show_on_secondary_monitors = true               # 是否在副屏显示任务栏
multi_monitor_filter = "all_monitors"           # 多屏任务栏图标范围: "all_monitors" | "current_monitor_only"
touch_keyboard_icon = "auto"                    # 触摸键盘图标显示策略: "auto" (仅无物理键盘时) | "always" (始终) | "never" (从不)
show_task_view_button = true                    # 在任务栏显示 Win11 风格任务视图(虚拟桌面)按钮
enable_alt_tab_switcher = true                  # 启用 LiteShell 自定义 Alt+Tab 窗口切换器
show_clock_seconds = false                      # 在展开/全高任务栏时钟中显示秒数 (半高折叠态固定仅显示时分)
clock_date_format = "yyyy/MM/dd"                # 任务栏日期格式: "yyyy/MM/dd" | "yyyy-MM-dd" | "yyyy.MM.dd" | "yy/MM/dd" | "MM/dd/yyyy" | "MM/dd" | "MM/dd_weekday"
clock_date_pad_zero = true                      # 任务栏日期的月和日个位数时是否补零 (如 03/05 vs 3/5)

[start_menu]
grid_columns = 6                                # 固定项网格列数 (锁定 6)
grid_rows = 6                                   # 固定项网格行数 (锁定 6，单页 36 项)
hide_user_avatar = false                        # 隐藏开始菜单底栏个人头像圆标
hide_user_name = false                          # 隐藏开始菜单底栏用户名文本

[flyouts]
quick_settings_style = "win11"                  # 快捷控制面板布局风格: "win11" (经典 Win11 网格) | "bento" (现代模块卡片)
calendar_first_day_of_week = "monday"           # 日历首列星期: "monday" | "sunday"
osd_timeout_ms = 1500                           # 音量/亮度迷你 OSD 胶囊停留毫秒数
osd_toast_timeout_ms = 3000                     # 壳层状态/报错提示 OSD 停留毫秒数
notifications_enabled = true                    # 是否显示系统/应用弹窗通知 (Toast + 托盘气泡)
notification_sound_enabled = true               # 是否在弹出通知时播放系统提示音
notification_do_not_disturb = false             # 勿扰模式：隐藏弹窗与提示音，通知静默收入通知中心
notification_dnd_schedule_enabled = false       # 是否按设定时段自动开启勿扰模式
notification_dnd_schedule_start_hour = 22       # 定时勿扰开始小时 (0..23)
notification_dnd_schedule_end_hour = 7          # 定时勿扰结束小时 (0..23)
notification_dnd_when_duplicating = true        # 投影屏幕（复制显示）时自动开启勿扰模式
notification_dnd_when_fullscreen = true         # 在全屏模式下使用应用（含全屏游戏）时自动开启勿扰模式
notification_dnd_after_feature_update = true    # Windows 功能更新后的第一小时自动开启勿扰模式
notification_show_unread_indicator = true       # 有未读通知时在任务栏右上角显示圆点提示
notification_timeout_ms = 5000                  # 弹窗通知默认自动消失毫秒数 (1500..30000)
notification_muted_apps = []                    # 已屏蔽通知的应用标识 (AUMID 或进程名)
quick_settings_tile_order = ["wlan", "bluetooth", "hotspot", "airplane", "night_light", "keep_awake", "project", "cast", "energy_saver", "rotation_lock", "accessibility"]

[file_manager]
default_start_page = "this_pc"                  # Win+E 默认起始页: "this_pc" | "desktop" | "custom_path"
custom_start_path = ""                          # 当 default_start_page = "custom_path" 时的目标路径
open_folder_in_new_window = false               # 窗口内双击子文件夹是否强制新建独立窗口 (默认 false 在当前标签页打开；外部打开不同文件夹始终独立窗口)
show_file_extensions = true                     # 全局显示文件扩展名 (与桌面双向同步)
show_hidden_files = false                       # 全局显示普通隐藏文件 (FILE_ATTRIBUTE_HIDDEN，与桌面双向同步)
show_super_hidden_files = false                 # 是否显示受保护系统隐藏文件 (HIDDEN | SYSTEM)
show_item_checkboxes = false                    # 文件管理器与桌面项目复选框开关
enable_third_party_context_menu = true          # 是否加载第三方 IContextMenu 扩展
large_selection_threshold = 64                  # 选中项超过此阈值时附加 CMF_OPTIMIZEFORINVOKE 跳过慢速扩展
slow_extension_timeout_ms = 200                 # 判定慢速右键扩展告警的耗时阈值 (ms)
blocked_context_menu_clsids = []                # 显式屏蔽的劣质右键扩展 CLSID 字符串数组

[plugins.launcher]
enabled = true                                  # 是否启用 Win+S 快捷搜索/启动器插件
scan_roots_customized = false                   # 是否使用自定义扫描路径列表 (false 时使用内置4个默认目录)
disabled_default_sources = []                   # 兼容旧版：已移除的默认扫描源标识列表
custom_paths = []                               # 兼容旧版：自定义扫描目录列表

[plugins.clipboard]
enabled = true                                  # 是否启用 Win+V 剪贴板历史插件
max_history_items = 0                           # 最大保留历史条数 (0 表示无上限)
max_image_size_mb = 10                          # 单张位图采集上限 (MB)
ignore_office_delay_render_over_mb = 16         # Office 延迟渲染豁免阈值 (MB)

[plugins.screen_capture]
use_enhanced_ocr = false                        # 是否启用离线高精度 OCR (PP-OCRv5) 替代系统 OCR
snip_auto_save = true                           # 截图后自动保存 PNG 文件到目录 (false 仅复制到剪贴板)
snip_save_dir = ""                              # 截图保存目录 (空字符串表示使用系统默认“图片\\Screenshots”)
record_save_dir = ""                            # 录屏保存目录 (空字符串表示使用系统默认“视频\\屏幕录制”)
record_fps = 60                                 # 录屏帧率: 30 | 60
record_quality = "original"                     # 录屏画质档位: "standard" | "high" | "original"
record_encoder_mode = "hardware"                # 录屏编码方式: "hardware" (硬件编码) | "software" (CPU 软编)
record_codec = "h264"                           # 录屏视频编码: "h264" | "hevc" | "av1"
record_gpu_id = ""                              # 录屏绑定显卡硬件 ID (空字符串表示自动跟随采集显卡)

[startup]
enabled = true                                  # 是否在生产模式首次进入登录会话时执行系统开机自启动项
initial_delay_ms = 300                          # 任务栏与桌面就绪后延迟启动毫秒数 (0..10000)
stagger_delay_ms = 50                           # 相邻自启动项之间的错峰间隔毫秒数 (0..2000)
run_uwp_startup_tasks = true                    # 是否扫描并激活 MSIX / Store 应用 windows.startupTask
run_active_setup = false                        # 是否执行旧式 Active Setup (runonce.exe /AlternateShellStartup)
blocked_entries = []                            # 显式屏蔽的自启项名称、可执行文件名或 PackageFamilyName!TaskId 列表
)";

inline constexpr std::string_view kDefaultThemeTomlTemplate = R"([mode]
color_mode = "system"                           # 色彩模式: "system" (跟随系统) | "dark" | "light"
use_system_accent = true                        # 是否跟随系统主题强调色
custom_accent_color = "#0078D4"                 # 当 use_system_accent = false 时生效的自定义强调色

[wallpaper]
mode = "image"                                  # 壁纸模式: "image" (静态图片) | "solid" (纯色背景)
fit_mode = "fill"                               # 图片适应方式: "fill" (填充) | "fit" (适应) | "stretch" (拉伸) | "tile" (平铺) | "center" (居中)
wallpaper_landscape = ""                        # 横屏静态壁纸绝对路径 (留空则回退读取系统注册表壁纸)
wallpaper_portrait = ""                         # 竖屏静态壁纸绝对路径 (留空则对横屏壁纸做居中裁剪)
wallpaper_portrait_history = []                 # 独立竖屏壁纸最近使用记录 (最多 5 条)
lockscreen_landscape = ""                       # 横屏锁屏壁纸绝对路径 (留空则跟随系统锁屏)
lockscreen_portrait = ""                        # 竖屏锁屏壁纸绝对路径 (留空则跟随横屏锁屏)
lockscreen_portrait_history = []                # 独立竖屏锁屏最近使用记录 (最多 5 条)
fallback_solid_color = "#1E1E2E"                # 壁纸文件缺失或损坏时的三级兜底纯色 (或纯色模式背景色)
show_shortcut_arrow = true                      # 桌面与文件管理器快捷方式是否叠加小箭头角标

[materials]
style = "blur"                                  # 壳层材质风格: "blur" (现代毛玻璃) | "win11" (原生 Win11 亚克力与实心组合)
corner_radius_dip = 8.0                         # 悬浮面板与卡片统一圆角半径 (DIP)

[typography]
font_family = "Segoe UI Variable Text"          # 主西文字体族
cjk_fallback_font = "Microsoft YaHei UI"        # 中日韩回退字体族
icon_font_family = "Segoe Fluent Icons"         # 系统级 UI 矢量字形字体 (自动回退 "Segoe MDL2 Assets")
base_font_size_dip = 14.0                       # 标准正文字号 (DIP)

[palette.dark]
text_primary = "#FFFFFF"                        # 主文本色
text_secondary = "#B4B4B4"                      # 次级说明文本色
border_subtle = "#FFFFFF1E"                     # 1px 细分割线与描边色
danger_color = "#FF4D4F"                        # 磁盘空间不足 (<10%) / 错误警示红
warning_color = "#FAAD14"                       # 暂停/警告黄
success_color = "#52C41A"                       # 正常进度绿

[palette.light]
text_primary = "#1A1A1A"
text_secondary = "#5C5C5C"
border_subtle = "#00000018"
danger_color = "#D9363E"
warning_color = "#D48806"
success_color = "#389E0D"
)";

inline constexpr std::string_view kDefaultPinnedTomlTemplate = R"(# 开始菜单 6x6 网格固定项列表 (按数组顺序流式排列)
# [[start_menu.items]]
# id = "a1b2c3d4e5f60718"                       # 基于规范化 target 生成的 64-bit Hex 短哈希 ID
# name = "Visual Studio Code"                   # 独立显示名称 (F2 重命名仅改此字段，不改磁盘原文件)
# type = "win32_app"                            # 枚举: "win32_app" | "uwp_app" | "folder" | "uri"
# target = "C:\\Program Files\\Microsoft VS Code\\Code.exe"
# args = ""                                     # 启动命令行参数
# working_dir = "C:\\Program Files\\Microsoft VS Code" # 显式工作目录 (防绿色软件/游戏缺失同级 DLL 崩溃)
# icon_cache = "cache/icons/a1b2c3d4e5f60718.png"      # 本地预烘焙 256px PNG 图标相对路径
# run_as_admin = false                          # 是否默认以管理员提权启动 (叠加 UAC 盾牌角标)

# 任务栏固定应用列表 (按数组顺序水平排列，通过 aumid 或规范化 target 与运行中窗口同源归组)
# [[taskbar.items]]
# id = "f0e1d2c3b4a59687"
# name = "文件资源管理器"
# type = "folder"
# aumid = "LiteShell.FileManager"               # 用于与运行中窗口 AppUserModelID 匹配合并
# target = "shell:MyComputerFolder"
# args = ""
# working_dir = ""
# icon_cache = "cache/icons/f0e1d2c3b4a59687.png"
# run_as_admin = false

# 文件管理器左侧导航栏“快速访问 (Quick Access)”固定目录列表
# [[file_manager.quick_access]]
# id = "1122334455667788"
# name = "下载"
# target_path = "C:\\Users\\Default\\Downloads"
)";

inline constexpr std::string_view kDefaultHotkeysTomlTemplate = R"([options]
suppress_lone_win_in_fullscreen_game = true     # 全屏独占游戏时屏蔽单键 Win 误触弹出开始菜单
passthrough_in_fullscreen_remote_vm = true      # 全屏远程桌面 (mstsc/msrdc) 或虚拟机窗口时原样放行 Win 组合键
enable_taskbar_num_hotkeys = true               # 是否启用 Win + 1~9/0 (+Shift/Ctrl/Alt) 任务栏前 10 个槽位快捷键
fullscreen_whitelist = [                        # 全屏透传自定义进程名白名单（与内置默认列表合并生效）
  "mstsc.exe",
  "msrdc.exe",
  "vmconnect.exe",
  "vmware-vmx.exe",
  "VirtualBoxVM.exe"
]

[bindings]
# 核心面板与内聚插件呼出 (设为空字符串 "" 即禁用该快捷键)
toggle_start_menu = "Win"                       # 专用输入线程 Tap-Only Release 纯抬起触发
toggle_launcher = "Win+S"                       # 唤醒快捷搜索/启动器插件
toggle_clipboard = "Win+V"                      # 唤醒剪贴板历史插件
open_file_manager = "Win+E"                     # 打开自定义文件管理器
toggle_quick_settings = "Win+A"                 # 切换快捷控制面板
toggle_calendar = "Win+N"                       # 切换日历与时钟面板
open_winx_menu = "Win+X"                        # 弹出开始按钮超级快捷菜单

# 系统工具与截屏插件
open_run_dialog = "Win+R"                       # 切换内建运行对话框
open_system_settings = "Win+I"                  # 打开 LiteShell 设置面板
screen_snip = "Win+Shift+S"                     # 唤起内建区域截图
screen_snip_alt = "PrintScreen"                 # PrtSc 键同样唤起内建区域截图

# 桌面与任务栏窗口调度
show_desktop = "Win+D"                          # 切换显示桌面快照栈
minimize_all = "Win+M"                          # 最小化所有可见普通窗口
restore_all = "Win+Shift+M"                     # 还原已最小化窗口
minimize_others = "Win+Home"                    # 最小化除当前焦点窗口外的所有窗口

# 虚拟桌面 / 多工作区调度 (零 twinui.pcshell / DCOM 依赖)
toggle_task_view = "Win+Tab"                    # 打开/关闭多桌面任务视图
workspace_prev = "Win+Ctrl+Left"                # 切换到上一个工作区
workspace_next = "Win+Ctrl+Right"               # 切换到下一个工作区
workspace_create = "Win+Ctrl+D"                 # 新建并切换到新工作区
workspace_close = "Win+Ctrl+F4"                 # 关闭当前工作区（窗口并入相邻工作区）

# 键盘窗口分屏 (含 DWM 隐形阴影零缝隙补偿) 与跨显示器迁移
snap_left = "Win+Left"                          # 左半屏贴靠 / 跨屏接力流转
snap_right = "Win+Right"                        # 右半屏贴靠 / 跨屏接力流转
snap_up_or_maximize = "Win+Up"                  # 最大化 / 还原 / 上半象限 (1/4 屏) 切分
snap_down_or_minimize = "Win+Down"              # 还原 / 最小化 / 下半象限 (1/4 屏) 切分
move_monitor_left = "Win+Shift+Left"            # 将当前窗口自适应 DPI 迁移至左侧相邻显示器
move_monitor_right = "Win+Shift+Right"          # 将当前窗口自适应 DPI 迁移至右侧相邻显示器

# Watchdog 进程级独立紧急救援热键 (由 LiteShell.Watchdog.exe 直接通过内核 RegisterHotKey 监听)
watchdog_restart_host = "Ctrl+Alt+Shift+R"      # 强制重启 LiteShell.Host.exe
watchdog_fallback_explorer = "Ctrl+Alt+Shift+E" # 紧急熔断终止宿主并回退拉起系统原生 explorer.exe
)";

[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(
    std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] constexpr bool IsValidHexColorLiteral(std::string_view hex) noexcept {
    if (!hex.empty() && hex.front() == '#') {
        hex.remove_prefix(1);
    }
    if (hex.size() != 6 && hex.size() != 8) {
        return false;
    }
    for (char ch : hex) {
        const bool ok = (ch >= '0' && ch <= '9') ||
                        (ch >= 'a' && ch <= 'f') ||
                        (ch >= 'A' && ch <= 'F');
        if (!ok) {
            return false;
        }
    }
    return true;
}

struct ValidationIssue {
    bool has_issue{false};
    int64_t first_line{1};
    std::string first_reason;

    void Record(const toml::node* node, std::string reason) {
        if (has_issue) {
            return;
        }
        has_issue = true;
        if (node != nullptr && node->source().begin.line > 0) {
            first_line = static_cast<int64_t>(node->source().begin.line);
        }
        first_reason = std::move(reason);
    }
};

[[nodiscard]] bool ReadBoolField(
    const toml::table& tbl,
    std::string_view key,
    bool default_val,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return default_val;
    }
    if (auto val = node->value<bool>()) {
        return *val;
    }
    issue.Record(node, std::format("'{}' expects boolean, fallback to {}", key, default_val));
    return default_val;
}

[[nodiscard]] std::string ReadStringField(
    const toml::table& tbl,
    std::string_view key,
    std::string_view default_val,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return std::string(default_val);
    }
    if (auto val = node->value<std::string_view>()) {
        return std::string(*val);
    }
    issue.Record(node, std::format("'{}' expects string", key));
    return std::string(default_val);
}

[[nodiscard]] std::wstring ReadWideStringField(
    const toml::table& tbl,
    std::string_view key,
    const std::wstring& default_val,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return default_val;
    }
    if (auto val = node->value<std::string_view>()) {
        return FileSystemUtils::Utf8ToWide(*val);
    }
    issue.Record(node, std::format("'{}' expects string", key));
    return default_val;
}

[[nodiscard]] std::string ReadEnumField(
    const toml::table& tbl,
    std::string_view key,
    std::string_view default_val,
    std::initializer_list<std::string_view> allowed,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return std::string(default_val);
    }
    const auto val = node->value<std::string_view>();
    if (!val.has_value()) {
        issue.Record(node, std::format("'{}' expects string, fallback to '{}'", key, default_val));
        return std::string(default_val);
    }
    for (std::string_view candidate : allowed) {
        if (EqualsIgnoreCaseAscii(*val, candidate)) {
            return std::string(candidate);
        }
    }
    issue.Record(
        node,
        std::format("'{}' invalid value '{}', fallback to '{}'", key, *val, default_val));
    return std::string(default_val);
}

template <typename IntT>
[[nodiscard]] IntT ReadClampedIntField(
    const toml::table& tbl,
    std::string_view key,
    IntT default_val,
    int64_t min_val,
    int64_t max_val,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return default_val;
    }

    int64_t raw = 0;
    if (auto i64 = node->value<int64_t>()) {
        raw = *i64;
    } else if (auto dbl = node->value<double>()) {
        if (!std::isfinite(*dbl) ||
            *dbl < static_cast<double>((std::numeric_limits<int64_t>::min)()) / 2.0 ||
            *dbl > static_cast<double>((std::numeric_limits<int64_t>::max)()) / 2.0) {
            issue.Record(
                node,
                std::format("'{}' non-finite/overflow number, fallback to {}", key, default_val));
            return default_val;
        }
        raw = static_cast<int64_t>(std::llround(*dbl));
    } else {
        issue.Record(
            node,
            std::format("'{}' expects integer, fallback to {}", key, default_val));
        return default_val;
    }

    if (raw < min_val || raw > max_val) {
        const int64_t clamped = std::clamp(raw, min_val, max_val);
        issue.Record(
            node,
            std::format("'{}'={} out of range [{}..{}], clamped to {}",
                        key, raw, min_val, max_val, clamped));
        return static_cast<IntT>(clamped);
    }
    return static_cast<IntT>(raw);
}

[[nodiscard]] float ReadClampedFloatField(
    const toml::table& tbl,
    std::string_view key,
    float default_val,
    float min_val,
    float max_val,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return default_val;
    }

    const auto dbl = node->value<double>();
    if (!dbl.has_value() || !std::isfinite(*dbl)) {
        issue.Record(
            node,
            std::format("'{}' expects finite number, fallback to {:.1f}", key, default_val));
        return default_val;
    }

    const float raw = static_cast<float>(*dbl);
    if (raw < min_val || raw > max_val) {
        const float clamped = std::clamp(raw, min_val, max_val);
        issue.Record(
            node,
            std::format("'{}'={:.2f} out of range [{:.1f}..{:.1f}], clamped to {:.1f}",
                        key, raw, min_val, max_val, clamped));
        return clamped;
    }
    return raw;
}

void ReadHexColorField(
    const toml::table& tbl,
    std::string_view key,
    ColorRgba& inout_color,
    std::string* inout_hex_str,
    ValidationIssue& issue) {
    const toml::node* node = tbl.get(key);
    if (node == nullptr) {
        return;
    }
    const auto val = node->value<std::string_view>();
    if (!val.has_value() || !IsValidHexColorLiteral(*val)) {
        issue.Record(node, std::format("'{}' invalid hex color (expected #RRGGBB or #RRGGBBAA)", key));
        return;
    }
    if (inout_hex_str != nullptr) {
        *inout_hex_str = std::string(*val);
    }
    inout_color = ColorRgba::FromHex(*val, inout_color);
}

[[nodiscard]] std::string EscapeTomlString(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char raw_ch : input) {
        const auto uch = static_cast<unsigned char>(raw_ch);
        switch (raw_ch) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (uch < 0x20u || uch == 0x7Fu) {
                    char hex_buf[8]{};
                    std::snprintf(hex_buf, sizeof(hex_buf), "\\u%04X", static_cast<unsigned int>(uch));
                    out += hex_buf;
                } else {
                    out.push_back(raw_ch);
                }
                break;
        }
    }
    return out;
}

void ParsePaletteTable(
    const toml::table* tbl,
    ThemePalette& inout_palette,
    ValidationIssue& issue) {
    if (tbl == nullptr) {
        return;
    }

    ReadHexColorField(*tbl, "bg_primary", inout_palette.bg_primary, nullptr, issue);
    ReadHexColorField(*tbl, "bg_surface", inout_palette.bg_surface, nullptr, issue);
    ReadHexColorField(*tbl, "bg_elevated", inout_palette.bg_elevated, nullptr, issue);
    ReadHexColorField(*tbl, "text_primary", inout_palette.text_primary, nullptr, issue);
    ReadHexColorField(*tbl, "text_secondary", inout_palette.text_secondary, nullptr, issue);
    ReadHexColorField(*tbl, "border_subtle", inout_palette.border_subtle, nullptr, issue);
    ReadHexColorField(*tbl, "danger_color", inout_palette.danger_color, nullptr, issue);
    ReadHexColorField(*tbl, "warning_color", inout_palette.warning_color, nullptr, issue);
    ReadHexColorField(*tbl, "success_color", inout_palette.success_color, nullptr, issue);
}

void ParsePinnedItemsArray(
    const toml::node* arr_node,
    std::string_view section_name,
    std::vector<PinnedAppItem>& out_items,
    ValidationIssue& issue) {
    out_items.clear();
    if (arr_node == nullptr) {
        return;
    }

    const auto* arr = arr_node->as_array();
    if (arr == nullptr) {
        issue.Record(arr_node, std::format("'{}' expects array of tables", section_name));
        return;
    }

    out_items.reserve(arr->size());
    for (const toml::node& elem : *arr) {
        const auto* tbl = elem.as_table();
        if (tbl == nullptr) {
            issue.Record(&elem, std::format("'{}' element must be a table", section_name));
            continue;
        }

        PinnedAppItem item;
        item.id = ReadStringField(*tbl, "id", "", issue);
        item.name = ReadWideStringField(*tbl, "name", {}, issue);
        item.type = ReadEnumField(
            *tbl,
            "type",
            "win32_app",
            {"win32_app", "uwp_app", "folder", "uri"},
            issue);
        item.aumid = ReadWideStringField(*tbl, "aumid", {}, issue);
        item.target = ReadWideStringField(*tbl, "target", {}, issue);
        item.args = ReadWideStringField(*tbl, "args", {}, issue);
        item.working_dir = ReadWideStringField(*tbl, "working_dir", {}, issue);
        item.icon_cache = ReadWideStringField(*tbl, "icon_cache", {}, issue);
        item.run_as_admin = ReadBoolField(*tbl, "run_as_admin", false, issue);

        if (item.id.empty() && !item.target.empty()) {
            item.id = ComputeShortHashId(item.target);
        }
        if (!item.target.empty() || !item.aumid.empty()) {
            out_items.push_back(std::move(item));
        } else {
            issue.Record(tbl, std::format("'{}' entry missing both 'target' and 'aumid'", section_name));
        }
    }
}

void MergeWhitelistArray(
    const toml::node* arr_node,
    std::vector<std::string>& inout_whitelist,
    ValidationIssue& issue) {
    if (arr_node == nullptr) {
        return;
    }
    const auto* arr = arr_node->as_array();
    if (arr == nullptr) {
        issue.Record(arr_node, "'fullscreen_whitelist' expects string array");
        return;
    }

    for (const toml::node& elem : *arr) {
        const auto val = elem.value<std::string_view>();
        if (!val.has_value()) {
            issue.Record(&elem, "'fullscreen_whitelist' entry must be a string");
            continue;
        }
        if (val->empty()) {
            continue;
        }
        const bool already_present = std::any_of(
            inout_whitelist.begin(),
            inout_whitelist.end(),
            [&](const std::string& existing) {
                return EqualsIgnoreCaseAscii(existing, *val);
            });
        if (!already_present) {
            inout_whitelist.emplace_back(*val);
        }
    }
}

[[nodiscard]] std::vector<std::wstring> NormalizeWidePathList(
    const std::vector<std::wstring>& raw_paths) {
    std::vector<std::wstring> out;
    out.reserve(raw_paths.size());
    for (std::wstring p : raw_paths) {
        while (!p.empty() && (p.front() == L' ' || p.front() == L'\t' || p.front() == L'\r' || p.front() == L'\n' || p.front() == L'"')) {
            p.erase(p.begin());
        }
        while (!p.empty() && (p.back() == L' ' || p.back() == L'\t' || p.back() == L'\r' || p.back() == L'\n' || p.back() == L'"')) {
            p.pop_back();
        }
        if (p.empty()) {
            continue;
        }
        const bool dup = std::any_of(
            out.begin(),
            out.end(),
            [&](const std::wstring& existing) {
                return ::_wcsicmp(existing.c_str(), p.c_str()) == 0;
            });
        if (!dup) {
            out.push_back(std::move(p));
        }
    }
    return out;
}

[[nodiscard]] constexpr bool IsValidDefaultLauncherSourceId(std::string_view id) noexcept {
    constexpr std::string_view kKnownIds[] = {
        "common_start_menu",
        "user_start_menu",
        "common_programs",
        "user_programs",
        "public_desktop",
        "user_desktop",
        "user_pinned_start",
        "user_pinned_taskbar",
    };
    for (std::string_view k : kKnownIds) {
        if (EqualsIgnoreCaseAscii(id, k)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string CanonicalizeDefaultSourceId(std::string_view id) {
    std::string out(id);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

[[nodiscard]] std::vector<std::string> NormalizeDisabledDefaultSources(
    const std::vector<std::string>& raw_ids) {
    std::vector<std::string> out;
    out.reserve(raw_ids.size());
    for (std::string_view raw : raw_ids) {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
            raw.remove_prefix(1);
        }
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
            raw.remove_suffix(1);
        }
        if (raw.empty() || !IsValidDefaultLauncherSourceId(raw)) {
            continue;
        }
        std::string canon = CanonicalizeDefaultSourceId(raw);
        if (std::find(out.begin(), out.end(), canon) == out.end()) {
            out.push_back(std::move(canon));
        }
    }
    return out;
}

void NormalizeLauncherPluginConfig(LauncherPluginConfig& launcher_cfg) {
    launcher_cfg.disabled_default_sources =
        NormalizeDisabledDefaultSources(launcher_cfg.disabled_default_sources);

    auto sanitize_root_list = [](const std::vector<LauncherCustomRoot>& src) {
        std::vector<LauncherCustomRoot> out;
        out.reserve(src.size());
        for (const auto& r : src) {
            std::wstring p = r.path;
            while (!p.empty() &&
                   (p.front() == L' ' || p.front() == L'\t' || p.front() == L'\r' ||
                    p.front() == L'\n' || p.front() == L'"')) {
                p.erase(p.begin());
            }
            while (!p.empty() &&
                   (p.back() == L' ' || p.back() == L'\t' || p.back() == L'\r' ||
                    p.back() == L'\n' || p.back() == L'"')) {
                p.pop_back();
            }
            while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
                p.pop_back();
            }
            if (p.size() == 2 && p[1] == L':') {
                p.push_back(L'\\');
            }
            if (p.empty()) {
                continue;
            }
            const int32_t clamped_depth = std::clamp(r.max_depth, 1, 6);
            bool dup = false;
            for (const auto& existing : out) {
                if (::_wcsicmp(existing.path.c_str(), p.c_str()) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out.push_back(LauncherCustomRoot{std::move(p), clamped_depth});
            }
        }
        return out;
    };

    launcher_cfg.scan_roots = sanitize_root_list(launcher_cfg.scan_roots);

    std::vector<LauncherCustomRoot> combined_legacy = launcher_cfg.custom_roots;
    combined_legacy.reserve(launcher_cfg.custom_roots.size() + launcher_cfg.custom_paths.size());
    for (const auto& p : launcher_cfg.custom_paths) {
        combined_legacy.push_back(LauncherCustomRoot{p, 2});
    }
    launcher_cfg.custom_roots = sanitize_root_list(combined_legacy);

    launcher_cfg.custom_paths.clear();
    launcher_cfg.custom_paths.reserve(launcher_cfg.custom_roots.size());
    for (const auto& r : launcher_cfg.custom_roots) {
        launcher_cfg.custom_paths.push_back(r.path);
    }
}

[[nodiscard]] std::string FormatColorRgbaHex(const ColorRgba& c) {
    const auto to_byte = [](float v) noexcept -> unsigned int {
        return static_cast<unsigned int>(std::clamp(std::lround(v * 255.0f), 0L, 255L));
    };
    const unsigned int r = to_byte(c.r);
    const unsigned int g = to_byte(c.g);
    const unsigned int b = to_byte(c.b);
    const unsigned int a = to_byte(c.a);
    char buf[16]{};
    if (a >= 255u) {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
    } else {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X%02X", r, g, b, a);
    }
    return std::string(buf);
}

[[nodiscard]] AppConfig SanitizeAppConfig(AppConfig cfg) {
    if (EqualsIgnoreCaseAscii(cfg.general.language, "en-US")) {
        cfg.general.language = "en-US";
    } else if (EqualsIgnoreCaseAscii(cfg.general.language, "zh-TW")) {
        cfg.general.language = "zh-TW";
    } else if (EqualsIgnoreCaseAscii(cfg.general.language, "zh-CN")) {
        cfg.general.language = "zh-CN";
    } else {
        cfg.general.language = std::string(ToLanguageCode(I18n::DetectSystemLanguage()));
    }
    cfg.general.log_level = NormalizeLogLevelString(cfg.general.log_level);
    cfg.taskbar.height_dip = std::clamp(cfg.taskbar.height_dip, 24, 96);
    cfg.taskbar.half_hidden_height_dip =
        (std::min)(std::clamp(cfg.taskbar.half_hidden_height_dip, 12, 64), cfg.taskbar.height_dip);
    cfg.taskbar.auto_hide_delay_ms = std::clamp(cfg.taskbar.auto_hide_delay_ms, 50u, 5000u);
    cfg.start_menu.grid_columns = 6;
    cfg.start_menu.grid_rows = 6;
    cfg.flyouts.quick_settings_style =
        EqualsIgnoreCaseAscii(cfg.flyouts.quick_settings_style, "bento") ? "bento" : "win11";
    cfg.flyouts.osd_timeout_ms = std::clamp(cfg.flyouts.osd_timeout_ms, 500u, 10000u);
    cfg.flyouts.osd_toast_timeout_ms = std::clamp(cfg.flyouts.osd_toast_timeout_ms, 1000u, 15000u);
    cfg.flyouts.notification_timeout_ms = std::clamp(cfg.flyouts.notification_timeout_ms, 1500u, 30000u);
    cfg.flyouts.notification_dnd_schedule_start_hour %= 24u;
    cfg.flyouts.notification_dnd_schedule_end_hour %= 24u;
    if (cfg.flyouts.notification_dnd_schedule_start_hour == cfg.flyouts.notification_dnd_schedule_end_hour) {
        cfg.flyouts.notification_dnd_schedule_end_hour =
            (cfg.flyouts.notification_dnd_schedule_start_hour + 9u) % 24u;
    }
    {
        static constexpr std::array<std::string_view, 11> kDefaultTileOrder = {
            "wlan", "bluetooth",
            "hotspot", "airplane", "night_light", "keep_awake",
            "project", "cast", "energy_saver", "rotation_lock",
            "accessibility",
        };
        std::vector<std::string> normalized;
        normalized.reserve(kDefaultTileOrder.size());
        for (const auto& id : cfg.flyouts.quick_settings_tile_order) {
            const bool is_known = std::find(kDefaultTileOrder.begin(), kDefaultTileOrder.end(), id) != kDefaultTileOrder.end();
            const bool already = std::find(normalized.begin(), normalized.end(), id) != normalized.end();
            if (is_known && !already) {
                normalized.push_back(id);
            }
        }
        // Prepend missing connectivity tiles so legacy 8-tile configs keep WLAN & Bluetooth at the front.
        size_t front_insert = 0;
        for (std::string_view conn_id : {std::string_view("wlan"), std::string_view("bluetooth")}) {
            if (std::find(normalized.begin(), normalized.end(), conn_id) == normalized.end()) {
                normalized.insert(
                    normalized.begin() + static_cast<std::ptrdiff_t>(front_insert),
                    std::string(conn_id));
                ++front_insert;
            }
        }
        for (std::string_view def_id : kDefaultTileOrder) {
            if (std::find(normalized.begin(), normalized.end(), def_id) == normalized.end()) {
                normalized.emplace_back(def_id);
            }
        }
        cfg.flyouts.quick_settings_tile_order = std::move(normalized);
    }
    cfg.file_manager.large_selection_threshold =
        std::clamp(cfg.file_manager.large_selection_threshold, 1u, 10000u);
    cfg.file_manager.slow_extension_timeout_ms =
        std::clamp(cfg.file_manager.slow_extension_timeout_ms, 20u, 5000u);
    NormalizeLauncherPluginConfig(cfg.launcher_plugin);
    cfg.clipboard_plugin.max_history_items = (cfg.clipboard_plugin.max_history_items == 0u)
        ? 0u
        : std::clamp(cfg.clipboard_plugin.max_history_items, 10u, 1000u);
    cfg.clipboard_plugin.max_image_size_mb =
        std::clamp(cfg.clipboard_plugin.max_image_size_mb, 1u, 100u);
    cfg.clipboard_plugin.ignore_office_delay_render_over_mb =
        std::clamp(cfg.clipboard_plugin.ignore_office_delay_render_over_mb, 1u, 256u);
    cfg.screen_capture_plugin.record_fps =
        (cfg.screen_capture_plugin.record_fps <= 45u)
            ? 30u
            : ((cfg.screen_capture_plugin.record_fps <= 90u) ? 60u : 120u);
    {
        std::string q = cfg.screen_capture_plugin.record_quality;
        for (char& ch : q) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (q == "standard" || q == "high" || q == "original") {
            cfg.screen_capture_plugin.record_quality = std::move(q);
        } else {
            cfg.screen_capture_plugin.record_quality = "original";
        }
    }
    {
        auto normalize_trimmed_lower = [](std::string_view sv) {
            size_t begin = 0;
            size_t end = sv.size();
            while (begin < end &&
                   (sv[begin] == ' ' || sv[begin] == '\t' || sv[begin] == '\r' || sv[begin] == '\n')) {
                ++begin;
            }
            while (end > begin &&
                   (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) {
                --end;
            }
            std::string s(sv.substr(begin, end - begin));
            for (char& ch : s) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            return s;
        };
        std::string enc = normalize_trimmed_lower(cfg.screen_capture_plugin.record_encoder_mode);
        cfg.screen_capture_plugin.record_encoder_mode =
            (enc == "software") ? "software" : "hardware";

        std::string codec = normalize_trimmed_lower(cfg.screen_capture_plugin.record_codec);
        if (codec == "hevc" || codec == "h265") {
            cfg.screen_capture_plugin.record_codec = "hevc";
        } else if (codec == "av1") {
            cfg.screen_capture_plugin.record_codec = "av1";
        } else {
            cfg.screen_capture_plugin.record_codec = "h264";
        }

        cfg.screen_capture_plugin.record_gpu_id =
            normalize_trimmed_lower(cfg.screen_capture_plugin.record_gpu_id);
        if (cfg.screen_capture_plugin.record_gpu_id == "auto") {
            cfg.screen_capture_plugin.record_gpu_id.clear();
        }
    }
    cfg.startup.delay_ms = std::clamp(cfg.startup.delay_ms, 0u, 10000u);
    return cfg;
}

[[nodiscard]] size_t DomainToIndex(ConfigReloadDomain domain) noexcept {
    switch (domain) {
        case ConfigReloadDomain::Config:  return 0;
        case ConfigReloadDomain::Theme:   return 1;
        case ConfigReloadDomain::Pinned:  return 2;
        case ConfigReloadDomain::Hotkeys: return 3;
        default:                          return 0;
    }
}

[[nodiscard]] ThemeConfig ParseThemeConfigFromTable(
    const toml::table& tbl,
    ValidationIssue& issue) {
    ThemeConfig theme{};

    if (const toml::node* mode_node = tbl.get("mode")) {
        if (const auto* mode = mode_node->as_table()) {
            theme.mode.color_mode = ReadEnumField(
                *mode, "color_mode", theme.mode.color_mode, {"system", "dark", "light"}, issue);
            theme.mode.use_system_accent = ReadBoolField(
                *mode, "use_system_accent", theme.mode.use_system_accent, issue);
            ReadHexColorField(
                *mode,
                "custom_accent_color",
                theme.mode.custom_accent_color,
                &theme.mode.custom_accent_color_hex,
                issue);
        } else {
            issue.Record(mode_node, "'[mode]' must be a table");
        }
    }

    if (const toml::node* wp_node = tbl.get("wallpaper")) {
        if (const auto* wp = wp_node->as_table()) {
            theme.wallpaper.mode = ReadEnumField(
                *wp, "mode", theme.wallpaper.mode, {"image", "solid"}, issue);
            theme.wallpaper.fit_mode = ReadEnumField(
                *wp,
                "fit_mode",
                theme.wallpaper.fit_mode,
                {"fill", "fit", "stretch", "tile", "center"},
                issue);
            theme.wallpaper.wallpaper_landscape = ReadWideStringField(
                *wp, "wallpaper_landscape", theme.wallpaper.wallpaper_landscape, issue);
            theme.wallpaper.wallpaper_portrait = ReadWideStringField(
                *wp, "wallpaper_portrait", theme.wallpaper.wallpaper_portrait, issue);
            auto read_history_array = [&](std::string_view key, std::vector<std::wstring>& dst) {
                if (const toml::node* arr_node = wp->get(key)) {
                    if (const auto* arr = arr_node->as_array()) {
                        dst.clear();
                        dst.reserve((std::min)(arr->size(), size_t{5}));
                        for (const toml::node& elem : *arr) {
                            if (dst.size() >= 5u) {
                                break;
                            }
                            if (auto s = elem.value<std::string_view>()) {
                                std::wstring w = FileSystemUtils::Utf8ToWide(*s);
                                if (w.empty()) {
                                    continue;
                                }
                                bool dup = false;
                                for (const auto& cur : dst) {
                                    if (::_wcsicmp(cur.c_str(), w.c_str()) == 0) {
                                        dup = true;
                                        break;
                                    }
                                }
                                if (!dup) {
                                    dst.push_back(std::move(w));
                                }
                            } else {
                                issue.Record(&elem, std::format("'wallpaper.{}' entry expects string", key));
                            }
                        }
                    } else {
                        issue.Record(arr_node, std::format("'wallpaper.{}' expects string array", key));
                    }
                }
            };
            read_history_array("wallpaper_portrait_history", theme.wallpaper.wallpaper_portrait_history);
            theme.wallpaper.lockscreen_landscape = ReadWideStringField(
                *wp, "lockscreen_landscape", theme.wallpaper.lockscreen_landscape, issue);
            theme.wallpaper.lockscreen_portrait = ReadWideStringField(
                *wp, "lockscreen_portrait", theme.wallpaper.lockscreen_portrait, issue);
            read_history_array("lockscreen_portrait_history", theme.wallpaper.lockscreen_portrait_history);
            ReadHexColorField(
                *wp,
                "fallback_solid_color",
                theme.wallpaper.fallback_solid_color,
                &theme.wallpaper.fallback_solid_color_hex,
                issue);
            theme.wallpaper.show_shortcut_arrow = ReadBoolField(
                *wp, "show_shortcut_arrow", theme.wallpaper.show_shortcut_arrow, issue);
        } else {
            issue.Record(wp_node, "'[wallpaper]' must be a table");
        }
    }

    if (const toml::node* mat_node = tbl.get("materials")) {
        if (const auto* mat = mat_node->as_table()) {
            theme.materials.style = ReadEnumField(
                *mat,
                "style",
                "blur",
                {"blur", "win11"},
                issue);
            theme.materials.corner_radius_dip = ReadClampedFloatField(
                *mat, "corner_radius_dip", 8.0f, 0.0f, 32.0f, issue);
        } else {
            issue.Record(mat_node, "'[materials]' must be a table");
        }
    }

    if (const toml::node* typo_node = tbl.get("typography")) {
        if (const auto* typo = typo_node->as_table()) {
            theme.typography.font_family = ReadWideStringField(
                *typo, "font_family", theme.typography.font_family, issue);
            theme.typography.cjk_fallback_font = ReadWideStringField(
                *typo, "cjk_fallback_font", theme.typography.cjk_fallback_font, issue);
            theme.typography.icon_font_family = ReadWideStringField(
                *typo, "icon_font_family", theme.typography.icon_font_family, issue);
            theme.typography.base_font_size_dip = ReadClampedFloatField(
                *typo, "base_font_size_dip", 14.0f, 9.0f, 32.0f, issue);
        } else {
            issue.Record(typo_node, "'[typography]' must be a table");
        }
    }

    if (const toml::node* pal_node = tbl.get("palette")) {
        if (const auto* pal = pal_node->as_table()) {
            if (const toml::node* dark_node = pal->get("dark")) {
                if (const auto* dark_tbl = dark_node->as_table()) {
                    ParsePaletteTable(dark_tbl, theme.dark_palette, issue);
                } else {
                    issue.Record(dark_node, "'[palette.dark]' must be a table");
                }
            }
            if (const toml::node* light_node = pal->get("light")) {
                if (const auto* light_tbl = light_node->as_table()) {
                    ParsePaletteTable(light_tbl, theme.light_palette, issue);
                } else {
                    issue.Record(light_node, "'[palette.light]' must be a table");
                }
            }
        } else {
            issue.Record(pal_node, "'[palette]' must be a table");
        }
    }

    return theme;
}

} // namespace

std::vector<LauncherDefaultScanSource> QueryDefaultLauncherScanSources() {
    auto query_known_folder = [](const KNOWNFOLDERID& rfid) -> std::wstring {
        PWSTR raw_path = nullptr;
        std::wstring result;
        if (SUCCEEDED(::SHGetKnownFolderPath(rfid, KF_FLAG_DEFAULT, nullptr, &raw_path)) &&
            raw_path != nullptr) {
            result.assign(raw_path);
        }
        if (raw_path != nullptr) {
            ::CoTaskMemFree(raw_path);
        }
        return result;
    };

    auto normalize_dir = [](std::wstring p) -> std::wstring {
        p = os::ProcessLauncher::ExpandEnvStrings(p);
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
            p.pop_back();
        }
        if (p.size() == 2 && p[1] == L':') {
            p.push_back(L'\\');
        }
        return p;
    };

    std::vector<LauncherDefaultScanSource> sources;
    sources.reserve(4);
    auto add_src = [&](std::string id, std::wstring path, int32_t depth) {
        if (!path.empty()) {
            sources.push_back(LauncherDefaultScanSource{std::move(id), std::move(path), depth});
        }
    };

    add_src("common_programs", normalize_dir(query_known_folder(FOLDERID_CommonPrograms)), 4);
    add_src("user_programs", normalize_dir(query_known_folder(FOLDERID_Programs)), 4);
    add_src("public_desktop", normalize_dir(query_known_folder(FOLDERID_PublicDesktop)), 1);
    add_src("user_desktop", normalize_dir(query_known_folder(FOLDERID_Desktop)), 1);
    return sources;
}

std::vector<LauncherCustomRoot> ResolveEffectiveLauncherScanRoots(
    const LauncherPluginConfig& launcher_cfg) {
    auto normalize_expanded = [](std::wstring p) -> std::wstring {
        while (!p.empty() && (p.front() == L' ' || p.front() == L'\t' || p.front() == L'"')) {
            p.erase(p.begin());
        }
        while (!p.empty() && (p.back() == L' ' || p.back() == L'\t' || p.back() == L'"')) {
            p.pop_back();
        }
        p = os::ProcessLauncher::ExpandEnvStrings(p);
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
            p.pop_back();
        }
        if (p.size() == 2 && p[1] == L':') {
            p.push_back(L'\\');
        }
        return p;
    };

    std::vector<LauncherCustomRoot> result;
    if (launcher_cfg.scan_roots_customized) {
        result.reserve(launcher_cfg.scan_roots.size());
        for (const auto& r : launcher_cfg.scan_roots) {
            std::wstring norm = normalize_expanded(r.path);
            if (norm.empty()) {
                continue;
            }
            const int32_t depth = std::clamp(r.max_depth, 1, 6);
            bool dup = false;
            for (const auto& existing : result) {
                if (::_wcsicmp(existing.path.c_str(), norm.c_str()) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                result.push_back(LauncherCustomRoot{std::move(norm), depth});
            }
        }
        return result;
    }

    const auto defaults = QueryDefaultLauncherScanSources();
    result.reserve(defaults.size() + launcher_cfg.custom_roots.size() + launcher_cfg.custom_paths.size());

    auto is_disabled = [&](std::string_view src_id) noexcept -> bool {
        for (const auto& dis : launcher_cfg.disabled_default_sources) {
            if (EqualsIgnoreCaseAscii(dis, src_id)) {
                return true;
            }
        }
        return false;
    };

    auto append_merged = [&](std::wstring raw_path, int32_t depth) {
        std::wstring norm = normalize_expanded(std::move(raw_path));
        if (norm.empty()) {
            return;
        }
        const int32_t clamped = std::clamp(depth, 1, 6);
        for (auto& existing : result) {
            if (::_wcsicmp(existing.path.c_str(), norm.c_str()) == 0) {
                existing.max_depth = (std::max)(existing.max_depth, clamped);
                return;
            }
        }
        result.push_back(LauncherCustomRoot{std::move(norm), clamped});
    };

    for (const auto& src : defaults) {
        if (!is_disabled(src.id)) {
            append_merged(src.path, src.max_depth);
        }
    }
    for (const auto& r : launcher_cfg.custom_roots) {
        append_merged(r.path, r.max_depth);
    }
    for (const auto& p : launcher_cfg.custom_paths) {
        append_merged(p, 2);
    }
    return result;
}

bool AreLauncherScanRootsDefault(const LauncherPluginConfig& launcher_cfg) {
    if (!launcher_cfg.scan_roots_customized &&
        launcher_cfg.disabled_default_sources.empty() &&
        launcher_cfg.custom_roots.empty() &&
        launcher_cfg.custom_paths.empty()) {
        return true;
    }

    const auto effective = ResolveEffectiveLauncherScanRoots(launcher_cfg);
    const auto defaults = QueryDefaultLauncherScanSources();
    if (effective.size() != defaults.size()) {
        return false;
    }
    for (size_t i = 0; i < defaults.size(); ++i) {
        if (effective[i].max_depth != defaults[i].max_depth ||
            ::_wcsicmp(effective[i].path.c_str(), defaults[i].path.c_str()) != 0) {
            return false;
        }
    }
    return true;
}

ConfigCenter::ConfigCenter() = default;

ConfigCenter::~ConfigCenter() {
    Shutdown();
}

bool ConfigCenter::Initialize(
    EventBus* event_bus,
    const std::filesystem::path& explicit_config_dir,
    bool start_hot_reload_watcher) {
    Shutdown();

    event_bus_ = event_bus;
    ResolveDirectories(explicit_config_dir);
    EnsureDefaultConfigFilesDeployed();

    ReloadDomains(
        ConfigReloadDomain::Config |
        ConfigReloadDomain::Theme |
        ConfigReloadDomain::Pinned |
        ConfigReloadDomain::Hotkeys,
        /*notify_listeners=*/false);

    if (start_hot_reload_watcher) {
        StartWatcherThread();
    }
    return true;
}

void ConfigCenter::Shutdown() noexcept {
    StopWatcherThread();
}

void ConfigCenter::SetReloadCallback(ReloadCallback callback) {
    std::unique_lock<std::shared_mutex> lock(data_mutex_);
    reload_callback_ = std::move(callback);
}

std::filesystem::path ConfigCenter::GetConfigTomlPath() const {
    return config_dir_ / kConfigTomlFileName;
}

std::filesystem::path ConfigCenter::GetThemeTomlPath() const {
    return config_dir_ / kThemeTomlFileName;
}

std::filesystem::path ConfigCenter::GetPinnedTomlPath() const {
    return config_dir_ / kPinnedTomlFileName;
}

std::filesystem::path ConfigCenter::GetHotkeysTomlPath() const {
    return config_dir_ / kHotkeysTomlFileName;
}

AppConfig ConfigCenter::GetConfig() const {
    std::shared_lock<std::shared_mutex> lock(data_mutex_);
    return app_config_;
}

ThemeConfig ConfigCenter::GetThemeConfig() const {
    std::shared_lock<std::shared_mutex> lock(data_mutex_);
    return theme_config_;
}

PinnedConfig ConfigCenter::GetPinnedConfig() const {
    std::shared_lock<std::shared_mutex> lock(data_mutex_);
    return pinned_config_;
}

HotkeysConfig ConfigCenter::GetHotkeysConfig() const {
    std::shared_lock<std::shared_mutex> lock(data_mutex_);
    return hotkeys_config_;
}

void ConfigCenter::ResolveDirectories(const std::filesystem::path& explicit_config_dir) {
    if (!explicit_config_dir.empty()) {
        is_portable_mode_ = true;
        config_dir_ = explicit_config_dir;
        const std::filesystem::path parent = explicit_config_dir.parent_path();
        state_dir_ = parent / kStateSubDirName;
        cache_dir_ = parent / kCacheSubDirName;
        icons_cache_dir_ = parent / kIconsCacheSubDirName;
    } else {
        bool is_portable = false;
        const std::filesystem::path cfg_root =
            FileSystemUtils::ResolveConfigRootDirectory(&is_portable);
        const std::filesystem::path local_root =
            FileSystemUtils::ResolveLocalStateRootDirectory(nullptr);

        is_portable_mode_ = is_portable;
        config_dir_ = cfg_root / kConfigSubDirName;
        state_dir_ = local_root / kStateSubDirName;
        cache_dir_ = local_root / kCacheSubDirName;
        icons_cache_dir_ = local_root / kIconsCacheSubDirName;
    }

    (void)FileSystemUtils::EnsureDirectoryExists(config_dir_);
    (void)FileSystemUtils::EnsureDirectoryExists(state_dir_);
    (void)FileSystemUtils::EnsureDirectoryExists(cache_dir_);
    (void)FileSystemUtils::EnsureDirectoryExists(icons_cache_dir_);
}

void ConfigCenter::EnsureDefaultConfigFilesDeployed() const {
    DeploySingleDefaultFile(GetConfigTomlPath(), kConfigTomlFileName, kDefaultConfigTomlTemplate);
    DeploySingleDefaultFile(GetThemeTomlPath(), kThemeTomlFileName, kDefaultThemeTomlTemplate);
    DeploySingleDefaultFile(GetPinnedTomlPath(), kPinnedTomlFileName, kDefaultPinnedTomlTemplate);
    DeploySingleDefaultFile(GetHotkeysTomlPath(), kHotkeysTomlFileName, kDefaultHotkeysTomlTemplate);
}

std::string ConfigCenter::LoadDefaultTemplateContent(
    std::wstring_view file_name,
    std::string_view builtin_template) const {
    auto replace_toml_value = [](std::string& content,
                                 std::string_view target_section,
                                 std::string_view key,
                                 std::string_view new_value) {
        std::string current_section;
        size_t pos = 0;
        while (pos < content.size()) {
            size_t line_end = content.find('\n', pos);
            const size_t next_pos = (line_end == std::string::npos) ? content.size() : (line_end + 1);
            if (line_end == std::string::npos) {
                line_end = content.size();
            }
            size_t content_end = line_end;
            if (content_end > pos && content[content_end - 1] == '\r') {
                --content_end;
            }

            size_t i = pos;
            while (i < content_end && (content[i] == ' ' || content[i] == '\t')) {
                ++i;
            }
            if (i < content_end && content[i] == '[') {
                size_t close = content.find(']', i + 1);
                if (close != std::string::npos && close < content_end) {
                    current_section.assign(content.data() + i, close - i + 1);
                }
            } else if ((target_section.empty() || current_section == target_section) &&
                       (content_end - i) > key.size() &&
                       std::string_view(content.data() + i, key.size()) == key) {
                size_t after_key = i + key.size();
                while (after_key < content_end && (content[after_key] == ' ' || content[after_key] == '\t')) {
                    ++after_key;
                }
                if (after_key < content_end && content[after_key] == '=') {
                    size_t val_start = after_key + 1;
                    while (val_start < content_end && (content[val_start] == ' ' || content[val_start] == '\t')) {
                        ++val_start;
                    }
                    bool in_quotes = false;
                    size_t comment_pos = content_end;
                    for (size_t j = val_start; j < content_end; ++j) {
                        if (content[j] == '"' && (j == val_start || content[j - 1] != '\\')) {
                            in_quotes = !in_quotes;
                        } else if (!in_quotes && content[j] == '#') {
                            comment_pos = j;
                            break;
                        }
                    }
                    size_t val_end = comment_pos;
                    while (val_end > val_start && (content[val_end - 1] == ' ' || content[val_end - 1] == '\t')) {
                        --val_end;
                    }
                    if (val_start <= val_end) {
                        content.replace(val_start, val_end - val_start, new_value);
                        return;
                    }
                }
            }
            pos = next_pos;
        }
    };

    auto query_hkcu_dword = [](const wchar_t* sub_key, const wchar_t* val_name) noexcept -> std::optional<DWORD> {
        DWORD val = 0;
        DWORD cb = sizeof(val);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                sub_key,
                val_name,
                RRF_RT_REG_DWORD,
                nullptr,
                &val,
                &cb) == ERROR_SUCCESS &&
            cb == sizeof(DWORD)) {
            return val;
        }
        return std::nullopt;
    };

    auto query_hkcu_sz = [](const wchar_t* sub_key, const wchar_t* val_name) -> std::optional<std::wstring> {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(buf);
        if (::RegGetValueW(
                HKEY_CURRENT_USER,
                sub_key,
                val_name,
                RRF_RT_REG_SZ,
                nullptr,
                buf,
                &cb) == ERROR_SUCCESS) {
            buf[std::size(buf) - 1] = L'\0';
            return std::wstring(buf);
        }
        return std::nullopt;
    };

    auto apply_initial_system_inheritance = [&](std::string& content) {
        if (file_name == kConfigTomlFileName) {
            // 1. UI Language
            std::string lang_lit = "\"";
            lang_lit.append(ToLanguageCode(I18n::DetectSystemLanguage()));
            lang_lit.push_back('"');
            replace_toml_value(content, "[general]", "language", lang_lit);

            // 2. Desktop system icons (inherit current Windows HideDesktopIcons state)
            auto query_desktop_icon_shown = [&](const wchar_t* clsid, bool win_default_shown) noexcept -> bool {
                if (const auto v = query_hkcu_dword(
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel",
                        clsid);
                    v.has_value()) {
                    return (*v == 0u);
                }
                if (const auto v = query_hkcu_dword(
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\ClassicStartMenu",
                        clsid);
                    v.has_value()) {
                    return (*v == 0u);
                }
                return win_default_shown;
            };
            replace_toml_value(content, "[desktop]", "show_this_pc",
                query_desktop_icon_shown(L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}", false) ? "true" : "false");
            replace_toml_value(content, "[desktop]", "show_recycle_bin",
                query_desktop_icon_shown(L"{645FF040-5081-101B-9F08-00AA002F954E}", true) ? "true" : "false");
            replace_toml_value(content, "[desktop]", "show_control_panel",
                query_desktop_icon_shown(L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", false) ? "true" : "false");
            replace_toml_value(content, "[desktop]", "show_user_folder",
                query_desktop_icon_shown(L"{59031a47-3f72-44a7-89c5-5595fe6b30ee}", false) ? "true" : "false");
            replace_toml_value(content, "[desktop]", "show_network",
                query_desktop_icon_shown(L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}", false) ? "true" : "false");

            // 3. Taskbar visibility (auto-hide vs always visible), alignment & multi-monitor state
            bool taskbar_auto_hide = false;
            BYTE stuck_buf[64]{};
            DWORD stuck_cb = sizeof(stuck_buf);
            if (::RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StuckRects3",
                    L"Settings",
                    RRF_RT_REG_BINARY,
                    nullptr,
                    stuck_buf,
                    &stuck_cb) == ERROR_SUCCESS &&
                stuck_cb >= 9u) {
                taskbar_auto_hide = ((stuck_buf[8] & 0x01u) != 0u);
            } else {
                APPBARDATA abd{};
                abd.cbSize = sizeof(abd);
                const UINT_PTR state = ::SHAppBarMessage(ABM_GETSTATE, &abd);
                taskbar_auto_hide = ((state & ABS_AUTOHIDE) != 0);
            }
            replace_toml_value(content, "[taskbar]", "visibility_mode",
                taskbar_auto_hide ? "\"auto_hide\"" : "\"always_visible\"");

            constexpr wchar_t kAdvSubKey[] =
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
            if (const auto align = query_hkcu_dword(kAdvSubKey, L"TaskbarAl"); align.has_value()) {
                replace_toml_value(content, "[taskbar]", "alignment",
                    (*align == 0u) ? "\"left\"" : "\"center\"");
            }
            if (const auto mm_enabled = query_hkcu_dword(kAdvSubKey, L"MMTaskbarEnabled"); mm_enabled.has_value()) {
                replace_toml_value(content, "[taskbar]", "show_on_secondary_monitors",
                    (*mm_enabled != 0u) ? "true" : "false");
            }
            if (const auto mm_mode = query_hkcu_dword(kAdvSubKey, L"MMTaskbarMode"); mm_mode.has_value()) {
                replace_toml_value(content, "[taskbar]", "multi_monitor_filter",
                    (*mm_mode == 1u || *mm_mode == 2u) ? "\"current_monitor_only\"" : "\"all_monitors\"");
            }
            if (const auto show_tv = query_hkcu_dword(kAdvSubKey, L"ShowTaskViewButton"); show_tv.has_value()) {
                replace_toml_value(content, "[taskbar]", "show_task_view_button",
                    (*show_tv != 0u) ? "true" : "false");
            }
            if (const auto show_sec = query_hkcu_dword(kAdvSubKey, L"ShowSecondsInSystemClock"); show_sec.has_value()) {
                replace_toml_value(content, "[taskbar]", "show_clock_seconds",
                    (*show_sec != 0u) ? "true" : "false");
            }

            // 4. Calendar first day of week
            if (const auto first_dow = query_hkcu_sz(L"Control Panel\\International", L"iFirstDayOfWeek");
                first_dow.has_value()) {
                replace_toml_value(content, "[flyouts]", "calendar_first_day_of_week",
                    (*first_dow == L"6") ? "\"sunday\"" : "\"monday\"");
            }

            // 5. File Manager visibility options
            if (const auto hide_ext = query_hkcu_dword(kAdvSubKey, L"HideFileExt"); hide_ext.has_value()) {
                replace_toml_value(content, "[file_manager]", "show_file_extensions",
                    (*hide_ext == 0u) ? "true" : "false");
            }
            if (const auto hidden = query_hkcu_dword(kAdvSubKey, L"Hidden"); hidden.has_value()) {
                replace_toml_value(content, "[file_manager]", "show_hidden_files",
                    (*hidden == 1u) ? "true" : "false");
            }
            if (const auto super_hidden = query_hkcu_dword(kAdvSubKey, L"ShowSuperHidden"); super_hidden.has_value()) {
                replace_toml_value(content, "[file_manager]", "show_super_hidden_files",
                    (*super_hidden == 1u) ? "true" : "false");
            }
        } else if (file_name == kThemeTomlFileName) {
            // Inherit Windows wallpaper fit mode & explicit solid-color background state
            const auto tile_wp = query_hkcu_sz(L"Control Panel\\Desktop", L"TileWallpaper");
            const auto style_wp = query_hkcu_sz(L"Control Panel\\Desktop", L"WallpaperStyle");
            if (tile_wp.has_value() && *tile_wp == L"1") {
                replace_toml_value(content, "[wallpaper]", "fit_mode", "\"tile\"");
            } else if (style_wp.has_value()) {
                if (*style_wp == L"6") {
                    replace_toml_value(content, "[wallpaper]", "fit_mode", "\"fit\"");
                } else if (*style_wp == L"2") {
                    replace_toml_value(content, "[wallpaper]", "fit_mode", "\"stretch\"");
                } else if (*style_wp == L"0") {
                    replace_toml_value(content, "[wallpaper]", "fit_mode", "\"center\"");
                } else {
                    replace_toml_value(content, "[wallpaper]", "fit_mode", "\"fill\"");
                }
            }

            const auto bg_type = query_hkcu_dword(
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
                L"BackgroundType");
            const auto reg_wp = query_hkcu_sz(L"Control Panel\\Desktop", L"WallPaper");
            if (bg_type.has_value() && *bg_type == 1u && (!reg_wp.has_value() || reg_wp->empty())) {
                replace_toml_value(content, "[wallpaper]", "mode", "\"solid\"");
                if (const auto bg_rgb = query_hkcu_sz(L"Control Panel\\Colors", L"Background");
                    bg_rgb.has_value()) {
                    unsigned int r = 0, g = 0, b = 0;
                    if (std::swscanf(bg_rgb->c_str(), L"%u %u %u", &r, &g, &b) == 3 &&
                        r <= 255u && g <= 255u && b <= 255u) {
                        char hex_buf[16]{};
                        std::snprintf(hex_buf, sizeof(hex_buf), "\"#%02X%02X%02X\"", r, g, b);
                        replace_toml_value(content, "[wallpaper]", "fallback_solid_color", hex_buf);
                    }
                }
            }
        }
    };

    std::error_code ec;
    const std::filesystem::path exe_dir = FileSystemUtils::GetExecutableDirectory();
    const std::filesystem::path candidate_paths[] = {
        exe_dir / L"resources" / L"config_defaults" / file_name,
        exe_dir.parent_path() / L"resources" / L"config_defaults" / file_name,
    };

    for (const auto& candidate : candidate_paths) {
        std::string external_content;
        if (std::filesystem::exists(candidate, ec) &&
            FileSystemUtils::ReadTextFileUtf8(candidate, external_content) &&
            !external_content.empty()) {
            apply_initial_system_inheritance(external_content);
            return external_content;
        }
    }

    std::string content(builtin_template);
    apply_initial_system_inheritance(content);
    return content;
}

void ConfigCenter::DeploySingleDefaultFile(
    const std::filesystem::path& target_path,
    std::wstring_view file_name,
    std::string_view builtin_template) const {
    std::error_code ec;
    const bool already_exists = std::filesystem::exists(target_path, ec);
    if (ec || already_exists) {
        return;
    }

    const std::string content = LoadDefaultTemplateContent(file_name, builtin_template);
    (void)FileSystemUtils::WriteTextFileAtomic(target_path, content);
}

ConfigReloadDomain ConfigCenter::ReloadDomains(
    ConfigReloadDomain domains_to_reload, bool notify_listeners) {
    ConfigReloadDomain changed_mask = ConfigReloadDomain::None;
    bool view_options_changed = false;
    events::ShellViewOptionsChangedEvent view_event{};
    bool item_checkboxes_changed = false;
    events::ItemCheckboxesChangedEvent item_checkboxes_event{};
    uint32_t pinned_affected_areas = 0;

    if (HasReloadDomain(domains_to_reload, ConfigReloadDomain::Config)) {
        AppConfig parsed = GetConfig();
        if (ParseConfigTomlFile(GetConfigTomlPath(), parsed, notify_listeners)) {
            std::unique_lock<std::shared_mutex> lock(data_mutex_);
            if (parsed != app_config_ || !notify_listeners) {
                if (parsed.file_manager.show_file_extensions != app_config_.file_manager.show_file_extensions ||
                    parsed.file_manager.show_hidden_files != app_config_.file_manager.show_hidden_files ||
                    parsed.file_manager.show_super_hidden_files != app_config_.file_manager.show_super_hidden_files) {
                    view_options_changed = true;
                    view_event.showFileExtensions = parsed.file_manager.show_file_extensions;
                    view_event.showHiddenFiles = parsed.file_manager.show_hidden_files;
                    view_event.showSuperHiddenFiles = parsed.file_manager.show_super_hidden_files;
                }
                if (parsed.file_manager.show_item_checkboxes != app_config_.file_manager.show_item_checkboxes) {
                    item_checkboxes_changed = true;
                    item_checkboxes_event.showItemCheckboxes = parsed.file_manager.show_item_checkboxes;
                }
                app_config_ = std::move(parsed);
                I18n::SetLanguageByCode(app_config_.general.language);
                changed_mask |= ConfigReloadDomain::Config;
            }
        }
    }

    if (HasReloadDomain(domains_to_reload, ConfigReloadDomain::Theme)) {
        ThemeConfig parsed = GetThemeConfig();
        if (ParseThemeTomlFile(GetThemeTomlPath(), parsed, notify_listeners)) {
            std::unique_lock<std::shared_mutex> lock(data_mutex_);
            if (parsed != theme_config_ || !notify_listeners) {
                theme_config_ = std::move(parsed);
                changed_mask |= ConfigReloadDomain::Theme;
            }
        }
    }

    if (HasReloadDomain(domains_to_reload, ConfigReloadDomain::Pinned)) {
        PinnedConfig parsed = GetPinnedConfig();
        if (ParsePinnedTomlFile(GetPinnedTomlPath(), parsed, notify_listeners)) {
            std::unique_lock<std::shared_mutex> lock(data_mutex_);
            if (parsed != pinned_config_ || !notify_listeners) {
                if (parsed.start_menu_items != pinned_config_.start_menu_items) {
                    pinned_affected_areas |= static_cast<uint32_t>(events::PinTargetArea::StartMenu);
                }
                if (parsed.taskbar_items != pinned_config_.taskbar_items) {
                    pinned_affected_areas |= static_cast<uint32_t>(events::PinTargetArea::Taskbar);
                }
                if (parsed.quick_access_items != pinned_config_.quick_access_items) {
                    pinned_affected_areas |= static_cast<uint32_t>(events::PinTargetArea::QuickAccess);
                }
                pinned_config_ = std::move(parsed);
                changed_mask |= ConfigReloadDomain::Pinned;
            }
        }
    }

    if (HasReloadDomain(domains_to_reload, ConfigReloadDomain::Hotkeys)) {
        HotkeysConfig parsed = GetHotkeysConfig();
        if (ParseHotkeysTomlFile(GetHotkeysTomlPath(), parsed, notify_listeners)) {
            std::unique_lock<std::shared_mutex> lock(data_mutex_);
            if (parsed != hotkeys_config_ || !notify_listeners) {
                hotkeys_config_ = std::move(parsed);
                changed_mask |= ConfigReloadDomain::Hotkeys;
            }
        }
    }

    if (notify_listeners && changed_mask != ConfigReloadDomain::None) {
        ReloadCallback cb_copy;
        {
            std::shared_lock<std::shared_mutex> lock(data_mutex_);
            cb_copy = reload_callback_;
        }

        auto dispatch_notifications = [bus = event_bus_,
                                       cb_copy = std::move(cb_copy),
                                       changed_mask,
                                       view_options_changed,
                                       view_event,
                                       item_checkboxes_changed,
                                       item_checkboxes_event,
                                       pinned_affected_areas]() {
            if (bus != nullptr) {
                if (view_options_changed) {
                    bus->Publish(view_event);
                }
                if (item_checkboxes_changed) {
                    bus->Publish(item_checkboxes_event);
                }
                if (pinned_affected_areas != 0) {
                    bus->Publish(events::PinnedItemsChangedEvent{pinned_affected_areas});
                }
                bus->Publish(events::ConfigReloadedEvent{changed_mask});
            }
            if (cb_copy) {
                cb_copy(changed_mask);
            }
        };

        if (event_bus_ != nullptr && !event_bus_->IsMainThread()) {
            event_bus_->PostCallbackToMainThread(std::move(dispatch_notifications));
        } else {
            dispatch_notifications();
        }
    }

    return changed_mask;
}

bool ConfigCenter::ReadTomlFileBounded(
    const std::filesystem::path& path,
    std::wstring_view file_name,
    std::string& out_utf8,
    bool report_osd_on_error) {
    out_utf8.clear();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return false;
    }

    const uintmax_t fsize = std::filesystem::file_size(path, ec);
    if (!ec && fsize > kMaxTomlFileBytes) {
        if (report_osd_on_error) {
            ReportConfigIssueOsd(
                events::MiniOsdKind::ToastError,
                file_name,
                1,
                "Configuration file exceeds 4 MB safety limit");
        }
        return false;
    }

    // Retry briefly in case a text editor or antivirus holds a transient write lock.
    for (uint32_t attempt = 0; attempt < 3; ++attempt) {
        if (FileSystemUtils::ReadTextFileUtf8(path, out_utf8)) {
            if (out_utf8.size() > kMaxTomlFileBytes) {
                out_utf8.clear();
                if (report_osd_on_error) {
                    ReportConfigIssueOsd(
                        events::MiniOsdKind::ToastError,
                        file_name,
                        1,
                        "Configuration file exceeds 4 MB safety limit");
                }
                return false;
            }
            return true;
        }
        if (attempt + 1 < 3) {
            ::Sleep(15u * (attempt + 1u));
        }
    }
    return false;
}

bool ConfigCenter::ParseConfigTomlFile(
    const std::filesystem::path& path,
    AppConfig& out_config,
    bool report_osd_on_error) {
    std::string utf8_text;
    if (!ReadTomlFileBounded(path, kConfigTomlFileName, utf8_text, report_osd_on_error)) {
        return false;
    }

    toml::table tbl;
    try {
        tbl = toml::parse(utf8_text, path.wstring());
    } catch (const toml::parse_error& err) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(
                kConfigTomlFileName,
                static_cast<int64_t>(err.source().begin.line),
                err.description());
        }
        return false;
    } catch (const std::exception& ex) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(kConfigTomlFileName, 1, ex.what());
        }
        return false;
    }

    ValidationIssue issue;
    AppConfig cfg{};
    cfg.general.language = std::string(ToLanguageCode(I18n::DetectSystemLanguage()));

    if (const toml::node* gen_node = tbl.get("general")) {
        if (const auto* gen = gen_node->as_table()) {
            cfg.general.language = ReadEnumField(
                *gen, "language", cfg.general.language, {"zh-CN", "zh-TW", "en-US"}, issue);
            cfg.general.log_level = ReadEnumField(
                *gen, "log_level", cfg.general.log_level, {"off", "error", "warn", "info", "debug"}, issue);
            cfg.general.auto_check_updates = ReadBoolField(
                *gen, "auto_check_updates", cfg.general.auto_check_updates, issue);
            cfg.general.ignored_update_version = ReadStringField(
                *gen, "ignored_update_version", cfg.general.ignored_update_version, issue);
            cfg.general.power_saver_auto_disable_on_ac = ReadBoolField(
                *gen,
                "power_saver_auto_disable_on_ac",
                cfg.general.power_saver_auto_disable_on_ac,
                issue);
        } else {
            issue.Record(gen_node, "'[general]' must be a table");
        }
    }

    if (const toml::node* desk_node = tbl.get("desktop")) {
        if (const auto* desk = desk_node->as_table()) {
            cfg.desktop.default_show_icons = ReadBoolField(
                *desk, "default_show_icons", cfg.desktop.default_show_icons, issue);
            cfg.desktop.default_auto_arrange = ReadBoolField(
                *desk, "default_auto_arrange", cfg.desktop.default_auto_arrange, issue);
            cfg.desktop.default_align_to_grid = ReadBoolField(
                *desk, "default_align_to_grid", cfg.desktop.default_align_to_grid, issue);
            cfg.desktop.default_icon_size_tier = ReadEnumField(
                *desk,
                "default_icon_size_tier",
                cfg.desktop.default_icon_size_tier,
                {"small", "medium", "large", "extra_large"},
                issue);
            cfg.desktop.default_sort_by = ReadEnumField(
                *desk,
                "default_sort_by",
                cfg.desktop.default_sort_by,
                {"name", "size", "type", "date_modified"},
                issue);
            cfg.desktop.default_sort_ascending = ReadBoolField(
                *desk, "default_sort_ascending", cfg.desktop.default_sort_ascending, issue);
            cfg.desktop.show_this_pc = ReadBoolField(
                *desk, "show_this_pc", cfg.desktop.show_this_pc, issue);
            cfg.desktop.show_recycle_bin = ReadBoolField(
                *desk, "show_recycle_bin", cfg.desktop.show_recycle_bin, issue);
            cfg.desktop.show_control_panel = ReadBoolField(
                *desk, "show_control_panel", cfg.desktop.show_control_panel, issue);
            cfg.desktop.show_user_folder = ReadBoolField(
                *desk, "show_user_folder", cfg.desktop.show_user_folder, issue);
            cfg.desktop.show_network = ReadBoolField(
                *desk, "show_network", cfg.desktop.show_network, issue);
        } else {
            issue.Record(desk_node, "'[desktop]' must be a table");
        }
    }

    if (const toml::node* tb_node = tbl.get("taskbar")) {
        if (const auto* tb = tb_node->as_table()) {
            cfg.taskbar.visibility_mode = ReadEnumField(
                *tb,
                "visibility_mode",
                cfg.taskbar.visibility_mode,
                {"always_visible", "half_hidden", "auto_hide"},
                issue);
            cfg.taskbar.alignment = ReadEnumField(
                *tb, "alignment", cfg.taskbar.alignment, {"center", "left"}, issue);
            cfg.taskbar.height_dip = ReadClampedIntField<int32_t>(
                *tb, "height_dip", cfg.taskbar.height_dip, 24, 96, issue);
            cfg.taskbar.half_hidden_height_dip = ReadClampedIntField<int32_t>(
                *tb,
                "half_hidden_height_dip",
                cfg.taskbar.half_hidden_height_dip,
                12,
                (std::min)(64, cfg.taskbar.height_dip),
                issue);
            cfg.taskbar.auto_hide_delay_ms = ReadClampedIntField<uint32_t>(
                *tb, "auto_hide_delay_ms", cfg.taskbar.auto_hide_delay_ms, 50, 5000, issue);
            cfg.taskbar.show_on_secondary_monitors = ReadBoolField(
                *tb, "show_on_secondary_monitors", cfg.taskbar.show_on_secondary_monitors, issue);
            cfg.taskbar.multi_monitor_filter = ReadEnumField(
                *tb,
                "multi_monitor_filter",
                cfg.taskbar.multi_monitor_filter,
                {"all_monitors", "current_monitor_only"},
                issue);
            cfg.taskbar.touch_keyboard_icon = ReadEnumField(
                *tb,
                "touch_keyboard_icon",
                cfg.taskbar.touch_keyboard_icon,
                {"auto", "always", "never"},
                issue);
            cfg.taskbar.show_task_view_button = ReadBoolField(
                *tb, "show_task_view_button", cfg.taskbar.show_task_view_button, issue);
            cfg.taskbar.enable_alt_tab_switcher = ReadBoolField(
                *tb, "enable_alt_tab_switcher", cfg.taskbar.enable_alt_tab_switcher, issue);
            cfg.taskbar.show_clock_seconds = ReadBoolField(
                *tb, "show_clock_seconds", cfg.taskbar.show_clock_seconds, issue);
            cfg.taskbar.clock_date_format = ReadEnumField(
                *tb,
                "clock_date_format",
                cfg.taskbar.clock_date_format,
                {
                    "yyyy/MM/dd",
                    "yyyy-MM-dd",
                    "yyyy.MM.dd",
                    "yy/MM/dd",
                    "MM/dd/yyyy",
                    "MM/dd",
                    "MM/dd_weekday",
                },
                issue);
            cfg.taskbar.clock_date_pad_zero = ReadBoolField(
                *tb, "clock_date_pad_zero", cfg.taskbar.clock_date_pad_zero, issue);
        } else {
            issue.Record(tb_node, "'[taskbar]' must be a table");
        }
    }

    // Start Menu grid is locked to 6x6 (36 items per page).
    if (const toml::node* sm_node = tbl.get("start_menu")) {
        if (const auto* sm = sm_node->as_table()) {
            cfg.start_menu.grid_columns = ReadClampedIntField<int32_t>(
                *sm, "grid_columns", 6, 6, 6, issue);
            cfg.start_menu.grid_rows = ReadClampedIntField<int32_t>(
                *sm, "grid_rows", 6, 6, 6, issue);
            cfg.start_menu.hide_user_avatar = ReadBoolField(
                *sm, "hide_user_avatar", cfg.start_menu.hide_user_avatar, issue);
            cfg.start_menu.hide_user_name = ReadBoolField(
                *sm, "hide_user_name", cfg.start_menu.hide_user_name, issue);
        } else {
            issue.Record(sm_node, "'[start_menu]' must be a table");
        }
    }

    if (const toml::node* fly_node = tbl.get("flyouts")) {
        if (const auto* fly = fly_node->as_table()) {
            cfg.flyouts.quick_settings_style = ReadEnumField(
                *fly,
                "quick_settings_style",
                cfg.flyouts.quick_settings_style,
                {"bento", "win11"},
                issue);
            cfg.flyouts.calendar_first_day_of_week = ReadEnumField(
                *fly,
                "calendar_first_day_of_week",
                cfg.flyouts.calendar_first_day_of_week,
                {"monday", "sunday"},
                issue);
            cfg.flyouts.osd_timeout_ms = ReadClampedIntField<uint32_t>(
                *fly, "osd_timeout_ms", cfg.flyouts.osd_timeout_ms, 500, 10000, issue);
            cfg.flyouts.osd_toast_timeout_ms = ReadClampedIntField<uint32_t>(
                *fly, "osd_toast_timeout_ms", cfg.flyouts.osd_toast_timeout_ms, 1000, 15000, issue);
            cfg.flyouts.notifications_enabled = ReadBoolField(
                *fly, "notifications_enabled", cfg.flyouts.notifications_enabled, issue);
            cfg.flyouts.notification_sound_enabled = ReadBoolField(
                *fly, "notification_sound_enabled", cfg.flyouts.notification_sound_enabled, issue);
            cfg.flyouts.notification_do_not_disturb = ReadBoolField(
                *fly, "notification_do_not_disturb", cfg.flyouts.notification_do_not_disturb, issue);
            cfg.flyouts.notification_dnd_schedule_enabled = ReadBoolField(
                *fly,
                "notification_dnd_schedule_enabled",
                cfg.flyouts.notification_dnd_schedule_enabled,
                issue);
            cfg.flyouts.notification_dnd_schedule_start_hour = ReadClampedIntField<uint32_t>(
                *fly,
                "notification_dnd_schedule_start_hour",
                cfg.flyouts.notification_dnd_schedule_start_hour,
                0,
                23,
                issue);
            cfg.flyouts.notification_dnd_schedule_end_hour = ReadClampedIntField<uint32_t>(
                *fly,
                "notification_dnd_schedule_end_hour",
                cfg.flyouts.notification_dnd_schedule_end_hour,
                0,
                23,
                issue);
            if (cfg.flyouts.notification_dnd_schedule_start_hour ==
                cfg.flyouts.notification_dnd_schedule_end_hour) {
                cfg.flyouts.notification_dnd_schedule_end_hour =
                    (cfg.flyouts.notification_dnd_schedule_start_hour + 9u) % 24u;
            }
            cfg.flyouts.notification_dnd_when_duplicating = ReadBoolField(
                *fly,
                "notification_dnd_when_duplicating",
                cfg.flyouts.notification_dnd_when_duplicating,
                issue);
            cfg.flyouts.notification_dnd_when_fullscreen = ReadBoolField(
                *fly,
                "notification_dnd_when_fullscreen",
                cfg.flyouts.notification_dnd_when_fullscreen,
                issue);
            cfg.flyouts.notification_dnd_after_feature_update = ReadBoolField(
                *fly,
                "notification_dnd_after_feature_update",
                cfg.flyouts.notification_dnd_after_feature_update,
                issue);
            cfg.flyouts.notification_show_unread_indicator = ReadBoolField(
                *fly,
                "notification_show_unread_indicator",
                cfg.flyouts.notification_show_unread_indicator,
                issue);
            cfg.flyouts.notification_timeout_ms = ReadClampedIntField<uint32_t>(
                *fly, "notification_timeout_ms", cfg.flyouts.notification_timeout_ms, 1500, 30000, issue);
            if (const toml::node* muted_node = fly->get("notification_muted_apps")) {
                if (const auto* arr = muted_node->as_array()) {
                    cfg.flyouts.notification_muted_apps.clear();
                    cfg.flyouts.notification_muted_apps.reserve(arr->size());
                    for (const auto& elem : *arr) {
                        if (auto s = elem.value<std::string>()) {
                            if (!s->empty()) {
                                cfg.flyouts.notification_muted_apps.push_back(*s);
                            }
                        }
                    }
                } else {
                    issue.Record(muted_node, "'flyouts.notification_muted_apps' must be an array of strings");
                }
            }
            if (const toml::node* order_node = fly->get("quick_settings_tile_order")) {
                if (const auto* arr = order_node->as_array()) {
                    std::vector<std::string> parsed_order;
                    parsed_order.reserve(arr->size());
                    for (const auto& elem : *arr) {
                        if (auto s = elem.value<std::string>()) {
                            parsed_order.push_back(*s);
                        }
                    }
                    if (!parsed_order.empty()) {
                        cfg.flyouts.quick_settings_tile_order = std::move(parsed_order);
                    }
                } else {
                    issue.Record(order_node, "'flyouts.quick_settings_tile_order' must be an array of strings");
                }
            }
        } else {
            issue.Record(fly_node, "'[flyouts]' must be a table");
        }
    }

    if (const toml::node* fm_node = tbl.get("file_manager")) {
        if (const auto* fm = fm_node->as_table()) {
            cfg.file_manager.default_start_page = ReadEnumField(
                *fm,
                "default_start_page",
                cfg.file_manager.default_start_page,
                {"this_pc", "desktop", "custom_path"},
                issue);
            cfg.file_manager.custom_start_path = ReadWideStringField(
                *fm, "custom_start_path", cfg.file_manager.custom_start_path, issue);
            cfg.file_manager.open_folder_in_new_window = ReadBoolField(
                *fm, "open_folder_in_new_window", cfg.file_manager.open_folder_in_new_window, issue);
            cfg.file_manager.show_file_extensions = ReadBoolField(
                *fm, "show_file_extensions", cfg.file_manager.show_file_extensions, issue);
            cfg.file_manager.show_hidden_files = ReadBoolField(
                *fm, "show_hidden_files", cfg.file_manager.show_hidden_files, issue);
            cfg.file_manager.show_super_hidden_files = ReadBoolField(
                *fm, "show_super_hidden_files", cfg.file_manager.show_super_hidden_files, issue);
            cfg.file_manager.show_item_checkboxes = ReadBoolField(
                *fm, "show_item_checkboxes", cfg.file_manager.show_item_checkboxes, issue);
            cfg.file_manager.enable_third_party_context_menu = ReadBoolField(
                *fm,
                "enable_third_party_context_menu",
                cfg.file_manager.enable_third_party_context_menu,
                issue);
            cfg.file_manager.large_selection_threshold = ReadClampedIntField<uint32_t>(
                *fm,
                "large_selection_threshold",
                cfg.file_manager.large_selection_threshold,
                1,
                10000,
                issue);
            cfg.file_manager.slow_extension_timeout_ms = ReadClampedIntField<uint32_t>(
                *fm,
                "slow_extension_timeout_ms",
                cfg.file_manager.slow_extension_timeout_ms,
                20,
                5000,
                issue);

            if (const toml::node* clsids_node = fm->get("blocked_context_menu_clsids")) {
                if (const auto* clsids = clsids_node->as_array()) {
                    for (const toml::node& item : *clsids) {
                        if (auto s = item.value<std::string_view>()) {
                            cfg.file_manager.blocked_context_menu_clsids.push_back(
                                FileSystemUtils::Utf8ToWide(*s));
                        } else {
                            issue.Record(&item, "'blocked_context_menu_clsids' entry expects string");
                        }
                    }
                } else {
                    issue.Record(clsids_node, "'blocked_context_menu_clsids' expects string array");
                }
            }
        } else {
            issue.Record(fm_node, "'[file_manager]' must be a table");
        }
    }

    if (const toml::node* plugins_node = tbl.get("plugins")) {
        if (const auto* plugins = plugins_node->as_table()) {
            if (const toml::node* ln_node = plugins->get("launcher")) {
                if (const auto* launcher = ln_node->as_table()) {
                    cfg.launcher_plugin.enabled = ReadBoolField(
                        *launcher, "enabled", cfg.launcher_plugin.enabled, issue);
                    cfg.launcher_plugin.scan_roots_customized = ReadBoolField(
                        *launcher,
                        "scan_roots_customized",
                        cfg.launcher_plugin.scan_roots_customized,
                        issue);
                    if (const toml::node* sroots_node = launcher->get("scan_roots")) {
                        if (const auto* sroots_arr = sroots_node->as_array()) {
                            cfg.launcher_plugin.scan_roots.reserve(sroots_arr->size());
                            for (const toml::node& elem : *sroots_arr) {
                                if (const auto* rtbl = elem.as_table()) {
                                    LauncherCustomRoot root{};
                                    root.path = ReadWideStringField(*rtbl, "path", {}, issue);
                                    root.max_depth = ReadClampedIntField<int32_t>(
                                        *rtbl, "max_depth", 2, 1, 6, issue);
                                    if (!root.path.empty()) {
                                        cfg.launcher_plugin.scan_roots.push_back(std::move(root));
                                    }
                                } else {
                                    issue.Record(&elem, "'scan_roots' entry expects table");
                                }
                            }
                        } else {
                            issue.Record(sroots_node, "'scan_roots' expects array of tables");
                        }
                    }
                    if (const toml::node* dis_node = launcher->get("disabled_default_sources")) {
                        if (const auto* dis_arr = dis_node->as_array()) {
                            std::vector<std::string> raw_dis;
                            raw_dis.reserve(dis_arr->size());
                            for (const toml::node& item : *dis_arr) {
                                if (auto s = item.value<std::string_view>()) {
                                    raw_dis.emplace_back(*s);
                                } else {
                                    issue.Record(&item, "'disabled_default_sources' entry expects string");
                                }
                            }
                            cfg.launcher_plugin.disabled_default_sources =
                                NormalizeDisabledDefaultSources(raw_dis);
                        } else {
                            issue.Record(dis_node, "'disabled_default_sources' expects string array");
                        }
                    }
                    if (const toml::node* roots_node = launcher->get("custom_roots")) {
                        if (const auto* roots_arr = roots_node->as_array()) {
                            cfg.launcher_plugin.custom_roots.reserve(roots_arr->size());
                            for (const toml::node& elem : *roots_arr) {
                                if (const auto* rtbl = elem.as_table()) {
                                    LauncherCustomRoot root{};
                                    root.path = ReadWideStringField(*rtbl, "path", {}, issue);
                                    root.max_depth = ReadClampedIntField<int32_t>(
                                        *rtbl, "max_depth", 2, 1, 6, issue);
                                    if (!root.path.empty()) {
                                        cfg.launcher_plugin.custom_roots.push_back(std::move(root));
                                    }
                                } else {
                                    issue.Record(&elem, "'custom_roots' entry expects table");
                                }
                            }
                        } else {
                            issue.Record(roots_node, "'custom_roots' expects array of tables");
                        }
                    }
                    if (const toml::node* paths_node = launcher->get("custom_paths")) {
                        if (const auto* paths = paths_node->as_array()) {
                            std::vector<std::wstring> raw_paths;
                            raw_paths.reserve(paths->size());
                            for (const toml::node& item : *paths) {
                                if (auto s = item.value<std::string_view>()) {
                                    raw_paths.push_back(FileSystemUtils::Utf8ToWide(*s));
                                } else {
                                    issue.Record(&item, "'custom_paths' entry expects string");
                                }
                            }
                            cfg.launcher_plugin.custom_paths = NormalizeWidePathList(raw_paths);
                        } else {
                            issue.Record(paths_node, "'custom_paths' expects string array");
                        }
                    }
                    NormalizeLauncherPluginConfig(cfg.launcher_plugin);
                } else {
                    issue.Record(ln_node, "'[plugins.launcher]' must be a table");
                }
            }
            if (const toml::node* cl_node = plugins->get("clipboard")) {
                if (const auto* clip = cl_node->as_table()) {
                    cfg.clipboard_plugin.enabled = ReadBoolField(
                        *clip, "enabled", cfg.clipboard_plugin.enabled, issue);
                    cfg.clipboard_plugin.max_history_items = ReadClampedIntField<uint32_t>(
                        *clip,
                        "max_history_items",
                        cfg.clipboard_plugin.max_history_items,
                        0,
                        1000,
                        issue);
                    if (cfg.clipboard_plugin.max_history_items > 0u &&
                        cfg.clipboard_plugin.max_history_items < 10u) {
                        cfg.clipboard_plugin.max_history_items = 10u;
                    }
                    cfg.clipboard_plugin.max_image_size_mb = ReadClampedIntField<uint32_t>(
                        *clip,
                        "max_image_size_mb",
                        cfg.clipboard_plugin.max_image_size_mb,
                        1,
                        100,
                        issue);
                    cfg.clipboard_plugin.ignore_office_delay_render_over_mb =
                        ReadClampedIntField<uint32_t>(
                            *clip,
                            "ignore_office_delay_render_over_mb",
                            cfg.clipboard_plugin.ignore_office_delay_render_over_mb,
                            1,
                            256,
                            issue);
                } else {
                    issue.Record(cl_node, "'[plugins.clipboard]' must be a table");
                }
            }
            if (const toml::node* sc_node = plugins->get("screen_capture")) {
                if (const auto* sc = sc_node->as_table()) {
                    cfg.screen_capture_plugin.use_enhanced_ocr = ReadBoolField(
                        *sc, "use_enhanced_ocr", cfg.screen_capture_plugin.use_enhanced_ocr, issue);
                    cfg.screen_capture_plugin.snip_auto_save = ReadBoolField(
                        *sc, "snip_auto_save", cfg.screen_capture_plugin.snip_auto_save, issue);
                    cfg.screen_capture_plugin.snip_save_dir = ReadWideStringField(
                        *sc, "snip_save_dir", cfg.screen_capture_plugin.snip_save_dir, issue);
                    cfg.screen_capture_plugin.record_save_dir = ReadWideStringField(
                        *sc, "record_save_dir", cfg.screen_capture_plugin.record_save_dir, issue);
                    const uint32_t raw_fps = ReadClampedIntField<uint32_t>(
                        *sc, "record_fps", cfg.screen_capture_plugin.record_fps, 30, 120, issue);
                    cfg.screen_capture_plugin.record_fps =
                        (raw_fps <= 45u) ? 30u : ((raw_fps <= 90u) ? 60u : 120u);
                    cfg.screen_capture_plugin.record_quality = ReadEnumField(
                        *sc,
                        "record_quality",
                        cfg.screen_capture_plugin.record_quality,
                        {"standard", "high", "original", "ultra"},
                        issue);
                    if (cfg.screen_capture_plugin.record_quality == "ultra") {
                        cfg.screen_capture_plugin.record_quality = "original";
                    }
                    cfg.screen_capture_plugin.record_encoder_mode = ReadEnumField(
                        *sc,
                        "record_encoder_mode",
                        cfg.screen_capture_plugin.record_encoder_mode,
                        {"hardware", "software"},
                        issue);
                    cfg.screen_capture_plugin.record_codec = ReadEnumField(
                        *sc,
                        "record_codec",
                        cfg.screen_capture_plugin.record_codec,
                        {"h264", "hevc", "h265", "av1"},
                        issue);
                    if (cfg.screen_capture_plugin.record_codec == "h265") {
                        cfg.screen_capture_plugin.record_codec = "hevc";
                    }
                    std::string gpu_id = ReadStringField(
                        *sc, "record_gpu_id", cfg.screen_capture_plugin.record_gpu_id, issue);
                    {
                        size_t begin = 0;
                        size_t end = gpu_id.size();
                        while (begin < end &&
                               (gpu_id[begin] == ' ' || gpu_id[begin] == '\t' ||
                                gpu_id[begin] == '\r' || gpu_id[begin] == '\n')) {
                            ++begin;
                        }
                        while (end > begin &&
                               (gpu_id[end - 1] == ' ' || gpu_id[end - 1] == '\t' ||
                                gpu_id[end - 1] == '\r' || gpu_id[end - 1] == '\n')) {
                            --end;
                        }
                        gpu_id = gpu_id.substr(begin, end - begin);
                        for (char& ch : gpu_id) {
                            if (ch >= 'A' && ch <= 'Z') {
                                ch = static_cast<char>(ch - 'A' + 'a');
                            }
                        }
                        if (gpu_id == "auto") {
                            gpu_id.clear();
                        }
                    }
                    cfg.screen_capture_plugin.record_gpu_id = std::move(gpu_id);
                } else {
                    issue.Record(sc_node, "'[plugins.screen_capture]' must be a table");
                }
            }
        } else {
            issue.Record(plugins_node, "'[plugins]' must be a table");
        }
    }

    if (const toml::node* startup_node = tbl.get("startup")) {
        if (const auto* startup = startup_node->as_table()) {
            cfg.startup.enabled = ReadBoolField(
                *startup, "enabled", cfg.startup.enabled, issue);
            if (startup->contains("delay_ms")) {
                cfg.startup.delay_ms = ReadClampedIntField<uint32_t>(
                    *startup, "delay_ms", cfg.startup.delay_ms, 0, 10000, issue);
            } else if (startup->contains("initial_delay_ms")) {
                cfg.startup.delay_ms = ReadClampedIntField<uint32_t>(
                    *startup, "initial_delay_ms", cfg.startup.delay_ms, 0, 10000, issue);
            }
        } else {
            issue.Record(startup_node, "'[startup]' must be a table");
        }
    }

    if (report_osd_on_error && issue.has_issue) {
        ReportConfigIssueOsd(
            events::MiniOsdKind::ToastWarning,
            kConfigTomlFileName,
            issue.first_line,
            issue.first_reason);
    }

    out_config = std::move(cfg);
    return true;
}

bool ConfigCenter::ParseThemeTomlFile(
    const std::filesystem::path& path,
    ThemeConfig& out_theme,
    bool report_osd_on_error) {
    std::string utf8_text;
    if (!ReadTomlFileBounded(path, kThemeTomlFileName, utf8_text, report_osd_on_error)) {
        return false;
    }

    toml::table tbl;
    try {
        tbl = toml::parse(utf8_text, path.wstring());
    } catch (const toml::parse_error& err) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(
                kThemeTomlFileName,
                static_cast<int64_t>(err.source().begin.line),
                err.description());
        }
        return false;
    } catch (const std::exception& ex) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(kThemeTomlFileName, 1, ex.what());
        }
        return false;
    }

    ValidationIssue issue;
    ThemeConfig theme = ParseThemeConfigFromTable(tbl, issue);

    if (report_osd_on_error && issue.has_issue) {
        ReportConfigIssueOsd(
            events::MiniOsdKind::ToastWarning,
            kThemeTomlFileName,
            issue.first_line,
            issue.first_reason);
    }

    out_theme = std::move(theme);
    return true;
}

bool ConfigCenter::ParsePinnedTomlFile(
    const std::filesystem::path& path,
    PinnedConfig& out_pinned,
    bool report_osd_on_error) {
    std::string utf8_text;
    if (!ReadTomlFileBounded(path, kPinnedTomlFileName, utf8_text, report_osd_on_error)) {
        return false;
    }

    toml::table tbl;
    try {
        tbl = toml::parse(utf8_text, path.wstring());
    } catch (const toml::parse_error& err) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(
                kPinnedTomlFileName,
                static_cast<int64_t>(err.source().begin.line),
                err.description());
        }
        return false;
    } catch (const std::exception& ex) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(kPinnedTomlFileName, 1, ex.what());
        }
        return false;
    }

    ValidationIssue issue;
    PinnedConfig pinned{};

    if (const toml::node* sm_node = tbl.get("start_menu")) {
        if (const auto* sm = sm_node->as_table()) {
            ParsePinnedItemsArray(
                sm->get("items"), "start_menu.items", pinned.start_menu_items, issue);
        } else {
            issue.Record(sm_node, "'[start_menu]' must be a table");
        }
    }

    if (const toml::node* tb_node = tbl.get("taskbar")) {
        if (const auto* tb = tb_node->as_table()) {
            ParsePinnedItemsArray(
                tb->get("items"), "taskbar.items", pinned.taskbar_items, issue);
        } else {
            issue.Record(tb_node, "'[taskbar]' must be a table");
        }
    }

    if (const toml::node* fm_node = tbl.get("file_manager")) {
        if (const auto* fm = fm_node->as_table()) {
            pinned.quick_access_initialized =
                ReadBoolField(*fm, "quick_access_initialized", false, issue);
            if (const toml::node* qa_node = fm->get("quick_access")) {
                if (const auto* qa_arr = qa_node->as_array()) {
                    pinned.quick_access_initialized = true;
                    pinned.quick_access_items.reserve(qa_arr->size());
                    for (const toml::node& elem : *qa_arr) {
                        const auto* item_tbl = elem.as_table();
                        if (item_tbl == nullptr) {
                            issue.Record(&elem, "'file_manager.quick_access' entry must be a table");
                            continue;
                        }
                        QuickAccessItem qa;
                        qa.id = ReadStringField(*item_tbl, "id", "", issue);
                        qa.name = ReadWideStringField(*item_tbl, "name", {}, issue);
                        qa.target_path = ReadWideStringField(*item_tbl, "target_path", {}, issue);
                        qa.volume_serial = ReadStringField(*item_tbl, "volume_serial", "", issue);
                        qa.file_id = ReadStringField(*item_tbl, "file_id", "", issue);
                        if (qa.id.empty() && !qa.target_path.empty()) {
                            qa.id = ComputeShortHashId(qa.target_path);
                        }
                        if (!qa.target_path.empty()) {
                            pinned.quick_access_items.push_back(std::move(qa));
                        } else {
                            issue.Record(item_tbl, "'file_manager.quick_access' entry missing 'target_path'");
                        }
                    }
                } else {
                    issue.Record(qa_node, "'file_manager.quick_access' expects array of tables");
                }
            }
        } else {
            issue.Record(fm_node, "'[file_manager]' must be a table");
        }
    }

    if (report_osd_on_error && issue.has_issue) {
        ReportConfigIssueOsd(
            events::MiniOsdKind::ToastWarning,
            kPinnedTomlFileName,
            issue.first_line,
            issue.first_reason);
    }

    out_pinned = std::move(pinned);
    return true;
}

bool ConfigCenter::ParseHotkeysTomlFile(
    const std::filesystem::path& path,
    HotkeysConfig& out_hotkeys,
    bool report_osd_on_error) {
    std::string utf8_text;
    if (!ReadTomlFileBounded(path, kHotkeysTomlFileName, utf8_text, report_osd_on_error)) {
        return false;
    }

    toml::table tbl;
    try {
        tbl = toml::parse(utf8_text, path.wstring());
    } catch (const toml::parse_error& err) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(
                kHotkeysTomlFileName,
                static_cast<int64_t>(err.source().begin.line),
                err.description());
        }
        return false;
    } catch (const std::exception& ex) {
        if (report_osd_on_error) {
            ReportSyntaxErrorOsd(kHotkeysTomlFileName, 1, ex.what());
        }
        return false;
    }

    ValidationIssue issue;
    // Initialize with built-in default whitelist; user entries are merged.
    HotkeysConfig hk{};

    if (const toml::node* opt_node = tbl.get("options")) {
        if (const auto* opt = opt_node->as_table()) {
            hk.options.suppress_lone_win_in_fullscreen_game = ReadBoolField(
                *opt,
                "suppress_lone_win_in_fullscreen_game",
                hk.options.suppress_lone_win_in_fullscreen_game,
                issue);
            hk.options.passthrough_in_fullscreen_remote_vm = ReadBoolField(
                *opt,
                "passthrough_in_fullscreen_remote_vm",
                hk.options.passthrough_in_fullscreen_remote_vm,
                issue);
            hk.options.enable_taskbar_num_hotkeys = ReadBoolField(
                *opt,
                "enable_taskbar_num_hotkeys",
                hk.options.enable_taskbar_num_hotkeys,
                issue);
            MergeWhitelistArray(opt->get("fullscreen_whitelist"), hk.fullscreen_whitelist, issue);
        } else {
            issue.Record(opt_node, "'[options]' must be a table");
        }
    }

    if (const toml::node* pt_node = tbl.get("passthrough")) {
        if (const auto* pt = pt_node->as_table()) {
            const toml::node* arr_node = pt->get("fullscreen_whitelist");
            if (arr_node == nullptr) {
                arr_node = pt->get("processes");
            }
            MergeWhitelistArray(arr_node, hk.fullscreen_whitelist, issue);
        } else {
            issue.Record(pt_node, "'[passthrough]' must be a table");
        }
    }

    if (const toml::node* bind_node = tbl.get("bindings")) {
        if (const auto* bind = bind_node->as_table()) {
            for (const auto& [k, v] : *bind) {
                if (auto s = v.value<std::string>()) {
                    hk.raw_bindings.emplace(std::string(k.str()), *s);
                } else {
                    issue.Record(&v, std::format("Hotkey binding '{}' expects string", k.str()));
                }
            }

            auto read_binding = [&](std::string_view key,
                                    std::string& field,
                                    std::string_view alias = {}) {
                if (const toml::node* primary = bind->get(key)) {
                    if (auto val = primary->value<std::string>()) {
                        field = std::move(*val);
                    }
                } else if (!alias.empty()) {
                    if (const toml::node* alt = bind->get(alias)) {
                        if (auto alias_val = alt->value<std::string>()) {
                            field = std::move(*alias_val);
                        }
                    }
                }
                hk.raw_bindings[std::string(key)] = field;
            };

            read_binding("toggle_start_menu", hk.bindings.toggle_start_menu, "start_menu");
            read_binding("toggle_launcher", hk.bindings.toggle_launcher, "search_launcher");
            read_binding("toggle_clipboard", hk.bindings.toggle_clipboard, "clipboard_history");
            read_binding("open_file_manager", hk.bindings.open_file_manager, "file_explorer");
            read_binding("toggle_quick_settings", hk.bindings.toggle_quick_settings, "quick_settings");
            read_binding("toggle_calendar", hk.bindings.toggle_calendar, "calendar");
            read_binding("open_winx_menu", hk.bindings.open_winx_menu, "quick_menu");

            read_binding("open_run_dialog", hk.bindings.open_run_dialog, "run_dialog");
            read_binding("open_system_settings", hk.bindings.open_system_settings, "settings");
            read_binding("screen_snip", hk.bindings.screen_snip);
            read_binding("screen_snip_alt", hk.bindings.screen_snip_alt);

            read_binding("show_desktop", hk.bindings.show_desktop);
            read_binding("minimize_all", hk.bindings.minimize_all);
            read_binding("restore_all", hk.bindings.restore_all);
            read_binding("minimize_others", hk.bindings.minimize_others);

            read_binding("toggle_task_view", hk.bindings.toggle_task_view, "task_view");
            read_binding("workspace_prev", hk.bindings.workspace_prev);
            read_binding("workspace_next", hk.bindings.workspace_next);
            read_binding("workspace_create", hk.bindings.workspace_create);
            read_binding("workspace_close", hk.bindings.workspace_close);

            read_binding("snap_left", hk.bindings.snap_left);
            read_binding("snap_right", hk.bindings.snap_right);
            read_binding("snap_up_or_maximize", hk.bindings.snap_up_or_maximize, "snap_maximize");
            read_binding("snap_down_or_minimize", hk.bindings.snap_down_or_minimize, "snap_minimize");
            read_binding("move_monitor_left", hk.bindings.move_monitor_left);
            read_binding("move_monitor_right", hk.bindings.move_monitor_right);

            read_binding("watchdog_restart_host", hk.bindings.watchdog_restart_host);
            read_binding("watchdog_fallback_explorer", hk.bindings.watchdog_fallback_explorer);
        } else {
            issue.Record(bind_node, "'[bindings]' must be a table");
        }
    }

    if (report_osd_on_error && issue.has_issue) {
        ReportConfigIssueOsd(
            events::MiniOsdKind::ToastWarning,
            kHotkeysTomlFileName,
            issue.first_line,
            issue.first_reason);
    }

    out_hotkeys = std::move(hk);
    return true;
}

void ConfigCenter::ReportConfigIssueOsd(
    events::MiniOsdKind kind,
    std::wstring_view file_name,
    int64_t line_number,
    std::string_view description) {
    const int64_t safe_line = (std::max)(int64_t{1}, line_number);
    if (kind == events::MiniOsdKind::ToastWarning) {
        LS_LOG_WARN(
            "Config",
            "{}:{} {}",
            Logger::WideToUtf8(file_name),
            safe_line,
            description);
    } else {
        LS_LOG_ERROR(
            "Config",
            "{}:{} {}",
            Logger::WideToUtf8(file_name),
            safe_line,
            description);
    }

    if (event_bus_ == nullptr) {
        return;
    }

    uint32_t toast_timeout_ms = 3000;
    {
        std::shared_lock<std::shared_mutex> lock(data_mutex_);
        toast_timeout_ms = app_config_.flyouts.osd_toast_timeout_ms;
    }

    const std::wstring desc_w = FileSystemUtils::Utf8ToWide(description);
    std::wstring msg;
    if (I18n::GetLanguage() == Language::EnUS) {
        const std::wstring_view prefix =
            (kind == events::MiniOsdKind::ToastWarning)
                ? std::wstring_view{L"Config Warning"}
                : Tr(StringId::OsdConfigReloadError);
        msg = std::format(L"{} ({} Line {}): {}", prefix, file_name, safe_line, desc_w);
    } else {
        const std::wstring_view prefix =
            (kind == events::MiniOsdKind::ToastWarning)
                ? ZhUi(L"配置参数已自动修正")
                : Tr(StringId::OsdConfigReloadError);
        msg = std::format(L"{} ({} 第 {} 行): {}", prefix, file_name, safe_line, desc_w);
    }

    events::ShowMiniOsdEvent osd_evt{};
    osd_evt.kind = kind;
    osd_evt.valuePercent = 0;
    osd_evt.messageText = std::move(msg);
    osd_evt.durationMs = toast_timeout_ms;

    if (event_bus_->IsMainThread()) {
        event_bus_->Publish(osd_evt);
    } else {
        event_bus_->PostToMainThread(std::move(osd_evt));
    }
}

void ConfigCenter::ReportSyntaxErrorOsd(
    std::wstring_view file_name,
    int64_t line_number,
    std::string_view description) {
    ReportConfigIssueOsd(
        events::MiniOsdKind::ToastError,
        file_name,
        line_number,
        description);
}

bool ConfigCenter::UpdateShellViewOptions(
    bool show_file_extensions,
    bool show_hidden_files,
    bool show_super_hidden_files) {
    AppConfig updated;
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        if (app_config_.file_manager.show_file_extensions == show_file_extensions &&
            app_config_.file_manager.show_hidden_files == show_hidden_files &&
            app_config_.file_manager.show_super_hidden_files == show_super_hidden_files) {
            return true;
        }
        app_config_.file_manager.show_file_extensions = show_file_extensions;
        app_config_.file_manager.show_hidden_files = show_hidden_files;
        app_config_.file_manager.show_super_hidden_files = show_super_hidden_files;
        updated = app_config_;
    }

    const std::string serialized = SerializeAppConfigToToml(updated);
    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool written = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Config);

    if (event_bus_ != nullptr) {
        events::ShellViewOptionsChangedEvent evt{
            show_file_extensions, show_hidden_files, show_super_hidden_files};
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(evt);
        } else {
            event_bus_->PostToMainThread(evt);
        }
    }
    return written;
}

bool ConfigCenter::UpdateShowItemCheckboxes(bool show_item_checkboxes) {
    AppConfig updated;
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        if (app_config_.file_manager.show_item_checkboxes == show_item_checkboxes) {
            return true;
        }
        app_config_.file_manager.show_item_checkboxes = show_item_checkboxes;
        updated = app_config_;
    }

    const std::string serialized = SerializeAppConfigToToml(updated);
    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool written = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Config);

    if (event_bus_ != nullptr) {
        events::ItemCheckboxesChangedEvent evt{show_item_checkboxes};
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(evt);
        } else {
            event_bus_->PostToMainThread(evt);
        }
    }
    return written;
}

bool ConfigCenter::UpdateTaskbarVisibilityMode(events::TaskbarVisibilityMode mode) {
    const std::string mode_str(events::ToTaskbarVisibilityModeString(mode));
    AppConfig updated;
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        if (app_config_.taskbar.visibility_mode == mode_str) {
            return true;
        }
        app_config_.taskbar.visibility_mode = mode_str;
        updated = app_config_;
    }

    const std::string serialized = SerializeAppConfigToToml(updated);
    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool ok = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Config);
    return ok;
}

bool ConfigCenter::UpdateQuickSettingsTileOrder(std::vector<std::string> tile_order) {
    AppConfig updated;
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        AppConfig candidate = app_config_;
        candidate.flyouts.quick_settings_tile_order = std::move(tile_order);
        candidate = SanitizeAppConfig(candidate);
        if (app_config_.flyouts.quick_settings_tile_order == candidate.flyouts.quick_settings_tile_order) {
            return true;
        }
        app_config_.flyouts.quick_settings_tile_order = candidate.flyouts.quick_settings_tile_order;
        updated = app_config_;
    }

    const std::string serialized = SerializeAppConfigToToml(updated);
    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool ok = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Config);
    return ok;
}

bool ConfigCenter::SaveConfig(const AppConfig& new_config, bool notify_listeners) {
    const AppConfig sanitized = SanitizeAppConfig(new_config);
    bool changed = false;
    bool view_options_changed = false;
    events::ShellViewOptionsChangedEvent view_event{};
    bool item_checkboxes_changed = false;
    events::ItemCheckboxesChangedEvent item_checkboxes_event{};
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        changed = (sanitized != app_config_);
        if (sanitized.file_manager.show_file_extensions != app_config_.file_manager.show_file_extensions ||
            sanitized.file_manager.show_hidden_files != app_config_.file_manager.show_hidden_files ||
            sanitized.file_manager.show_super_hidden_files != app_config_.file_manager.show_super_hidden_files) {
            view_options_changed = true;
            view_event.showFileExtensions = sanitized.file_manager.show_file_extensions;
            view_event.showHiddenFiles = sanitized.file_manager.show_hidden_files;
            view_event.showSuperHiddenFiles = sanitized.file_manager.show_super_hidden_files;
        }
        if (sanitized.file_manager.show_item_checkboxes != app_config_.file_manager.show_item_checkboxes) {
            item_checkboxes_changed = true;
            item_checkboxes_event.showItemCheckboxes = sanitized.file_manager.show_item_checkboxes;
        }
        app_config_ = sanitized;
        I18n::SetLanguageByCode(app_config_.general.language);
    }
    const std::string serialized = SerializeAppConfigToToml(sanitized);
    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool ok = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Config);

    if (notify_listeners && changed && event_bus_ != nullptr) {
        ReloadCallback cb_copy;
        {
            std::shared_lock<std::shared_mutex> lock(data_mutex_);
            cb_copy = reload_callback_;
        }
        auto dispatch_fn = [bus = event_bus_,
                            cb = std::move(cb_copy),
                            view_options_changed,
                            view_event,
                            item_checkboxes_changed,
                            item_checkboxes_event]() {
            if (bus != nullptr) {
                if (view_options_changed) {
                    bus->Publish(view_event);
                }
                if (item_checkboxes_changed) {
                    bus->Publish(item_checkboxes_event);
                }
                bus->Publish(events::ConfigReloadedEvent{ConfigReloadDomain::Config});
            }
            if (cb) {
                cb(ConfigReloadDomain::Config);
            }
        };
        if (event_bus_->IsMainThread()) {
            dispatch_fn();
        } else {
            event_bus_->PostCallbackToMainThread(std::move(dispatch_fn));
        }
    }
    return ok;
}

bool ConfigCenter::SaveThemeConfig(const ThemeConfig& new_theme, bool notify_listeners) {
    ThemeConfig sanitized = new_theme;
    if (EqualsIgnoreCaseAscii(sanitized.mode.color_mode, "dark")) {
        sanitized.mode.color_mode = "dark";
    } else if (EqualsIgnoreCaseAscii(sanitized.mode.color_mode, "light")) {
        sanitized.mode.color_mode = "light";
    } else {
        sanitized.mode.color_mode = "system";
    }
    sanitized.materials.style = EqualsIgnoreCaseAscii(sanitized.materials.style, "win11")
        ? "win11"
        : "blur";
    sanitized.materials.corner_radius_dip =
        std::clamp(sanitized.materials.corner_radius_dip, 0.0f, 32.0f);
    sanitized.typography.base_font_size_dip =
        std::clamp(sanitized.typography.base_font_size_dip, 9.0f, 32.0f);
    if (!IsValidHexColorLiteral(sanitized.mode.custom_accent_color_hex)) {
        sanitized.mode.custom_accent_color_hex = FormatColorRgbaHex(sanitized.mode.custom_accent_color);
    } else {
        sanitized.mode.custom_accent_color =
            ColorRgba::FromHex(sanitized.mode.custom_accent_color_hex, sanitized.mode.custom_accent_color);
    }
    sanitized.wallpaper.mode = EqualsIgnoreCaseAscii(sanitized.wallpaper.mode, "solid")
        ? "solid"
        : "image";
    if (EqualsIgnoreCaseAscii(sanitized.wallpaper.fit_mode, "fit")) {
        sanitized.wallpaper.fit_mode = "fit";
    } else if (EqualsIgnoreCaseAscii(sanitized.wallpaper.fit_mode, "stretch")) {
        sanitized.wallpaper.fit_mode = "stretch";
    } else if (EqualsIgnoreCaseAscii(sanitized.wallpaper.fit_mode, "tile")) {
        sanitized.wallpaper.fit_mode = "tile";
    } else if (EqualsIgnoreCaseAscii(sanitized.wallpaper.fit_mode, "center")) {
        sanitized.wallpaper.fit_mode = "center";
    } else {
        sanitized.wallpaper.fit_mode = "fill";
    }
    if (!IsValidHexColorLiteral(sanitized.wallpaper.fallback_solid_color_hex)) {
        sanitized.wallpaper.fallback_solid_color_hex =
            FormatColorRgbaHex(sanitized.wallpaper.fallback_solid_color);
    } else {
        sanitized.wallpaper.fallback_solid_color =
            ColorRgba::FromHex(sanitized.wallpaper.fallback_solid_color_hex, sanitized.wallpaper.fallback_solid_color);
    }

    bool changed = false;
    {
        std::unique_lock<std::shared_mutex> lock(data_mutex_);
        changed = (sanitized != theme_config_);
        theme_config_ = sanitized;
    }

    const std::string serialized = SerializeThemeConfigToToml(sanitized);
    BeginSelfWrite(ConfigReloadDomain::Theme);
    const bool ok = FileSystemUtils::WriteTextFileAtomic(GetThemeTomlPath(), serialized);
    EndSelfWrite(ConfigReloadDomain::Theme);

    if (notify_listeners && changed && event_bus_ != nullptr) {
        ReloadCallback cb_copy;
        {
            std::shared_lock<std::shared_mutex> lock(data_mutex_);
            cb_copy = reload_callback_;
        }
        auto dispatch_fn = [bus = event_bus_, cb = std::move(cb_copy)]() {
            if (bus != nullptr) {
                bus->Publish(events::ConfigReloadedEvent{ConfigReloadDomain::Theme});
            }
            if (cb) {
                cb(ConfigReloadDomain::Theme);
            }
        };
        if (event_bus_->IsMainThread()) {
            dispatch_fn();
        } else {
            event_bus_->PostCallbackToMainThread(std::move(dispatch_fn));
        }
    }
    return ok;
}

bool ConfigCenter::SavePinnedConfig(const PinnedConfig& new_pinned) {
    auto quick_access_visibly_changed = [](const std::vector<QuickAccessItem>& a,
                                           const std::vector<QuickAccessItem>& b) noexcept -> bool {
        if (a.size() != b.size()) {
            return true;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].id != b[i].id ||
                a[i].name != b[i].name ||
                a[i].target_path != b[i].target_path) {
                return true;
            }
        }
        return false;
    };

    uint32_t affected_mask = 0;
    bool ok = false;
    {
        std::lock_guard<std::mutex> save_lock(pinned_save_mutex_);
        const std::string serialized = SerializePinnedConfigToToml(new_pinned);
        BeginSelfWrite(ConfigReloadDomain::Pinned);
        ok = FileSystemUtils::WriteTextFileAtomic(GetPinnedTomlPath(), serialized);
        EndSelfWrite(ConfigReloadDomain::Pinned);

        if (ok) {
            std::unique_lock<std::shared_mutex> lock(data_mutex_);
            if (new_pinned.start_menu_items != pinned_config_.start_menu_items) {
                affected_mask |= static_cast<uint32_t>(events::PinTargetArea::StartMenu);
            }
            if (new_pinned.taskbar_items != pinned_config_.taskbar_items) {
                affected_mask |= static_cast<uint32_t>(events::PinTargetArea::Taskbar);
            }
            if (quick_access_visibly_changed(new_pinned.quick_access_items, pinned_config_.quick_access_items)) {
                affected_mask |= static_cast<uint32_t>(events::PinTargetArea::QuickAccess);
            }
            pinned_config_ = new_pinned;
        }
    }

    if (ok && affected_mask != 0 && event_bus_ != nullptr) {
        events::PinnedItemsChangedEvent evt{affected_mask};
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(evt);
        } else {
            event_bus_->PostToMainThread(evt);
        }
    }
    return ok;
}

bool ConfigCenter::RestoreDefaultConfigs(bool notify_listeners) {
    (void)FileSystemUtils::EnsureDirectoryExists(config_dir_);

    ThemeWallpaperConfig preserved_wallpaper;
    {
        std::shared_lock<std::shared_mutex> lock(data_mutex_);
        preserved_wallpaper = theme_config_.wallpaper;
    }

    const std::string default_config =
        LoadDefaultTemplateContent(kConfigTomlFileName, kDefaultConfigTomlTemplate);
    const std::string default_theme_template =
        LoadDefaultTemplateContent(kThemeTomlFileName, kDefaultThemeTomlTemplate);
    const std::string default_hotkeys =
        LoadDefaultTemplateContent(kHotkeysTomlFileName, kDefaultHotkeysTomlTemplate);

    ThemeConfig restored_theme{};
    try {
        const toml::table tbl = toml::parse(default_theme_template);
        ValidationIssue unused_issue;
        restored_theme = ParseThemeConfigFromTable(tbl, unused_issue);
    } catch (...) {
        restored_theme = ThemeConfig{};
    }
    restored_theme.wallpaper = preserved_wallpaper;
    const std::string default_theme = SerializeThemeConfigToToml(restored_theme);

    BeginSelfWrite(ConfigReloadDomain::Config);
    const bool ok_cfg = FileSystemUtils::WriteTextFileAtomic(GetConfigTomlPath(), default_config);
    EndSelfWrite(ConfigReloadDomain::Config);

    BeginSelfWrite(ConfigReloadDomain::Theme);
    const bool ok_thm = FileSystemUtils::WriteTextFileAtomic(GetThemeTomlPath(), default_theme);
    EndSelfWrite(ConfigReloadDomain::Theme);

    BeginSelfWrite(ConfigReloadDomain::Hotkeys);
    const bool ok_hk = FileSystemUtils::WriteTextFileAtomic(GetHotkeysTomlPath(), default_hotkeys);
    EndSelfWrite(ConfigReloadDomain::Hotkeys);

    (void)ReloadDomains(
        ConfigReloadDomain::Config | ConfigReloadDomain::Theme | ConfigReloadDomain::Hotkeys,
        notify_listeners);

    return ok_cfg && ok_thm && ok_hk;
}

void ConfigCenter::StartWatcherThread() {
    if (watcher_running_.load(std::memory_order_acquire) || config_dir_.empty()) {
        return;
    }

    watcher_stop_requested_.store(false, std::memory_order_release);
    watcher_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (watcher_stop_event_ == nullptr) {
        return;
    }

    watcher_running_.store(true, std::memory_order_release);
    watcher_thread_ = std::thread([this]() {
        WatcherThreadLoop();
    });
}

void ConfigCenter::StopWatcherThread() noexcept {
    watcher_stop_requested_.store(true, std::memory_order_release);
    if (watcher_stop_event_ != nullptr) {
        ::SetEvent(watcher_stop_event_);
    }

    if (watcher_thread_.joinable()) {
        if (watcher_thread_.get_id() == std::this_thread::get_id()) {
            watcher_thread_.detach();
        } else {
            watcher_thread_.join();
        }
    }

    if (watcher_stop_event_ != nullptr) {
        ::CloseHandle(watcher_stop_event_);
        watcher_stop_event_ = nullptr;
    }
    watcher_running_.store(false, std::memory_order_release);
}

void ConfigCenter::WatcherThreadLoop() {
    const std::wstring ext_dir = FileSystemUtils::ToExtendedLengthPath(config_dir_.wstring());
    HANDLE dir_handle = ::CreateFileW(
        ext_dir.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);

    if (dir_handle == INVALID_HANDLE_VALUE) {
        return;
    }

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        ::CloseHandle(dir_handle);
        return;
    }

    alignas(DWORD) std::array<uint8_t, 16 * 1024> notify_buffer{};
    OVERLAPPED ov{};
    bool io_pending = false;
    ConfigReloadDomain pending_domains = ConfigReloadDomain::None;

    while (!watcher_stop_requested_.load(std::memory_order_acquire)) {
        if (!io_pending) {
            ::ResetEvent(io_event);
            ov = {};
            ov.hEvent = io_event;

            DWORD unused_bytes = 0;
            const BOOL issued = ::ReadDirectoryChangesW(
                dir_handle,
                notify_buffer.data(),
                static_cast<DWORD>(notify_buffer.size()),
                FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
                &unused_bytes,
                &ov,
                nullptr);

            if (!issued && ::GetLastError() != ERROR_IO_PENDING) {
                break;
            }
            io_pending = true;
        }

        const HANDLE wait_handles[2] = {watcher_stop_event_, io_event};
        const DWORD wait_timeout =
            (pending_domains != ConfigReloadDomain::None) ? kHotReloadDebounceWindowMs : INFINITE;

        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, wait_timeout);
        if (wait_res == WAIT_OBJECT_0) {
            break;
        }

        if (wait_res == WAIT_TIMEOUT) {
            // Keep the overlapped ReadDirectoryChangesW IRP active across ReloadDomains
            // so zero filesystem notifications are missed during parsing.
            const ConfigReloadDomain to_reload = pending_domains;
            pending_domains = ConfigReloadDomain::None;
            if (to_reload != ConfigReloadDomain::None) {
                ReloadDomains(to_reload, /*notify_listeners=*/true);
            }
            continue;
        }

        if (wait_res == WAIT_OBJECT_0 + 1) {
            io_pending = false;
            DWORD bytes_returned = 0;
            if (!::GetOverlappedResult(dir_handle, &ov, &bytes_returned, FALSE)) {
                continue;
            }

            if (bytes_returned == 0) {
                // Kernel notification buffer overflow (ERROR_NOTIFY_ENUM_DIR):
                // schedule reload of all non-self-written domains.
                static constexpr ConfigReloadDomain kAllDomains[] = {
                    ConfigReloadDomain::Config,
                    ConfigReloadDomain::Theme,
                    ConfigReloadDomain::Pinned,
                    ConfigReloadDomain::Hotkeys,
                };
                for (ConfigReloadDomain dom : kAllDomains) {
                    if (!IsWithinSelfWriteSuppressionWindow(dom)) {
                        pending_domains |= dom;
                    }
                }
                continue;
            }

            size_t offset = 0;
            const size_t valid_bytes =
                (std::min)(static_cast<size_t>(bytes_returned), notify_buffer.size());
            const size_t header_min = offsetof(FILE_NOTIFY_INFORMATION, FileName);

            while (offset + header_min <= valid_bytes) {
                const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(
                    notify_buffer.data() + offset);
                const size_t max_name_bytes = valid_bytes - (offset + header_min);
                const size_t name_bytes =
                    (std::min)(static_cast<size_t>(info->FileNameLength), max_name_bytes);
                const std::wstring_view changed_name(
                    info->FileName, name_bytes / sizeof(wchar_t));

                const ConfigReloadDomain domain = ClassifyChangedFileName(changed_name);
                if (domain != ConfigReloadDomain::None &&
                    !IsWithinSelfWriteSuppressionWindow(domain)) {
                    pending_domains |= domain;
                }

                if (info->NextEntryOffset == 0 ||
                    info->NextEntryOffset > (valid_bytes - offset)) {
                    break;
                }
                offset += info->NextEntryOffset;
            }
        } else {
            break;
        }
    }

    if (io_pending) {
        DWORD cancelled_bytes = 0;
        ::CancelIoEx(dir_handle, &ov);
        ::GetOverlappedResult(dir_handle, &ov, &cancelled_bytes, TRUE);
    }

    ::CloseHandle(io_event);
    ::CloseHandle(dir_handle);
}

ConfigReloadDomain ConfigCenter::ClassifyChangedFileName(std::wstring_view filename) noexcept {
    auto eq_icase = [](std::wstring_view a, std::wstring_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            wchar_t ca = a[i];
            wchar_t cb = b[i];
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
            if (ca != cb) return false;
        }
        return true;
    };

    if (eq_icase(filename, kConfigTomlFileName)) {
        return ConfigReloadDomain::Config;
    }
    if (eq_icase(filename, kThemeTomlFileName)) {
        return ConfigReloadDomain::Theme;
    }
    if (eq_icase(filename, kPinnedTomlFileName)) {
        return ConfigReloadDomain::Pinned;
    }
    if (eq_icase(filename, kHotkeysTomlFileName)) {
        return ConfigReloadDomain::Hotkeys;
    }
    return ConfigReloadDomain::None;
}

void ConfigCenter::BeginSelfWrite(ConfigReloadDomain domain) noexcept {
    std::lock_guard<std::mutex> lock(self_write_mutex_);
    const size_t idx = DomainToIndex(domain);
    ++in_flight_self_writes_[idx];
    last_self_write_tick_ms_[idx] = ::GetTickCount64();
}

void ConfigCenter::EndSelfWrite(ConfigReloadDomain domain) noexcept {
    std::lock_guard<std::mutex> lock(self_write_mutex_);
    const size_t idx = DomainToIndex(domain);
    if (in_flight_self_writes_[idx] > 0) {
        --in_flight_self_writes_[idx];
    }
    last_self_write_tick_ms_[idx] = ::GetTickCount64();
}

void ConfigCenter::MarkSelfWriteTimestamp(ConfigReloadDomain domain) noexcept {
    std::lock_guard<std::mutex> lock(self_write_mutex_);
    last_self_write_tick_ms_[DomainToIndex(domain)] = ::GetTickCount64();
}

bool ConfigCenter::IsWithinSelfWriteSuppressionWindow(ConfigReloadDomain domain) const noexcept {
    std::lock_guard<std::mutex> lock(self_write_mutex_);
    const size_t idx = DomainToIndex(domain);
    if (in_flight_self_writes_[idx] > 0) {
        return true;
    }
    const uint64_t last_tick = last_self_write_tick_ms_[idx];
    if (last_tick == 0) {
        return false;
    }
    const uint64_t now_tick = ::GetTickCount64();
    return (now_tick >= last_tick) && ((now_tick - last_tick) <= kSelfWriteSuppressionWindowMs);
}

std::string ConfigCenter::SerializeAppConfigToToml(const AppConfig& cfg) {
    std::string clsids_str = "[";
    for (size_t i = 0; i < cfg.file_manager.blocked_context_menu_clsids.size(); ++i) {
        if (i > 0) {
            clsids_str += ", ";
        }
        clsids_str += "\"";
        clsids_str += EscapeTomlString(
            FileSystemUtils::WideToUtf8(cfg.file_manager.blocked_context_menu_clsids[i]));
        clsids_str += "\"";
    }
    clsids_str += "]";

    std::string disabled_defaults_str = "[";
    for (size_t i = 0; i < cfg.launcher_plugin.disabled_default_sources.size(); ++i) {
        if (i > 0) {
            disabled_defaults_str += ", ";
        }
        disabled_defaults_str += "\"";
        disabled_defaults_str += EscapeTomlString(cfg.launcher_plugin.disabled_default_sources[i]);
        disabled_defaults_str += "\"";
    }
    disabled_defaults_str += "]";

    std::string custom_paths_str = "[";
    for (size_t i = 0; i < cfg.launcher_plugin.custom_paths.size(); ++i) {
        if (i > 0) {
            custom_paths_str += ", ";
        }
        custom_paths_str += "\"";
        custom_paths_str += EscapeTomlString(
            FileSystemUtils::WideToUtf8(cfg.launcher_plugin.custom_paths[i]));
        custom_paths_str += "\"";
    }
    custom_paths_str += "]";

    std::string scan_roots_toml;
    for (const auto& root : cfg.launcher_plugin.scan_roots) {
        if (root.path.empty()) {
            continue;
        }
        scan_roots_toml += std::format(
            "[[plugins.launcher.scan_roots]]\n"
            "path = \"{}\"\n"
            "max_depth = {}\n\n",
            EscapeTomlString(FileSystemUtils::WideToUtf8(root.path)),
            std::clamp(root.max_depth, 1, 6));
    }

    std::string custom_roots_toml;
    for (const auto& root : cfg.launcher_plugin.custom_roots) {
        if (root.path.empty()) {
            continue;
        }
        custom_roots_toml += std::format(
            "[[plugins.launcher.custom_roots]]\n"
            "path = \"{}\"\n"
            "max_depth = {}\n\n",
            EscapeTomlString(FileSystemUtils::WideToUtf8(root.path)),
            std::clamp(root.max_depth, 1, 6));
    }

    std::string tile_order_str = "[";
    for (size_t i = 0; i < cfg.flyouts.quick_settings_tile_order.size(); ++i) {
        if (i > 0) {
            tile_order_str += ", ";
        }
        tile_order_str += "\"";
        tile_order_str += EscapeTomlString(cfg.flyouts.quick_settings_tile_order[i]);
        tile_order_str += "\"";
    }
    tile_order_str += "]";

    std::string muted_apps_str = "[";
    for (size_t i = 0; i < cfg.flyouts.notification_muted_apps.size(); ++i) {
        if (i > 0) {
            muted_apps_str += ", ";
        }
        muted_apps_str += "\"";
        muted_apps_str += EscapeTomlString(cfg.flyouts.notification_muted_apps[i]);
        muted_apps_str += "\"";
    }
    muted_apps_str += "]";

    return std::format(
        "[general]\n"
        "language = \"{}\"\n"
        "log_level = \"{}\"\n"
        "auto_check_updates = {}\n"
        "ignored_update_version = \"{}\"\n"
        "power_saver_auto_disable_on_ac = {}\n\n"
        "[desktop]\n"
        "default_show_icons = {}\n"
        "default_auto_arrange = {}\n"
        "default_align_to_grid = {}\n"
        "default_icon_size_tier = \"{}\"\n"
        "default_sort_by = \"{}\"\n"
        "default_sort_ascending = {}\n"
        "show_this_pc = {}\n"
        "show_recycle_bin = {}\n"
        "show_control_panel = {}\n"
        "show_user_folder = {}\n"
        "show_network = {}\n\n"
        "[taskbar]\n"
        "visibility_mode = \"{}\"\n"
        "alignment = \"{}\"\n"
        "height_dip = {}\n"
        "half_hidden_height_dip = {}\n"
        "auto_hide_delay_ms = {}\n"
        "show_on_secondary_monitors = {}\n"
        "multi_monitor_filter = \"{}\"\n"
        "touch_keyboard_icon = \"{}\"\n"
        "show_task_view_button = {}\n"
        "enable_alt_tab_switcher = {}\n"
        "show_clock_seconds = {}\n"
        "clock_date_format = \"{}\"\n"
        "clock_date_pad_zero = {}\n\n"
        "[start_menu]\n"
        "grid_columns = {}\n"
        "grid_rows = {}\n"
        "hide_user_avatar = {}\n"
        "hide_user_name = {}\n\n"
        "[flyouts]\n"
        "quick_settings_style = \"{}\"\n"
        "calendar_first_day_of_week = \"{}\"\n"
        "osd_timeout_ms = {}\n"
        "osd_toast_timeout_ms = {}\n"
        "notifications_enabled = {}\n"
        "notification_sound_enabled = {}\n"
        "notification_do_not_disturb = {}\n"
        "notification_dnd_schedule_enabled = {}\n"
        "notification_dnd_schedule_start_hour = {}\n"
        "notification_dnd_schedule_end_hour = {}\n"
        "notification_dnd_when_duplicating = {}\n"
        "notification_dnd_when_fullscreen = {}\n"
        "notification_dnd_after_feature_update = {}\n"
        "notification_show_unread_indicator = {}\n"
        "notification_timeout_ms = {}\n"
        "notification_muted_apps = {}\n"
        "quick_settings_tile_order = {}\n\n"
        "[file_manager]\n"
        "default_start_page = \"{}\"\n"
        "custom_start_path = \"{}\"\n"
        "open_folder_in_new_window = {}\n"
        "show_file_extensions = {}\n"
        "show_hidden_files = {}\n"
        "show_super_hidden_files = {}\n"
        "show_item_checkboxes = {}\n"
        "enable_third_party_context_menu = {}\n"
        "large_selection_threshold = {}\n"
        "slow_extension_timeout_ms = {}\n"
        "blocked_context_menu_clsids = {}\n\n"
        "[plugins.launcher]\n"
        "enabled = {}\n"
        "scan_roots_customized = {}\n"
        "disabled_default_sources = {}\n"
        "custom_paths = {}\n\n"
        "{}{}"
        "[plugins.clipboard]\n"
        "enabled = {}\n"
        "max_history_items = {}\n"
        "max_image_size_mb = {}\n"
        "ignore_office_delay_render_over_mb = {}\n\n"
        "[plugins.screen_capture]\n"
        "use_enhanced_ocr = {}\n"
        "snip_auto_save = {}\n"
        "snip_save_dir = \"{}\"\n"
        "record_save_dir = \"{}\"\n"
        "record_fps = {}\n"
        "record_quality = \"{}\"\n"
        "record_encoder_mode = \"{}\"\n"
        "record_codec = \"{}\"\n"
        "record_gpu_id = \"{}\"\n\n"
        "[startup]\n"
        "enabled = {}\n"
        "delay_ms = {}\n",
        EscapeTomlString(cfg.general.language),
        EscapeTomlString(cfg.general.log_level),
        cfg.general.auto_check_updates,
        EscapeTomlString(cfg.general.ignored_update_version),
        cfg.general.power_saver_auto_disable_on_ac,
        cfg.desktop.default_show_icons,
        cfg.desktop.default_auto_arrange,
        cfg.desktop.default_align_to_grid,
        EscapeTomlString(cfg.desktop.default_icon_size_tier),
        EscapeTomlString(cfg.desktop.default_sort_by),
        cfg.desktop.default_sort_ascending,
        cfg.desktop.show_this_pc,
        cfg.desktop.show_recycle_bin,
        cfg.desktop.show_control_panel,
        cfg.desktop.show_user_folder,
        cfg.desktop.show_network,
        EscapeTomlString(cfg.taskbar.visibility_mode),
        EscapeTomlString(cfg.taskbar.alignment),
        cfg.taskbar.height_dip,
        cfg.taskbar.half_hidden_height_dip,
        cfg.taskbar.auto_hide_delay_ms,
        cfg.taskbar.show_on_secondary_monitors,
        EscapeTomlString(cfg.taskbar.multi_monitor_filter),
        EscapeTomlString(cfg.taskbar.touch_keyboard_icon),
        cfg.taskbar.show_task_view_button,
        cfg.taskbar.enable_alt_tab_switcher,
        cfg.taskbar.show_clock_seconds,
        EscapeTomlString(cfg.taskbar.clock_date_format),
        cfg.taskbar.clock_date_pad_zero,
        cfg.start_menu.grid_columns,
        cfg.start_menu.grid_rows,
        cfg.start_menu.hide_user_avatar,
        cfg.start_menu.hide_user_name,
        EscapeTomlString(cfg.flyouts.quick_settings_style),
        EscapeTomlString(cfg.flyouts.calendar_first_day_of_week),
        cfg.flyouts.osd_timeout_ms,
        cfg.flyouts.osd_toast_timeout_ms,
        cfg.flyouts.notifications_enabled,
        cfg.flyouts.notification_sound_enabled,
        cfg.flyouts.notification_do_not_disturb,
        cfg.flyouts.notification_dnd_schedule_enabled,
        cfg.flyouts.notification_dnd_schedule_start_hour,
        cfg.flyouts.notification_dnd_schedule_end_hour,
        cfg.flyouts.notification_dnd_when_duplicating,
        cfg.flyouts.notification_dnd_when_fullscreen,
        cfg.flyouts.notification_dnd_after_feature_update,
        cfg.flyouts.notification_show_unread_indicator,
        cfg.flyouts.notification_timeout_ms,
        muted_apps_str,
        tile_order_str,
        EscapeTomlString(cfg.file_manager.default_start_page),
        EscapeTomlString(FileSystemUtils::WideToUtf8(cfg.file_manager.custom_start_path)),
        cfg.file_manager.open_folder_in_new_window,
        cfg.file_manager.show_file_extensions,
        cfg.file_manager.show_hidden_files,
        cfg.file_manager.show_super_hidden_files,
        cfg.file_manager.show_item_checkboxes,
        cfg.file_manager.enable_third_party_context_menu,
        cfg.file_manager.large_selection_threshold,
        cfg.file_manager.slow_extension_timeout_ms,
        clsids_str,
        cfg.launcher_plugin.enabled,
        cfg.launcher_plugin.scan_roots_customized,
        disabled_defaults_str,
        custom_paths_str,
        scan_roots_toml,
        custom_roots_toml,
        cfg.clipboard_plugin.enabled,
        cfg.clipboard_plugin.max_history_items,
        cfg.clipboard_plugin.max_image_size_mb,
        cfg.clipboard_plugin.ignore_office_delay_render_over_mb,
        cfg.screen_capture_plugin.use_enhanced_ocr,
        cfg.screen_capture_plugin.snip_auto_save,
        EscapeTomlString(FileSystemUtils::WideToUtf8(cfg.screen_capture_plugin.snip_save_dir)),
        EscapeTomlString(FileSystemUtils::WideToUtf8(cfg.screen_capture_plugin.record_save_dir)),
        cfg.screen_capture_plugin.record_fps,
        EscapeTomlString(cfg.screen_capture_plugin.record_quality),
        EscapeTomlString(cfg.screen_capture_plugin.record_encoder_mode),
        EscapeTomlString(cfg.screen_capture_plugin.record_codec),
        EscapeTomlString(cfg.screen_capture_plugin.record_gpu_id),
        cfg.startup.enabled,
        cfg.startup.delay_ms);
}

std::string ConfigCenter::SerializeThemeConfigToToml(const ThemeConfig& theme) {
    auto serialize_palette = [](std::string_view header, const ThemePalette& pal) -> std::string {
        return std::format(
            "[{}]\n"
            "text_primary = \"{}\"\n"
            "text_secondary = \"{}\"\n"
            "border_subtle = \"{}\"\n"
            "danger_color = \"{}\"\n"
            "warning_color = \"{}\"\n"
            "success_color = \"{}\"\n",
            header,
            FormatColorRgbaHex(pal.text_primary),
            FormatColorRgbaHex(pal.text_secondary),
            FormatColorRgbaHex(pal.border_subtle),
            FormatColorRgbaHex(pal.danger_color),
            FormatColorRgbaHex(pal.warning_color),
            FormatColorRgbaHex(pal.success_color));
    };

    const std::string accent_hex = IsValidHexColorLiteral(theme.mode.custom_accent_color_hex)
        ? theme.mode.custom_accent_color_hex
        : FormatColorRgbaHex(theme.mode.custom_accent_color);
    const std::string fallback_hex = IsValidHexColorLiteral(theme.wallpaper.fallback_solid_color_hex)
        ? theme.wallpaper.fallback_solid_color_hex
        : FormatColorRgbaHex(theme.wallpaper.fallback_solid_color);

    auto serialize_wide_array = [](const std::vector<std::wstring>& items) -> std::string {
        std::string out = "[";
        const size_t limit = (std::min)(items.size(), size_t{5});
        for (size_t i = 0; i < limit; ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += '"';
            out += EscapeTomlString(FileSystemUtils::WideToUtf8(items[i]));
            out += '"';
        }
        out += "]";
        return out;
    };

    return std::format(
        "[mode]\n"
        "color_mode = \"{}\"\n"
        "use_system_accent = {}\n"
        "custom_accent_color = \"{}\"\n\n"
        "[wallpaper]\n"
        "mode = \"{}\"\n"
        "fit_mode = \"{}\"\n"
        "wallpaper_landscape = \"{}\"\n"
        "wallpaper_portrait = \"{}\"\n"
        "wallpaper_portrait_history = {}\n"
        "lockscreen_landscape = \"{}\"\n"
        "lockscreen_portrait = \"{}\"\n"
        "lockscreen_portrait_history = {}\n"
        "fallback_solid_color = \"{}\"\n"
        "show_shortcut_arrow = {}\n\n"
        "[materials]\n"
        "style = \"{}\"\n"
        "corner_radius_dip = {:.1f}\n\n"
        "[typography]\n"
        "font_family = \"{}\"\n"
        "cjk_fallback_font = \"{}\"\n"
        "icon_font_family = \"{}\"\n"
        "base_font_size_dip = {:.1f}\n\n"
        "{}\n"
        "{}",
        EscapeTomlString(theme.mode.color_mode),
        theme.mode.use_system_accent,
        EscapeTomlString(accent_hex),
        EscapeTomlString(theme.wallpaper.mode),
        EscapeTomlString(theme.wallpaper.fit_mode),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.wallpaper.wallpaper_landscape)),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.wallpaper.wallpaper_portrait)),
        serialize_wide_array(theme.wallpaper.wallpaper_portrait_history),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.wallpaper.lockscreen_landscape)),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.wallpaper.lockscreen_portrait)),
        serialize_wide_array(theme.wallpaper.lockscreen_portrait_history),
        EscapeTomlString(fallback_hex),
        theme.wallpaper.show_shortcut_arrow,
        EscapeTomlString(theme.materials.style),
        theme.materials.corner_radius_dip,
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.typography.font_family)),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.typography.cjk_fallback_font)),
        EscapeTomlString(FileSystemUtils::WideToUtf8(theme.typography.icon_font_family)),
        theme.typography.base_font_size_dip,
        serialize_palette("palette.dark", theme.dark_palette),
        serialize_palette("palette.light", theme.light_palette));
}

std::string ConfigCenter::SerializePinnedConfigToToml(const PinnedConfig& cfg) {
    std::string out = "# LiteShell Pinned Items & Quick Access Configuration\n\n";

    auto append_app_items = [&](std::string_view table_header,
                                const std::vector<PinnedAppItem>& items) {
        for (const auto& item : items) {
            out += std::format("[[{}]]\n", table_header);
            out += std::format("id = \"{}\"\n", EscapeTomlString(item.id));
            out += std::format(
                "name = \"{}\"\n", EscapeTomlString(FileSystemUtils::WideToUtf8(item.name)));
            out += std::format("type = \"{}\"\n", EscapeTomlString(item.type));
            if (!item.aumid.empty()) {
                out += std::format(
                    "aumid = \"{}\"\n", EscapeTomlString(FileSystemUtils::WideToUtf8(item.aumid)));
            }
            out += std::format(
                "target = \"{}\"\n", EscapeTomlString(FileSystemUtils::WideToUtf8(item.target)));
            out += std::format(
                "args = \"{}\"\n", EscapeTomlString(FileSystemUtils::WideToUtf8(item.args)));
            out += std::format(
                "working_dir = \"{}\"\n",
                EscapeTomlString(FileSystemUtils::WideToUtf8(item.working_dir)));
            out += std::format(
                "icon_cache = \"{}\"\n",
                EscapeTomlString(FileSystemUtils::WideToUtf8(item.icon_cache)));
            out += std::format("run_as_admin = {}\n\n", item.run_as_admin);
        }
    };

    append_app_items("start_menu.items", cfg.start_menu_items);
    append_app_items("taskbar.items", cfg.taskbar_items);

    if (cfg.quick_access_items.empty() && cfg.quick_access_initialized) {
        out += "[file_manager]\n";
        out += "quick_access_initialized = true\n\n";
    } else {
        for (const auto& qa : cfg.quick_access_items) {
            out += "[[file_manager.quick_access]]\n";
            out += std::format("id = \"{}\"\n", EscapeTomlString(qa.id));
            out += std::format(
                "name = \"{}\"\n", EscapeTomlString(FileSystemUtils::WideToUtf8(qa.name)));
            out += std::format(
                "target_path = \"{}\"\n",
                EscapeTomlString(FileSystemUtils::WideToUtf8(qa.target_path)));
            if (!qa.volume_serial.empty() && !qa.file_id.empty()) {
                out += std::format("volume_serial = \"{}\"\n", EscapeTomlString(qa.volume_serial));
                out += std::format("file_id = \"{}\"\n", EscapeTomlString(qa.file_id));
            }
            out += "\n";
        }
    }

    return out;
}

} // namespace liteshell::core
