#pragma once

#include "os/pch.h"
#include "os/services/RadioNetworkService.h"

namespace liteshell::os {

// ============================================================================
// Network Advanced Service (L1 LiteShell.OS)
// Native Explorer-less x64/ARM64 network controls (zero boot footprint):
// - Physical adapter details (Ethernet & WLAN) + IPv4 DHCP/Static & DNS config
// - Windows Built-in VPN (RAS via dynamic rasapi32.dll / rasdlg.dll; zero-cost
//   fast path when no rasphone.pbk exists so RasMan is never woken unnecessarily)
// - Network Maintenance / Reset (DnsFlushResolverCache, Winsock/IP stack reset,
//   and netcfg -d full adapter reset via --net-adv one-shot elevation)
// ============================================================================

struct AdapterNetDetails {
    std::wstring adapter_guid;
    std::wstring alias;
    std::wstring description;
    uint32_t if_index{0};
    uint64_t link_speed_mbps{0};
    WifiNetworkCategory network_category{WifiNetworkCategory::Unknown};
    bool ipv4_dhcp_enabled{true};
    std::wstring ipv4_address;
    std::wstring ipv4_subnet_mask;
    std::wstring ipv4_gateway;
    std::wstring ipv6_address;
    bool dns_dhcp_enabled{true};
    std::wstring dns_primary;
    std::wstring dns_secondary;
    std::wstring dns_display;
    std::wstring mac_address;
    bool valid{false};

    bool operator==(const AdapterNetDetails&) const = default;
};

enum class VpnTunnelType : uint8_t {
    Auto = 0,
    Ikev2 = 1,
    L2tp = 2,
    Sstp = 3,
    Pptp = 4,
};

struct VpnEntry {
    std::wstring name;
    std::wstring phonebook_path; // Empty = current user default rasphone.pbk
    bool is_all_users{false};
    std::wstring server_address;
    VpnTunnelType tunnel_type{VpnTunnelType::Auto};
    bool is_connected{false};
    std::wstring connected_ip;

    bool operator==(const VpnEntry&) const = default;
};

struct VpnCreateRequest {
    std::wstring name;
    std::wstring server_address;
    VpnTunnelType tunnel_type{VpnTunnelType::Auto};
    std::wstring username;
    std::wstring password;
    std::wstring preshared_key; // Used for L2TP/IPsec when non-empty
};

// One-shot elevated helper entry invoked via `LiteShell.Host.exe --net-adv ...`.
[[nodiscard]] int ExecuteElevatedNetAdvCommand(int argc, wchar_t** argv) noexcept;

// --- Validators ---
[[nodiscard]] bool IsValidIpv4Address(std::wstring_view ip) noexcept;
[[nodiscard]] bool IsValidIpv4SubnetMask(std::wstring_view mask) noexcept;

// --- Adapter Details & IP / DNS / Category ---
[[nodiscard]] AdapterNetDetails QueryAdapterNetDetails(std::wstring_view adapter_guid);
[[nodiscard]] bool ApplyAdapterNetworkCategory(
    std::wstring_view adapter_guid,
    WifiNetworkCategory target_category,
    bool& out_uac_cancelled);
[[nodiscard]] bool ApplyAdapterIpConfig(
    uint32_t if_index,
    bool dhcp,
    std::wstring_view ipv4,
    std::wstring_view mask,
    std::wstring_view gateway,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english);
[[nodiscard]] bool ApplyAdapterDnsConfig(
    uint32_t if_index,
    bool dhcp,
    std::wstring_view primary_dns,
    std::wstring_view secondary_dns,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english);

// --- Windows Built-in VPN (RAS) ---
[[nodiscard]] std::wstring FormatVpnTunnelType(VpnTunnelType type, bool is_english);
[[nodiscard]] std::vector<VpnEntry> QueryVpnEntries();
[[nodiscard]] bool ConnectVpnEntry(
    std::wstring_view entry_name,
    std::wstring_view phonebook_path,
    HWND owner_hwnd,
    std::wstring& out_error,
    bool is_english);
[[nodiscard]] bool DisconnectVpnEntry(
    std::wstring_view entry_name,
    std::wstring& out_error,
    bool is_english,
    std::wstring_view phonebook_path = {});
[[nodiscard]] bool CreateVpnEntry(
    const VpnCreateRequest& req,
    std::wstring& out_error,
    bool is_english);
[[nodiscard]] bool DeleteVpnEntry(
    std::wstring_view entry_name,
    std::wstring_view phonebook_path,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english);
[[nodiscard]] bool OpenVpnPropertiesDialog(
    HWND owner_hwnd,
    std::wstring_view entry_name,
    std::wstring_view phonebook_path);

// --- Network Maintenance / Reset ---
[[nodiscard]] bool FlushDnsResolverCache(std::wstring& out_error, bool is_english);
[[nodiscard]] bool ResetNetworkStack(
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english);
[[nodiscard]] bool ResetNetworkFull(
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english);

} // namespace liteshell::os

namespace liteshell {
using os::AdapterNetDetails;
using os::ApplyAdapterDnsConfig;
using os::ApplyAdapterIpConfig;
using os::ApplyAdapterNetworkCategory;
using os::ConnectVpnEntry;
using os::CreateVpnEntry;
using os::DeleteVpnEntry;
using os::DisconnectVpnEntry;
using os::ExecuteElevatedNetAdvCommand;
using os::FlushDnsResolverCache;
using os::FormatVpnTunnelType;
using os::IsValidIpv4Address;
using os::IsValidIpv4SubnetMask;
using os::OpenVpnPropertiesDialog;
using os::QueryAdapterNetDetails;
using os::QueryVpnEntries;
using os::ResetNetworkFull;
using os::ResetNetworkStack;
using os::VpnCreateRequest;
using os::VpnEntry;
using os::VpnTunnelType;
} // namespace liteshell
