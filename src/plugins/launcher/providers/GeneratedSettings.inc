// 系统设置、控制面板 (control.exe / .cpl)、MMC 管理单元 (.msc)、系统实用工具 (.exe) 与 Shell 文件夹综合字典
// 经严格去伪存真清理：仅保留真实有效、功能对口、图标完整的 Win32 / 控制面板 / MMC / Shell 词条

static const struct {
    const wchar_t* NameZh;
    const wchar_t* NameEn;
    const wchar_t* Pinyin;
    const wchar_t* SearchTerms;
    const wchar_t* Executable;
    const wchar_t* Arguments;
    const wchar_t* IconPath;
    int            IconId;
} g_settings_maps[] = {
    // =========================================================================
    // 0. LiteShell 设置面板原生托管项 (LiteShell Settings Panel Tabs)
    // =========================================================================
    { L"设置", L"Settings", L"SheZhi", L"系统设置 XiTongSheZhi settings config preferences shezhi sheding", L"internal://settings", L"", L"", static_cast<int>(core::FluentIconGlyph::Settings) },
    { L"个性化", L"Personalization", L"GeXingHua", L"壁纸 BiZhi Wallpaper 桌面背景 ZhuoMianBeiJing 锁屏 SuoPing Lock Screen 主题 ZhuTi Theme 深色模式 ShenSeMoShi 浅色模式 Dark Mode Light Mode 强调色 QiangDiaoSe Accent Color 外观 材质 Mica Acrylic 桌面图标", L"internal://settings/personalization", L"", L"", static_cast<int>(core::FluentIconGlyph::Personalize) },
    { L"任务栏与面板", L"Taskbar & panels", L"RenWuLanYuMianBan", L"任务栏设置 RenWuLanSheZhi Taskbar Settings 开始菜单 KaiShiCaiDan Start Menu 弹出面板 通知中心 控制中心 截屏 JiePing 录屏 LuPing Screenshot Screen Capture", L"internal://settings/taskbar", L"", L"", static_cast<int>(core::FluentIconGlyph::TaskbarPanels) },
    { L"显示与设备", L"Display & hardware", L"XianShiYuSheBei", L"显示器 XianShiQi Display 显示设置 XianShiSheZhi 硬件与设备 YingJianYuSheBei Hardware 分辨率 FenBianLv Resolution 缩放 SuoFang Scale 刷新率 ShuaXinLv Refresh Rate 屏幕方向 HDR 夜间模式 YeJianMoShi Night Light 图形与性能 TuXingYuXingNeng Graphics GPU HAGS 电源与睡眠 DianYuanYuShuiMian Power Sleep 存储 CunChu Storage 临时文件清理 存储感知", L"internal://settings/display", L"", L"", static_cast<int>(core::FluentIconGlyph::SecondScreen) },
    { L"蓝牙与连接", L"Bluetooth & connections", L"LanYaYuLianJie", L"蓝牙 LanYa Bluetooth 设备配对 外设 触控板 ChuKongBan Touchpad 鼠标 ShuBiao Mouse 双击速度 键盘 JianPan Keyboard 光标闪烁 辅助功能 FuZhuGongNeng Accessibility 防误触 粘滞键 NianZhiJian Sticky Keys 筛选键 切换键 高对比度 颜色滤镜 打印机与扫描仪 DaYinJiHeSaoMiaoYi Printers Scanners", L"internal://settings/devices", L"", L"", static_cast<int>(core::FluentIconGlyph::Bluetooth) },
    { L"辅助功能与防误触", L"Accessibility & anti-misclick", L"FuZhuGongNengYuFangWuChu", L"辅助功能 FuZhuGongNeng Ease of Access 粘滞键 NianZhiJian Sticky Keys Shift 筛选键 ShaiXuanJian Filter Keys 切换键 QieHuanJian Toggle Keys 高对比度热键 High Contrast 颜色滤镜 YanSeLvJing Color Filter", L"internal://settings/devices#accessibility", L"", L"", static_cast<int>(core::FluentIconGlyph::Keyboard) },
    { L"网络设置", L"Network & Internet", L"WangLuoSheZhi", L"网络 WangLuo Network Internet Wi-Fi WLAN 无线网络 WuXianWangLuo 以太网 Ethernet 移动热点 YiDongReDian Hotspot 飞行模式 FeiXingMoShi Airplane Mode VPN 系统代理 XiTongDaiLi Proxy 网络维护 网络重置 DNS IP", L"internal://settings/network", L"", L"", static_cast<int>(core::FluentIconGlyph::Wifi) },
    { L"时间与语言", L"Time & language", L"ShiJianYuYuYan", L"日期和时间 RiQiHeShiJian Date Time 时区 ShiQu Timezone 夏令时 时间同步 NTP 语言与输入法 YuYanYuShuRuFa Language Input 输入法 ShuRuFa IME 键盘布局 Keyboard", L"internal://settings/time-language", L"", L"", static_cast<int>(core::FluentIconGlyph::Clock) },
    { L"Windows 安全中心", L"Windows Security", L"WindowsAnQuanZhongXin", L"安全中心 AnQuanZhongXin Security Center windowsdefender defender 病毒和威胁防护 BingDuHeWeiXieFangHu Virus Threat Protection 杀毒 ShaDu 实时保护 隔离区 排除项 保护历史 扫描", L"internal://settings/security", L"", L"", static_cast<int>(core::FluentIconGlyph::ShieldAdmin) },
    { L"Windows 更新", L"Windows Update", L"WindowsGengXin", L"windowsupdate wu 检查更新 JianChaGengXin 系统更新 XiTongGengXin 暂停更新 ZanTingGengXin 活动时间 更新选项 更新历史 卸载更新 Check for updates", L"internal://settings/windows-update", L"", L"", static_cast<int>(core::FluentIconGlyph::WindowsUpdate) },
    { L"关于与激活", L"About & activation", L"GuanYuYuJiHuo", L"关于 GuanYu About 此电脑规格 设备信息 SheBeiXinXi 设备规格 重命名电脑 Rename PC Windows 激活 JiHuo Activation 产品密钥 Product Key 系统规格", L"internal://settings/about", L"", L"", static_cast<int>(core::FluentIconGlyph::Info) },
    { L"LiteShell 设置", L"LiteShell Settings", L"LiteShellSheZhi", L"启动器设置 QiDongQiSheZhi Launcher Settings 扫描目录 更新 维护 日志 配置", L"internal://settings/liteshell", L"", L"", static_cast<int>(core::FluentIconGlyph::Settings) },

    // =========================================================================
    // 1. 控制面板主入口与帐户设置 (Accounts & User Profiles)
    // =========================================================================
    { L"控制面板", L"Control Panel", L"KongZhiMianBan", L"control.exe 所有控制面板项 SuoYouKongZhiMianBanXiang", L"control.exe", L"", L"shell32.dll", -137 },
    { L"用户帐户", L"User Accounts", L"YongHuZhangHu", L"Microsoft.UserAccounts 账户信息 帐户信息 Account info", L"control.exe", L"/name Microsoft.UserAccounts", L"usercpl.dll", -1 },
    { L"用户帐户管理 (netplwiz)", L"User Accounts (netplwiz)", L"YongHuZhangHuGuanLiNetplwiz", L"netplwiz control userpasswords2 自动登录 ZiDongDengLu 免密登录 密码登录 Password 其他用户 QiTaYongHu users", L"netplwiz.exe", L"", L"usercpl.dll", -1 },
    { L"更改用户帐户控制设置", L"Change User Account Control settings", L"GengGaiYongHuZhangHuKongZhiSheZhi", L"UAC UserAccountControlSettings", L"UserAccountControlSettings.exe", L"", L"UserAccountControlSettings.exe", 0 },
    { L"凭据管理器", L"Credential Manager", L"PingJuGuanLiQi", L"keymgr 密码 MiMa Password 凭据管理 Credential Web凭据 Windows凭据", L"control.exe", L"/name Microsoft.CredentialManager", L"Vault.dll", -1 },
    { L"备份和还原储存的凭据", L"Stored User Names and Passwords", L"BeiFenHeHaiYuanChuCunDePingJu", L"credwiz 密码备份向导", L"credwiz.exe", L"", L"credwiz.exe", 0 },

    // =========================================================================
    // 2. 应用、可选功能与启动项 (Apps & Features)
    // =========================================================================
    { L"应用和功能", L"Apps & Features", L"YingYongHeGongNeng", L"appwiz.cpl 卸载程序 XieZaiChengXu 添加或删除程序 Add or remove programs Uninstall programs 删除程序 ShanChuChengXu Remove 更改程序 GengGaiChengXu Change 修复程序 XiuFuChengXu Repair", L"control.exe", L"appwiz.cpl", L"appwiz.cpl", 0 },
    { L"程序与功能", L"Programs and Features", L"ChengXuYuGongNeng", L"appwiz.cpl 程序和功能 卸载程序 添加或删除程序 Add or remove programs Uninstall", L"control.exe", L"/name Microsoft.ProgramsAndFeatures", L"appwiz.cpl", 0 },
    { L"启用或关闭 Windows 功能", L"Turn Windows features on or off", L"QiYongHuoGuanBiWindowsGongNeng", L"OptionalFeatures 可选功能 KeXuanGongNeng Windows功能 Hyper-V WSL", L"OptionalFeatures.exe", L"", L"OptionalFeatures.exe", 0 },
    { L"启动应用", L"Startup apps", L"QiDongYingYong", L"taskmgr 开机自启 KaiJiZiQi Startup 自启动进程", L"taskmgr.exe", L"/0 /startup", L"taskmgr.exe", 0 },

    // =========================================================================
    // 3. 设备、蓝牙、打印机、鼠标键盘与输入外设 (Devices & Peripherals)
    // =========================================================================
    { L"设备和打印机", L"Devices and Printers", L"SheBeiHeDaYinJi", L"printers 打印机和扫描仪 DaYinJiHeSaoMiaoYi 打印队列 默认打印机 扫描仪 scanner 外设管理 Devices", L"explorer.exe", L"shell:::{A8A91A66-3A7D-4424-8D24-04E180695C7A}", L"DeviceCenter.dll", -1 },
    { L"触控板", L"Touchpad", L"ChuKongBan", L"精确式触控板 Precision Touchpad 手势 滚动方向 轻击 灵敏度", L"internal://settings/devices", L"", L"main.cpl", 0 },
    { L"添加打印机", L"Add a printer", L"TianJiaDaYinJi", L"printui 添加打印机向导", L"rundll32.exe", L"printui.dll,PrintUIEntryDPIAware /il", L"imageres.dll", -51 },
    { L"添加设备", L"Add a device", L"TianJiaSheBei", L"DevicePairingWizard 配对设备 外设连接", L"DevicePairingWizard.exe", L"", L"DeviceCenter.dll", -1 },
    { L"添加硬件", L"Add Hardware", L"TianJiaYingJian", L"hdwwiz.cpl hdwwiz.exe", L"hdwwiz.exe", L"", L"hdwwiz.cpl", 0 },
    { L"蓝牙文件传送", L"Bluetooth File Transfer", L"LanYaWenJianChuanSong", L"fsquirt 蓝牙发送接收 LanYaFaSongJieShou", L"fsquirt.exe", L"", L"fsquirt.exe", 0 },
    { L"设备管理器", L"Device Manager", L"SheBeiGuanLiQi", L"hdwwiz.cpl devmgmt.msc PNP 硬件驱动 USB 摄像头 Webcam 照相机 扫描仪 生物识别", L"devmgmt.msc", L"", L"devmgr.dll", 4 },
    { L"自动播放", L"AutoPlay", L"ZiDongBoFang", L"Microsoft.AutoPlay", L"control.exe", L"/name Microsoft.AutoPlay", L"autoplay.dll", -1 },
    { L"鼠标", L"Mouse", L"ShuBiao", L"main.cpl 鼠标设置 鼠标属性 小键盘 XiaoJianPan Keypad", L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl", L"main.cpl", 0 },
    { L"鼠标指针", L"Mouse pointer", L"ShuBiaoZhiZhen", L"main.cpl 指针方案 光标样式", L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,,1", L"main.cpl", -100 },
    { L"滚轮", L"Wheel", L"GunLun", L"main.cpl 鼠标滚轮", L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,@0,3", L"main.cpl", -100 },
    { L"键盘", L"Keyboard", L"JianPan", L"main.cpl 键入 Typing 键盘属性 打印屏幕 DaYinPingMu Print screen 快捷键 KuaiJieJian Shortcuts 滚动锁定 GunDongSuoDing Scroll Lock 大写锁定 DaXieSuoDing Caps Num", L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,@1", L"main.cpl", -200 },
    { L"游戏控制器", L"Game Controllers", L"YouXiKongZhiQi", L"joy.cpl 手柄设置 Gamepad 游戏杆 Joystick USB游戏控制器", L"rundll32.exe", L"shell32.dll,Control_RunDLL joy.cpl", L"joy.cpl", 0 },

    // =========================================================================
    // 4. 轻松使用 / 辅助功能与语音 (Ease of Access & Speech)
    // =========================================================================
    { L"轻松访问中心", L"Ease of Access Center", L"QingSongFangWenZhongXin", L"轻松使用设置中心 辅助功能", L"control.exe", L"/name Microsoft.EaseOfAccessCenter", L"accessibilitycpl.dll", -1 },
    { L"屏幕键盘", L"On-Screen Keyboard", L"PingMuJianPan", L"osk 软键盘 RuanJianPan 虚拟键盘 XuNiJianPan", L"osk.exe", L"", L"osk.exe", 0 },
    { L"放大镜", L"Magnifier", L"FangDaJing", L"magnify 缩放 SuoFang Zoom", L"magnify.exe", L"", L"magnify.exe", 0 },
    { L"讲述人", L"Narrator", L"JiangShuRen", L"narrator 屏幕阅读器", L"narrator.exe", L"", L"accessibilitycpl.dll", -1 },
    { L"语音识别与文本转语音", L"Speech Recognition & Text to Speech", L"YuYinShiBieYuWenBenZhuanYuYin", L"sapi.cpl 语音 YuYin Speech 语音识别 YuYinShiBie 文本转语音 WenBenZhuanYuYin TTS", L"rundll32.exe", L"shell32.dll,Control_RunDLL Speech\\SpeechUX\\sapi.cpl", L"Speech\\SpeechUX\\sapi.cpl", 0 },

    // =========================================================================
    // 5. 网络和 Internet 设置 (Network & Internet)
    // =========================================================================
    { L"网络与共享中心", L"Network and Sharing Center", L"WangLuoYuGongXiangZhongXin", L"网络和共享中心 NetworkAndSharingCenter 网络状态", L"control.exe", L"/name Microsoft.NetworkAndSharingCenter", L"netcenter.dll", -1 },
    { L"网络连接", L"Network Connections", L"WangLuoLianJie", L"ncpa.cpl netconnections 以太网 YiTaiWang Ethernet WLAN Wi-Fi 无线 网络适配器 WangKa 网卡 DNS DHCP IP 网关", L"control.exe", L"ncpa.cpl", L"ncpa.cpl", 0 },
    { L"Internet 选项", L"Internet Options", L"InternetXuanXiang", L"inetcpl.cpl 网络属性 SSL TLS 证书 缓存 Cookie", L"control.exe", L"/name Microsoft.InternetOptions", L"inetcpl.cpl", 0 },
    { L"代理", L"Proxy", L"DaiLi", L"inetcpl.cpl 代理服务器 LAN Proxy", L"rundll32.exe", L"shell32.dll,Control_RunDLL inetcpl.cpl,,4", L"inetcpl.cpl", -4487 },
    { L"拨号", L"Dial-up", L"BoHao", L"rasphone 宽带连接 PPPoE", L"rasphone.exe", L"", L"rasdlg.dll", 0 },
    { L"VPN", L"VPN", L"Vpn", L"rasphone 虚拟专用网络", L"rasphone.exe", L"", L"rasdlg.dll", 0 },
    { L"电话和调制解调器", L"Phone and Modem", L"DianHuaHeDiaoZhiJieDiaoQi", L"modem.cpl telephon.cpl", L"control.exe", L"/name Microsoft.PhoneAndModem", L"telephon.cpl", 0 },

    // =========================================================================
    // 6. 个性化、主题、字体与桌面图标 (Personalization & Fonts)
    // =========================================================================
    { L"主题", L"Themes", L"ZhuTi", L"桌面主题 声音方案 鼠标指针方案", L"explorer.exe", L"shell:::{ED834ED6-4B5A-4bfe-8F11-A626DCB6A921}", L"themecpl.dll", -1 },
    { L"桌面图标设置", L"Desktop Icon Settings", L"ZhuoMianTuBiaoSheZhi", L"desk.cpl 显示桌面图标 XianShiZhuoMianTuBiao 计算机图标 JiSuanJiTuBiao", L"rundll32.exe", L"shell32.dll,Control_RunDLL desk.cpl,,0", L"desk.cpl", 0 },
    { L"更改屏幕保护程序", L"Screen saver settings", L"GengGaiPingMuBaoHuChengXu", L"desk.cpl 更改屏幕保护 屏保 PingBao 超时 ChaoShi Timeout", L"rundll32.exe", L"shell32.dll,Control_RunDLL desk.cpl,,1", L"desk.cpl", 0 },
    { L"字体", L"Fonts", L"ZiTi", L"shell:Fonts 字体管理 字体设置", L"explorer.exe", L"shell:Fonts", L"fontext.dll", 0 },
    { L"ClearType 文本调谐器", L"ClearType Text Tuner", L"CleartypeWenBenTiaoXieQi", L"cttune 字体平滑 ZiTiPingHua 字体发虚 ZiTiFaXu 文本清晰度", L"cttune.exe", L"", L"cttune.exe", 0 },

    // =========================================================================
    // 7. 系统、显示色彩、声音、电源、存储与远程桌面 (System, Audio & Power)
    // =========================================================================
    { L"系统属性", L"System Properties", L"XiTongShuXing", L"sysdm.cpl 系统设置 XiTongSheZhi 硬件属性 YingJianShuXing", L"rundll32.exe", L"shell32.dll,Control_RunDLL sysdm.cpl", L"sysdm.cpl", 0 },
    { L"高级系统设置", L"Advanced System Settings", L"GaoJiXiTongSheZhi", L"SystemPropertiesAdvanced sysdm.cpl 虚拟内存 XuNiNeiCun", L"SystemPropertiesAdvanced.exe", L"", L"SystemPropertiesAdvanced.exe", 0 },
    { L"编辑系统环境变量", L"Edit the system environment variables", L"BianJiXiTongHuanJingBianLiang", L"环境变量 HuanJingBianLiang 系统变量 XiTongBianLiang PATH Env vars sysdm.cpl systempropertiesadvanced", L"SystemPropertiesAdvanced.exe", L"", L"SystemPropertiesAdvanced.exe", 0 },
    { L"编辑帐户的环境变量", L"Edit environment variables for your account", L"BianJiZhangHuDeHuanJingBianLiang", L"用户变量 YongHuBianLiang 用户环境变量 User Env vars sysdm.cpl", L"rundll32.exe", L"sysdm.cpl,EditEnvironmentVariables", L"sysdm.cpl", 0 },
    { L"硬件与驱动安装属性", L"Hardware Properties", L"YingJianYuQuDongAnZhuangShuXing", L"SystemPropertiesHardware 设备管理器入口", L"SystemPropertiesHardware.exe", L"", L"imageres.dll", -149 },
    { L"数据执行保护", L"Data Execution Prevention", L"ShuJuZhiXingBaoHu", L"SystemPropertiesDataExecutionPrevention DEP", L"SystemPropertiesDataExecutionPrevention.exe", L"", L"imageres.dll", -149 },
    { L"显示颜色校准", L"Display Color Calibration", L"XianShiYanSeJiaoZhun", L"dccw 屏幕校准 PingMuJiaoZhun 伽马 Gamma 对比度 DuiBiDu", L"dccw.exe", L"", L"dccw.exe", 0 },
    { L"颜色管理", L"Color Management", L"YanSeGuanLi", L"colorcpl ICC配置文件 色彩管理", L"control.exe", L"/name Microsoft.ColorManagement", L"colorcpl.exe", -5 },
    { L"声音", L"Sound", L"ShengYin", L"mmsys.cpl 音频 YinPin Audio 音频设置 多媒体 Volume 音量", L"rundll32.exe", L"shell32.dll,Control_RunDLL mmsys.cpl", L"mmsys.cpl", 0 },
    { L"录音与麦克风设置", L"Recording Devices", L"LuYinYuMaiKeFengSheZhi", L"mmsys.cpl 麦克风 MaiKeFeng Microphone 录音设备 LuYinSheZhi Recording", L"rundll32.exe", L"shell32.dll,Control_RunDLL mmsys.cpl,,1", L"mmsys.cpl", 0 },
    { L"音量合成器", L"Volume Mixer", L"YinLiangHeChengQi", L"sndvol 调整系统音量 DiaoZhengXiTongYinLiang 应用音量", L"sndvol.exe", L"", L"sndvol.exe", 0 },
    { L"电源选项", L"Power Options", L"DianYuanXuanXiang", L"powercfg.cpl 电源和休眠 DianYuanHeXiuMian Power and sleep 电源计划", L"control.exe", L"powercfg.cpl", L"powercfg.cpl", 0 },
    { L"Windows 移动中心", L"Windows Mobility Center", L"WindowsYiDongZhongXin", L"mblctr 笔记本亮度 电池电源 演示设置", L"control.exe", L"/name Microsoft.MobilityCenter", L"mblctr.exe", 0 },
    { L"磁盘清理", L"Disk Cleanup", L"CiPanQingLi", L"cleanmgr 释放磁盘空间 ShiFangCiPanKongJian 存储感知 CunChuGanZhi Free up disk space", L"cleanmgr.exe", L"", L"cleanmgr.exe", 0 },
    { L"远程桌面", L"Remote Desktop", L"YuanChengZhuoMian", L"SystemPropertiesRemote mstsc", L"SystemPropertiesRemote.exe", L"", L"imageres.dll", -149 },
    { L"远程桌面连接", L"Remote Desktop Connection", L"YuanChengZhuoMianLianJie", L"mstsc RDP 远程控制电脑", L"mstsc.exe", L"", L"mstsc.exe", 0 },
    { L"RemoteApp 和桌面连接", L"RemoteApp and Desktop Connections", L"RemoteappHeZhuoMianLianJie", L"tsworkspace", L"control.exe", L"/name Microsoft.RemoteAppAndDesktopConnections", L"tsworkspace.dll", 0 },

    // =========================================================================
    // 8. 时间、语言与区域设置 (Time, Language & Region)
    // =========================================================================
    { L"日期和时间", L"Date and time", L"RiQiHeShiJian", L"timedate.cpl 时区 ShiQu 时间同步 ShiJianTongBu", L"rundll32.exe", L"shell32.dll,Control_RunDLL timedate.cpl", L"timedate.cpl", -50 },
    { L"区域", L"Region", L"QuYu", L"intl.cpl formatting 区域格式 区域与语言 日期时间数字格式", L"rundll32.exe", L"shell32.dll,Control_RunDLL intl.cpl", L"intl.cpl", -200 },
    { L"安装或卸载显示语言", L"Install or Uninstall Display Languages", L"AnZhuangHuoXieZaiXianShiYuYan", L"lpksetup 语言包 YuYanBao Language Pack", L"lpksetup.exe", L"", L"lpksetup.exe", 0 },
    { L"管理非 Unicode 程序语言", L"Administrative Language Settings", L"GuanLiFeiUnicodeChengXuYuYan", L"intl.cpl 系统区域设置 乱码修复 Locale", L"rundll32.exe", L"shell32.dll,Control_RunDLL intl.cpl,,1", L"intl.cpl", -200 },

    // =========================================================================
    // 9. 安全和维护、防火墙、激活、备份与恢复 (Security, Activation, Backup & Recovery)
    // =========================================================================
    { L"安全和维护", L"Security and Maintenance", L"AnQuanHeWeiHu", L"wscui.cpl ActionCenter 操作中心 CaoZuoZhongXin", L"control.exe", L"/name Microsoft.ActionCenter", L"wscui.cpl", 0 },
    { L"Windows 防火墙", L"Windows Firewall", L"WindowsFangHuoQiang", L"firewall.cpl Microsoft.WindowsFirewall", L"control.exe", L"firewall.cpl", L"FirewallControlPanel.dll", -1 },
    { L"BitLocker 驱动器加密", L"BitLocker Drive Encryption", L"BitlockerQuDongQiJiaMi", L"fvewiz 加密 JiaMi Encryption 驱动加密", L"explorer.exe", L"shell:::{D9EF8727-CAC2-4e60-809E-86F80A666C91}", L"fvecpl.dll", -1 },
    { L"备份和还原", L"Backup and Restore", L"BeiFenHeHaiYuan", L"sdclt 备份 BeiFen Backup Windows 7", L"control.exe", L"/name Microsoft.BackupAndRestore", L"sdcpl.dll", -1 },
    { L"恢复", L"Recovery", L"HuiFu", L"Microsoft.Recovery 系统恢复 配置系统还原", L"control.exe", L"/name Microsoft.Recovery", L"imageres.dll", -1022 },
    { L"系统还原", L"System Restore", L"XiTongHaiYuan", L"rstrui 还原系统 HaiYuanXiTong 恢复系统点", L"rstrui.exe", L"", L"rstrui.exe", 0 },

    // =========================================================================
    // 10. 文件夹选项、索引、同步与系统管理小程序 (Control Panel Applets)
    // =========================================================================
    { L"管理工具", L"Administrative Tools", L"GuanLiGongJu", L"admintools Windows工具", L"control.exe", L"/name Microsoft.AdministrativeTools", L"imageres.dll", -114 },
    { L"文件夹选项", L"Folder Options", L"WenJianJiaXuanXiang", L"文件资源管理器选项 扩展名 隐藏文件", L"control.exe", L"/name Microsoft.FolderOptions", L"shell32.dll", -167 },
    { L"索引选项", L"Indexing Options", L"SuoYinXuanXiang", L"srchadmin.dll Windows搜索索引 WindowsSearch Indexing", L"control.exe", L"/name Microsoft.IndexingOptions", L"srchadmin.dll", -201 },
    { L"同步中心", L"Sync Center", L"TongBuZhongXin", L"SyncCenter WorkFolders 工作文件夹 GongZuoWenJianJia", L"control.exe", L"/name Microsoft.SyncCenter", L"SyncCenter.dll", -1000 },
    { L"脱机文件", L"Offline Files", L"TuoJiWenJian", L"cscui.dll 管理脱机文件 GuanLiTuoJiWenJian", L"rundll32.exe", L"shell32.dll,Control_RunDLL cscui.dll", L"SyncCenter.dll", -1000 },
    { L"管理存储空间", L"Manage Storage Spaces", L"GuanLiCunChuKongJian", L"存储池 StorageSpaces", L"control.exe", L"/name Microsoft.StorageSpaces", L"SpaceControl.dll", -1 },
    { L"ODBC 数据源管理员 (64 位)", L"ODBC Data Source Administrator (64-bit)", L"OdbcShuJuYuanGuanLiYuan64Wei", L"odbcad32 数据库连接池 DSN", L"odbcad32.exe", L"", L"odbcad32.exe", 0 },
    { L"ODBC 数据源管理员 (32 位)", L"ODBC Data Source Administrator (32-bit)", L"OdbcShuJuYuanGuanLiYuan32Wei", L"odbccp32.cpl odbcad32 syswow64", L"SysWOW64\\odbcad32.exe", L"", L"odbcad32.exe", 0 },

    // =========================================================================
    // 11. MMC 管理单元 (*.msc)
    // =========================================================================
    { L"Microsoft 管理控制台", L"Microsoft Management Console", L"MicrosoftGuanLiKongZhiTai", L"mmc.exe", L"mmc.exe", L"", L"mmc.exe", 0 },
    { L"授权管理器", L"Authorization Manager", L"ShouQuanGuanLiQi", L"azman.msc", L"azman.msc", L"", L"azroleui.dll", 0 },
    { L"证书 - 当前用户", L"Certificates - Current User", L"ZhengShuDangQianYongHu", L"certmgr.msc 管理用户证书 GuanLiYongHuZhengShu 用户证书", L"certmgr.msc", L"", L"certmgr.dll", 0 },
    { L"证书 - 本地计算机", L"Certificates - Local Computer", L"ZhengShuBenDiJiSuanJi", L"certlm.msc 管理计算机证书 GuanLiJiSuanJiZhengShu 计算机证书", L"certlm.msc", L"", L"certmgr.dll", 0 },
    { L"组件服务", L"Component Services", L"ZuJianFuWu", L"comexp.msc COM-Objects DCOM", L"comexp.msc", L"", L"comres.dll", 0 },
    { L"计算机管理", L"Computer Management", L"JiSuanJiGuanLi", L"compmgmt.msc 系统工具 XiTongGongJu System Tools 网络会话 WangLuoHuiHua Network sessions SMB PNP Device 存储 CunChu Storage GPT MBR", L"compmgmt.msc", L"", L"mycomput.dll", 2 },
    { L"磁盘管理", L"Disk Management", L"CiPanGuanLi", L"diskmgmt.msc 存储 CunChu Storage GPT MBR 硬盘分区 分区 FenQu 格式化 GeShiHua 创建并格式化硬盘分区", L"diskmgmt.msc", L"", L"dmdskres.dll", 0 },
    { L"事件查看器", L"Event Viewer", L"ShiJianChaKanQi", L"eventvwr.msc 系统日志 事件日志 ShiJianRiZhi 查看事件日志", L"eventvwr.msc", L"", L"miguiresource.dll", 0 },
    { L"本地计算机策略", L"Local Computer Policy", L"BenDiJiSuanJiCeLve", L"gpedit.msc 本地组策略编辑器 组策略 ZuCeLve 编辑组策略 BianJiZuCeLve Group Policy", L"gpedit.msc", L"", L"gpedit.dll", 0 },
    { L"本地用户和组", L"Local Users and Groups", L"BenDiYongHuHeZu", L"lusrmgr.msc", L"lusrmgr.msc", L"", L"localsec.dll", 5 },
    { L"性能监视器", L"Performance Monitor", L"XingNengJianShiQi", L"perfmon.msc", L"perfmon.msc", L"", L"wdc.dll", 0 },
    { L"打印管理", L"Print Management", L"DaYinGuanLi", L"printmanagement.msc Printer Spooler", L"printmanagement.msc", L"", L"pmcsnap.dll", 4 },
    { L"策略的结果集", L"Resultant Set of Policy", L"CeLveDeJieGuoJi", L"rsop.msc", L"rsop.msc", L"", L"gpedit.dll", 0 },
    { L"安全配置和分析", L"Security Configuration and Analysis", L"AnQuanPeiZhiHeFenXi", L"secpol.msc 本地安全策略 BenDiAnQuanCeLve Local Security Policy", L"secpol.msc", L"", L"wsecedit.dll", 0 },
    { L"服务", L"Services", L"FuWu", L"services.msc 后台服务 本地服务 BenDiFuWu 查看本地服务", L"services.msc", L"", L"filemgmt.dll", 0 },
    { L"共享文件夹", L"Shared Folders", L"GongXiangWenJianJia", L"fsmgmt.msc 网络会话 WangLuoHuiHua Network sessions", L"fsmgmt.msc", L"", L"filemgmt.dll", 1 },
    { L"任务计划程序", L"Task Scheduler", L"RenWuJiHuaChengXu", L"taskschd.msc schedtasks 计划任务 JiHuaRenWu Scheduled tasks", L"taskschd.msc", L"", L"miguiresource.dll", 0 },
    { L"TPM 管理", L"TPM Management", L"TpmGuanLi", L"tpm.msc 受信任的平台模块", L"tpm.msc", L"", L"tpmcompc.dll", 0 },
    { L"高级安全 Windows Defender 防火墙", L"Windows Defender Firewall with Advanced Security", L"GaoJiAnQuanWindowsDefenderFangHuoQiang", L"WF.msc 防火墙规则 入站规则 出站规则", L"wf.msc", L"", L"authfwgp.dll", 0 },
    { L"WMI 控件", L"WMI Control", L"WmiKongJian", L"WmiMgmt.msc", L"wmimgmt.msc", L"", L"mmc.exe", 0 },

    // =========================================================================
    // 12. 控制面板细粒度任务与子页面 (Granular Control Panel Tasks & Pages)
    // =========================================================================
    { L"调节学习能力", L"Accommodate learning abilities", L"DiaoJieXueXiNengLi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageQuestionsCognitive", L"accessibilitycpl.dll", -1 },
    { L"适应弱视", L"Make the computer easier to see", L"ShiYingRuoShi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageEasierToSee", L"accessibilitycpl.dll", -1 },
    { L"更改键盘的工作方式", L"Make the keyboard easier to use", L"GengGaiJianPanDeGongZuoFangShi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageKeyboardEasierToUse", L"accessibilitycpl.dll", -1 },
    { L"更改鼠标的工作方式", L"Make the mouse easier to use", L"GengGaiShuBiaoDeGongZuoFangShi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageEasierToClick", L"accessibilitycpl.dll", -1 },
    { L"使用屏幕阅读器", L"Use the computer without a display", L"ShiYongPingMuYueDuQi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageNoVisuals", L"accessibilitycpl.dll", -1 },
    { L"控制计算机而不使用鼠标或键盘", L"Use the computer without a mouse or keyboard", L"KongZhiJiSuanJiErBuShiYongShuBiaoHuoJianPan", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageNoMouseOrKeyboard", L"accessibilitycpl.dll", -1 },
    { L"当按键时听到声音", L"Hear a tone when you press keys", L"DangAnJianShiTingDaoShengYin", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageFilterKeysSettings", L"accessibilitycpl.dll", -1 },
    { L"允许 Windows 建议“轻松使用”设置", L"Let Windows suggest Ease of Access settings", L"YunXuWindowsJianYiQingSongShiYongSheZhi", L"", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageQuestionsEyesight", L"accessibilitycpl.dll", -1 },
    { L"使用视觉提示代替声音", L"Use text or visual alternatives for sounds", L"ShiYongShiJueTiShiDaiTiShengYin", L"字幕 视觉提示", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageEasierWithSounds", L"accessibilitycpl.dll", -1 },
    { L"启用或关闭高对比度", L"Turn High Contrast on or off", L"QiYongHuoGuanBiGaoDuiBiDu", L"desk.cpl 高对比度 GaoDuiBiDu High contrast", L"control.exe", L"/name Microsoft.EaseOfAccessCenter /page pageEasierToSee", L"accessibilitycpl.dll", -1 },
    { L"对你的驱动器进行碎片整理和优化", L"Defragment and optimize your drives", L"DuiNiDeQuDongQiJinXingSuiPianZhengLiHeYouHua", L"dfrgui 优化驱动器", L"dfrgui.exe", L"", L"imageres.dll", -114 },
    { L"诊断计算机的内存问题", L"Diagnose your computer's memory problems", L"ZhenDuanJiSuanJiDeNeiCunWenTi", L"mdsched Windows内存诊断", L"mdsched.exe", L"", L"imageres.dll", -114 },
    { L"设置 iSCSI 发起程序", L"Set up iSCSI initiator", L"SheZhiIscsiFaQiChengXu", L"iscsicpl", L"iscsicpl.exe", L"", L"imageres.dll", -114 },
    { L"更改设备安装设置", L"Change device installation settings", L"GengGaiSheBeiAnZhuangSheZhi", L"newdev", L"rundll32.exe", L"newdev.dll,DeviceInternetSettingUi 5", L"DeviceCenter.dll", -1 },
    { L"更改显示器、扫描仪和打印机的高级颜色管理设置", L"Change advanced color management settings for displays, scanners, and printers", L"GengGaiXianShiQiSaoMiaoYiHeDaYinJiDeGaoJiYanSeGuanLiSheZhi", L"colorcpl", L"colorcpl.exe", L"", L"colorcpl.exe", -5 },
    { L"添加不同时区的时钟", L"Add clocks for different time zones", L"TianJiaBuTongShiQuDeShiZhong", L"timedate.cpl 附加时钟", L"rundll32.exe", L"shell32.dll,Control_RunDLL timedate.cpl,,1", L"timedate.cpl", -50 },
    { L"自动调整夏令时", L"Automatically adjust clock for Daylight Saving Time", L"ZiDongDiaoZhengXiaLingShi", L"timedate.cpl", L"rundll32.exe", L"shell32.dll,Control_RunDLL timedate.cpl", L"timedate.cpl", -50 },
    { L"更改媒体或设备的默认设置", L"Change default settings for media or devices", L"GengGaiMeiTiHuoSheBeiDeMoRenSheZhi", L"AutoPlay", L"control.exe", L"/name Microsoft.AutoPlay", L"autoplay.dll", -1 },
    { L"更改文件和文件夹的搜索选项", L"Change search options for files and folders", L"GengGaiWenJianHeWenJianJiaDeSouSuoXuanXiang", L"Folder Search Options", L"rundll32.exe", L"shell32.dll,Options_RunDLL 2", L"imageres.dll", -166 },
    { L"显示隐藏的文件和文件夹", L"Show hidden files and folders", L"XianShiYinCangDeWenJianHeWenJianJia", L"文件扩展名", L"rundll32.exe", L"shell32.dll,Options_RunDLL 7", L"imageres.dll", -166 },
    { L"专用字符编辑器", L"Private Character Editor", L"ZhuanYongZiFuBianJiQi", L"eudcedit 造字程序", L"eudcedit.exe", L"", L"fontext.dll", 0 },
    { L"字符映射表", L"Character Map", L"ZiFuYingSheBiao", L"charmap 特殊符号 TeShuFuHao Unicode字符查询", L"charmap.exe", L"", L"charmap.exe", 0 },
    { L"阻止或允许第三方 cookie", L"Block or allow third-party cookies", L"ZuZhiHuoYunXuDiSanFangCookie", L"inetcpl.cpl", L"rundll32.exe", L"shell32.dll,Control_RunDLL inetcpl.cpl,,2", L"inetcpl.cpl", -4487 },
    { L"更改安全设置", L"Change security settings", L"GengGaiAnQuanSheZhi", L"inetcpl.cpl", L"rundll32.exe", L"shell32.dll,Control_RunDLL inetcpl.cpl,,1", L"inetcpl.cpl", -4487 },
    { L"更改临时 Internet 文件设置", L"Change temporary Internet file settings", L"GengGaiLinShiInternetWenJianSheZhi", L"inetcpl.cpl", L"rundll32.exe", L"shell32.dll,Control_RunDLL inetcpl.cpl,,0", L"inetcpl.cpl", -4487 },
    { L"配置代理服务器", L"Configure proxy server", L"PeiZhiDaiLiFuWuQi", L"inetcpl.cpl", L"rundll32.exe", L"shell32.dll,Control_RunDLL inetcpl.cpl,,4", L"inetcpl.cpl", -4487 },
    { L"更改光标闪烁速率", L"Change cursor blink rate", L"GengGaiGuangBiaoShanShuoSuLv", L"main.cpl", L"control.exe", L"/name Microsoft.Keyboard", L"main.cpl", -200 },
    { L"检查键盘状态", L"Check keyboard status", L"JianChaJianPanZhuangTai", L"main.cpl", L"control.exe", L"/name Microsoft.Keyboard /page 1", L"main.cpl", -200 },
    { L"更改鼠标设置", L"Change mouse settings", L"GengGaiShuBiaoSheZhi", L"main.cpl", L"control.exe", L"/name Microsoft.Mouse", L"main.cpl", -100 },
    { L"更改鼠标指针的外观", L"Change how the mouse pointer looks", L"GengGaiShuBiaoZhiZhenDeWaiGuan", L"main.cpl", L"control.exe", L"/name Microsoft.Mouse /page 1", L"main.cpl", -100 },
    { L"更改鼠标指针移动时的外观", L"Change how the mouse pointer looks when it's moving", L"GengGaiShuBiaoZhiZhenYiDongShiDeWaiGuan", L"main.cpl", L"control.exe", L"/name Microsoft.Mouse /page 2", L"main.cpl", -100 },
    { L"更改鼠标滚轮设置", L"Change mouse wheel settings", L"GengGaiShuBiaoGunLunSheZhi", L"main.cpl", L"control.exe", L"/name Microsoft.Mouse /page 3", L"main.cpl", -100 },
    { L"更改电源按钮的功能", L"Change what the power buttons do", L"GengGaiDianYuanAnNiuDeGongNeng", L"powercfg.cpl", L"control.exe", L"/name Microsoft.PowerOptions /page pageGlobalSettings", L"powercpl.dll", -1 },
    { L"更改计算机睡眠时间", L"Change when the computer sleeps", L"GengGaiJiSuanJiShuiMianShiJian", L"powercfg.cpl", L"control.exe", L"/name Microsoft.PowerOptions /page pagePlanSettings", L"powercpl.dll", -1 },
    { L"更改 Windows 的搜索方式", L"Change how Windows searches", L"GengGaiWindowsDeSouSuoFangShi", L"srchadmin.dll", L"control.exe", L"/name Microsoft.IndexingOptions /page 2", L"srchadmin.dll", -201 },
    { L"查看可靠性历史记录", L"View reliability history", L"ChaKanKeKaoXingLiShiJiLu", L"perfmon /rel 问题报告", L"control.exe", L"/name Microsoft.ActionCenter /page pageReliabilityView", L"ActionCenterCPL.dll", -1 },
    { L"更改声卡设置", L"Change sound card settings", L"GengGaiShengKaSheZhi", L"mmsys.cpl", L"control.exe", L"/name Microsoft.Sound", L"mmsys.cpl", -100 },
    { L"更改系统声音", L"Change system sounds", L"GengGaiXiTongShengYin", L"mmsys.cpl", L"control.exe", L"/name Microsoft.Sound /page 2", L"mmsys.cpl", -100 },
    { L"调整 Windows 的外观和性能", L"Adjust the appearance and performance of Windows", L"DiaoZhengWindowsDeWaiGuanHeXingNeng", L"systempropertiesperformance 性能选项 XingNengXuanXiang 视觉效果 虚拟内存", L"SystemPropertiesPerformance.exe", L"", L"imageres.dll", -149 },
    { L"允许远程访问你的计算机", L"Allow remote access to your computer", L"YunXuYuanChengFangWenNiDeJiSuanJi", L"systempropertiesremote", L"SystemPropertiesRemote.exe", L"", L"imageres.dll", -149 },
    { L"邀请某人连接到你的电脑为你提供帮助，或者帮助其他人", L"Invite someone to connect to your PC and help you, or offer to help someone else", L"YaoQingMouRenLianJieDaoNiDeDianNaoWeiNiTiGongBangZhuHuoZheBangZhuQiTaRen", L"msra Windows远程协助", L"msra.exe", L"", L"imageres.dll", -149 },
    { L"更改计算机名或域", L"Change computer name or domain", L"GengGaiJiSuanJiMingHuoYu", L"systempropertiescomputername 更改工作组名称 GengGaiGongZuoZuMingCheng 计算机名与域 工作区 Workplace 域和工作组 Domain Workgroup", L"SystemPropertiesComputerName.exe", L"", L"imageres.dll", -149 },
    { L"配置高级用户配置文件属性", L"Configure advanced user profile properties", L"PeiZhiGaoJiYongHuPeiZhiWenJianShuXing", L"sysdm.cpl", L"rundll32.exe", L"sysdm.cpl,EditUserProfiles", L"imageres.dll", -149 },
    { L"创建还原点", L"Create a restore point", L"ChuangJianHaiYuanDian", L"systempropertiesprotection 系统保护", L"SystemPropertiesProtection.exe", L"", L"imageres.dll", -149 },
    { L"创建一个恢复驱动器", L"Create a recovery drive", L"ChuangJianYiGeHuiFuQuDongQi", L"RecoveryDrive", L"RecoveryDrive.exe", L"", L"imageres.dll", -149 },
    { L"任务管理器", L"Task Manager", L"RenWuGuanLiQi", L"taskmgr 进程管理", L"taskmgr.exe", L"", L"taskmgr.exe", 0 },
    { L"系统配置 (msconfig)", L"System Configuration", L"XiTongPeiZhiMsconfig", L"msconfig 引导选项 YinDaoXuanXiang 安全模式启动 Boot", L"msconfig.exe", L"", L"msconfig.exe", 0 },
    { L"系统信息 (msinfo32)", L"System Information", L"XiTongXinXiMsinfo32", L"msinfo32 关于 GuanYu About 硬件配置 主板 BIOS 处理器 RAM 内存型号", L"msinfo32.exe", L"", L"msinfo32.exe", 0 },
    { L"资源监视器", L"Resource Monitor", L"ZiYuanJianShiQi", L"resmon 网络流量监控 磁盘读写 端口占用句柄查询", L"resmon.exe", L"", L"perfmon.exe", 0 },
    { L"导航属性", L"Navigation properties", L"DaoHangShuXing", L"", L"rundll32.exe", L"shell32.dll,Options_RunDLL 0", L"imageres.dll", -80 },
    { L"删除用户账户", L"Remove user accounts", L"ShanChuYongHuZhangHu", L"", L"control.exe", L"/name Microsoft.UserAccounts /page pageAdminTasks", L"usercpl.dll", -1 },
    { L"创建密码重置盘", L"Create a password reset disk", L"ChuangJianMiMaZhongZhiPan", L"keymgr", L"rundll32.exe", L"keymgr.dll,PRShowSaveWizardExW", L"usercpl.dll", -1 },
    { L"管理文件加密证书", L"Manage file encryption certificates", L"GuanLiWenJianJiaMiZhengShu", L"rekeywiz EFS", L"rekeywiz.exe", L"", L"usercpl.dll", -1 },
    { L"管理网络密码", L"Manage network passwords", L"GuanLiWangLuoMiMa", L"CredmanVault", L"control.exe", L"/name Microsoft.CredentialManager /page ?SelectedVault=CredmanVault", L"Vault.dll", -1 },
    { L"允许应用通过 Windows 防火墙", L"Allow an app through Windows Firewall", L"YunXuYingYongTongGuoWindowsFangHuoQiang", L"firewall.cpl", L"control.exe", L"/name Microsoft.WindowsFirewall /page PageConfigureApps", L"FirewallControlPanel.dll", -1 },
    { L"共享文件夹创建向导", L"Create a Shared Folder Wizard", L"GongXiangWenJianJiaChuangJianXiangDao", L"shrpubw 快速创建局域网共享目录", L"shrpubw.exe", L"", L"shrpubw.exe", 0 },
    { L"驱动程序验证程序管理器", L"Driver Verifier Manager", L"QuDongChengXuYanZhengChengXuGuanLiQi", L"verifier 蓝屏驱动排查 BSOD", L"verifier.exe", L"", L"verifiergui.exe", 0 },
    { L"设置连接或网络", L"Set up a connection or network", L"SheZhiLianJieHuoWangLuo", L"", L"xwizard.exe", L"RunWizard {7071ECE0-663B-4bc1-A1FA-B97F3B917C55}", L"netcenter.dll", -1 },
    { L"设置拨号连接", L"Set up a dial-up connection", L"SheZhiBoHaoLianJie", L"", L"xwizard.exe", L"RunWizard {7071EC71-663B-4bc1-A1FA-B97F3B917C55}", L"netcenter.dll", -1 },
    { L"设置虚拟专用网络(VPN)连接", L"Set up a virtual private network (VPN) connection", L"SheZhiXuNiZhuanYongWangLuoVpnLianJie", L"", L"xwizard.exe", L"RunWizard {7071EC75-663B-4bc1-A1FA-B97F3B917C55}", L"netcenter.dll", -1 },
    { L"设置宽带连接", L"Set up a broadband connection", L"SheZhiKuanDaiLianJie", L"PPPoE", L"xwizard.exe", L"RunWizard {C03E8585-781E-49a1-8190-CE902D0B2CE7}", L"netcenter.dll", -1 },
    { L"访问 RemoteApp 和桌面", L"Access RemoteApp and desktops", L"FangWenRemoteappHeZhuoMian", L"", L"xwizard.exe", L"RunWizard {7940ACF8-60BA-4213-A7C3-F3B400EE266D}", L"tsworkspace.dll", 0 },
    { L"通过文件历史记录保存你的文件备份副本", L"Save backup copies of your files with File History", L"TongGuoWenJianLiShiJiLuBaoCunNiDeWenJianBeiFenFuBen", L"FileHistory", L"control.exe", L"/name Microsoft.FileHistory", L"FileHistory.exe", 0 },
    { L"通过文件历史记录还原你的文件", L"Restore your files with File History", L"TongGuoWenJianLiShiJiLuHaiYuanNiDeWenJian", L"FileHistory", L"FileHistory.exe", L"", L"FileHistory.exe", 0 },

    // =========================================================================
    // 13. Shell 文件夹与核心诊断工具 (Shell Folders & Core Diagnostics)
    // =========================================================================
    { L"此电脑", L"This PC", L"CiDianNao", L"explorer 我的电脑 WoDeDianNao 计算机 JiSuanJi MyComputer 文件资源管理器 WenJianZiYuanGuanLiQi", L"explorer.exe", L"shell:MyComputerFolder", L"imageres.dll", -109 },
    { L"回收站", L"Recycle Bin", L"HuiShouZhan", L"垃圾桶 LaJiTong Trash", L"explorer.exe", L"shell:RecycleBinFolder", L"imageres.dll", -55 },
    { L"网上邻居", L"Network Places", L"WangShangLinJu", L"网络邻居 WangLuoLinJu 局域网 JuYuWang LAN SMB", L"explorer.exe", L"shell:NetworkPlacesFolder", L"imageres.dll", -25 },
    { L"用户文件夹", L"User Folder", L"YongHuWenJianJia", L"个人文件夹 GeRenWenJianJia 主目录 ZhuMuLu UserProfile Home", L"explorer.exe", L"shell:UsersFilesFolder", L"imageres.dll", -123 },
    { L"桌面文件夹", L"Desktop", L"ZhuoMianWenJianJia", L"Desktop 桌面目录 ZhuoMianMuLu", L"explorer.exe", L"shell:Desktop", L"imageres.dll", -183 },
    { L"下载文件夹", L"Downloads", L"XiaZaiWenJianJia", L"Downloads 下载目录 XiaZaiMuLu", L"explorer.exe", L"shell:Downloads", L"imageres.dll", -184 },
    { L"我的文档", L"Documents", L"WoDeWenDang", L"Documents 文档文件夹 WenDangWenJianJia", L"explorer.exe", L"shell:Personal", L"imageres.dll", -112 },
    { L"我的图片", L"Pictures", L"WoDeTuPian", L"Pictures 图片文件夹 TuPianWenJianJia 相册 XiangCe", L"explorer.exe", L"shell:My Pictures", L"imageres.dll", -113 },
    { L"我的音乐", L"Music", L"WoDeYinLe", L"Music 音乐文件夹 YinLeWenJianJia", L"explorer.exe", L"shell:My Music", L"imageres.dll", -108 },
    { L"我的视频", L"Videos", L"WoDeShiPin", L"Videos 视频文件夹 ShiPinWenJianJia", L"explorer.exe", L"shell:My Video", L"imageres.dll", -189 },
    { L"启动文件夹", L"Startup Folder", L"QiDongWenJianJia", L"开机自启 KaiJiZiQi 自启动目录 ZiQiDongMuLu shell:startup", L"explorer.exe", L"shell:Startup", L"imageres.dll", -162 },
    { L"应用程序目录", L"Applications", L"YingYongChengXuMuLu", L"appsfolder 所有应用 SuoYouYingYong 开始菜单程序目录", L"explorer.exe", L"shell:Common Programs", L"imageres.dll", -162 },
    { L"注册表编辑器", L"Registry Editor", L"ZhuCeBiaoBianJiQi", L"regedit 修改注册表 Reg", L"regedit.exe", L"", L"regedit.exe", 0 },
    { L"DirectX 诊断工具", L"DirectX Diagnostic Tool", L"DirectxZhenDuanGongJu", L"dxdiag 显卡信息 XianKaXinXi 声卡信息 GPU显存", L"dxdiag.exe", L"", L"dxdiag.exe", 0 },
    { L"Windows 版本信息", L"About Windows", L"WindowsBanBenXinXi", L"winver 关于 GuanYu About 系统版本 XiTongBanBen OS内部版本号 处理器 RAM", L"winver.exe", L"", L"imageres.dll", -81 },
};
