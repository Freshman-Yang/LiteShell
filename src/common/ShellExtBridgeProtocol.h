#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace liteshell::ext_bridge {

inline constexpr uint32_t kProtocolMagic = 0x4C534542u; // "LSEB"
inline constexpr uint16_t kProtocolVersion = 1u;

inline constexpr uint16_t kOpQueryBatch = 1u;
inline constexpr uint16_t kOpInvokeAction = 2u;
inline constexpr uint16_t kOpQuerySubmenu = 3u;

inline constexpr uint32_t kMaxFrameBytes = 2u * 1024u * 1024u;
inline constexpr uint32_t kMaxPaths = 256u;
inline constexpr uint32_t kMaxVerbsPerBatch = 64u;
inline constexpr uint32_t kMaxNodesPerLevel = 64u;
inline constexpr uint32_t kMaxTreeDepth = 4u;

inline constexpr uint8_t kNodeFlagSeparator = 1u << 0;
inline constexpr uint8_t kNodeFlagEnabled = 1u << 1;
inline constexpr uint8_t kNodeFlagHasAction = 1u << 2;
inline constexpr uint8_t kNodeFlagLazySubmenu = 1u << 3;

struct QueryVerbRequest {
    std::wstring clsid_upper;
    uint32_t caller_tag{0};
};

struct QueryBatchRequest {
    uint32_t timeout_ms{1500};
    std::vector<std::wstring> paths;
    std::vector<QueryVerbRequest> verbs;
};

struct BridgeMenuNode {
    uint32_t caller_tag{0};
    uint8_t flags{0};
    uint32_t action_id{0};
    std::wstring label;
    std::wstring icon_spec;
    std::vector<BridgeMenuNode> children;
};

struct QueryBatchResponse {
    uint64_t session_id{0};
    std::vector<BridgeMenuNode> nodes;
};

struct InvokeActionRequest {
    uint64_t session_id{0};
    uint32_t action_id{0};
};

struct InvokeActionResponse {
    int32_t hr{static_cast<int32_t>(0x80004005L)}; // E_FAIL
};

struct QuerySubmenuRequest {
    uint64_t session_id{0};
    uint32_t submenu_id{0};
    uint32_t timeout_ms{1500};
};

struct QuerySubmenuResponse {
    std::vector<BridgeMenuNode> nodes;
};

class WireWriter {
public:
    void WriteU8(uint8_t v) { buf_.push_back(v); }

    void WriteU16(uint16_t v) { AppendRaw(&v, sizeof(v)); }

    void WriteU32(uint32_t v) { AppendRaw(&v, sizeof(v)); }

    void WriteI32(int32_t v) { AppendRaw(&v, sizeof(v)); }

    void WriteU64(uint64_t v) { AppendRaw(&v, sizeof(v)); }

    void WriteWString(const std::wstring& s) {
        const uint32_t chars = static_cast<uint32_t>(s.size());
        WriteU32(chars);
        if (chars > 0) {
            AppendRaw(s.data(), static_cast<size_t>(chars) * sizeof(wchar_t));
        }
    }

    [[nodiscard]] const std::vector<uint8_t>& Data() const noexcept { return buf_; }

private:
    void AppendRaw(const void* data, size_t bytes) {
        const size_t old_size = buf_.size();
        buf_.resize(old_size + bytes);
        std::memcpy(buf_.data() + old_size, data, bytes);
    }

    std::vector<uint8_t> buf_;
};

class WireReader {
public:
    WireReader(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    [[nodiscard]] bool ReadU8(uint8_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadU16(uint16_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadU32(uint32_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadI32(int32_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadU64(uint64_t& out) noexcept { return ReadRaw(&out, sizeof(out)); }

    [[nodiscard]] bool ReadWString(std::wstring& out, uint32_t max_chars = 32768u) {
        uint32_t chars = 0;
        if (!ReadU32(chars) || chars > max_chars) {
            return false;
        }
        const size_t bytes = static_cast<size_t>(chars) * sizeof(wchar_t);
        if (bytes > size_ - pos_) {
            return false;
        }
        out.resize(chars);
        if (bytes > 0) {
            std::memcpy(out.data(), data_ + pos_, bytes);
            pos_ += bytes;
        }
        return true;
    }

private:
    [[nodiscard]] bool ReadRaw(void* dst, size_t bytes) noexcept {
        if (bytes > size_ - pos_) {
            return false;
        }
        std::memcpy(dst, data_ + pos_, bytes);
        pos_ += bytes;
        return true;
    }

    const uint8_t* data_{nullptr};
    size_t size_{0};
    size_t pos_{0};
};

inline void WriteNode(WireWriter& w, const BridgeMenuNode& node, uint32_t depth) {
    w.WriteU32(node.caller_tag);
    w.WriteU8(node.flags);
    w.WriteU32(node.action_id);
    w.WriteWString(node.label);
    w.WriteWString(node.icon_spec);
    if (depth >= kMaxTreeDepth) {
        w.WriteU32(0u);
        return;
    }
    const uint32_t child_count =
        static_cast<uint32_t>((node.children.size() > kMaxNodesPerLevel) ? kMaxNodesPerLevel : node.children.size());
    w.WriteU32(child_count);
    for (uint32_t i = 0; i < child_count; ++i) {
        WriteNode(w, node.children[i], depth + 1u);
    }
}

[[nodiscard]] inline bool ReadNode(WireReader& r, BridgeMenuNode& out, uint32_t depth) {
    if (depth > kMaxTreeDepth) {
        return false;
    }
    if (!r.ReadU32(out.caller_tag) || !r.ReadU8(out.flags) || !r.ReadU32(out.action_id) ||
        !r.ReadWString(out.label, 1024u) || !r.ReadWString(out.icon_spec, 4096u)) {
        return false;
    }
    uint32_t child_count = 0;
    if (!r.ReadU32(child_count) || child_count > kMaxNodesPerLevel) {
        return false;
    }
    out.children.resize(child_count);
    for (uint32_t i = 0; i < child_count; ++i) {
        if (!ReadNode(r, out.children[i], depth + 1u)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::vector<uint8_t> EncodeQueryBatchRequest(const QueryBatchRequest& req) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpQueryBatch);
    w.WriteU32(req.timeout_ms);
    const uint32_t p_count =
        static_cast<uint32_t>((req.paths.size() > kMaxPaths) ? kMaxPaths : req.paths.size());
    w.WriteU32(p_count);
    for (uint32_t i = 0; i < p_count; ++i) {
        w.WriteWString(req.paths[i]);
    }
    const uint32_t v_count =
        static_cast<uint32_t>((req.verbs.size() > kMaxVerbsPerBatch) ? kMaxVerbsPerBatch : req.verbs.size());
    w.WriteU32(v_count);
    for (uint32_t i = 0; i < v_count; ++i) {
        w.WriteWString(req.verbs[i].clsid_upper);
        w.WriteU32(req.verbs[i].caller_tag);
    }
    return w.Data();
}

[[nodiscard]] inline bool DecodeQueryBatchRequest(WireReader& r, QueryBatchRequest& out) {
    uint32_t p_count = 0;
    if (!r.ReadU32(out.timeout_ms) || !r.ReadU32(p_count) || p_count > kMaxPaths) {
        return false;
    }
    out.paths.resize(p_count);
    for (uint32_t i = 0; i < p_count; ++i) {
        if (!r.ReadWString(out.paths[i], 32768u)) {
            return false;
        }
    }
    uint32_t v_count = 0;
    if (!r.ReadU32(v_count) || v_count > kMaxVerbsPerBatch) {
        return false;
    }
    out.verbs.resize(v_count);
    for (uint32_t i = 0; i < v_count; ++i) {
        if (!r.ReadWString(out.verbs[i].clsid_upper, 128u) || !r.ReadU32(out.verbs[i].caller_tag)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::vector<uint8_t> EncodeQueryBatchResponse(const QueryBatchResponse& resp) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpQueryBatch);
    w.WriteU64(resp.session_id);
    const uint32_t n_count =
        static_cast<uint32_t>((resp.nodes.size() > kMaxNodesPerLevel) ? kMaxNodesPerLevel : resp.nodes.size());
    w.WriteU32(n_count);
    for (uint32_t i = 0; i < n_count; ++i) {
        WriteNode(w, resp.nodes[i], 0u);
    }
    return w.Data();
}

[[nodiscard]] inline bool DecodeQueryBatchResponse(
    const uint8_t* data,
    size_t size,
    QueryBatchResponse& out) {
    WireReader r(data, size);
    uint32_t magic = 0;
    uint16_t ver = 0;
    uint16_t op = 0;
    uint32_t n_count = 0;
    if (!r.ReadU32(magic) || !r.ReadU16(ver) || !r.ReadU16(op) || magic != kProtocolMagic ||
        ver != kProtocolVersion || op != kOpQueryBatch) {
        return false;
    }
    if (!r.ReadU64(out.session_id) || !r.ReadU32(n_count) || n_count > kMaxNodesPerLevel) {
        return false;
    }
    out.nodes.resize(n_count);
    for (uint32_t i = 0; i < n_count; ++i) {
        if (!ReadNode(r, out.nodes[i], 0u)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::vector<uint8_t> EncodeInvokeActionRequest(const InvokeActionRequest& req) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpInvokeAction);
    w.WriteU64(req.session_id);
    w.WriteU32(req.action_id);
    return w.Data();
}

[[nodiscard]] inline bool DecodeInvokeActionRequest(WireReader& r, InvokeActionRequest& out) {
    return r.ReadU64(out.session_id) && r.ReadU32(out.action_id);
}

[[nodiscard]] inline std::vector<uint8_t> EncodeInvokeActionResponse(const InvokeActionResponse& resp) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpInvokeAction);
    w.WriteI32(resp.hr);
    return w.Data();
}

[[nodiscard]] inline bool DecodeInvokeActionResponse(
    const uint8_t* data,
    size_t size,
    InvokeActionResponse& out) {
    WireReader r(data, size);
    uint32_t magic = 0;
    uint16_t ver = 0;
    uint16_t op = 0;
    if (!r.ReadU32(magic) || !r.ReadU16(ver) || !r.ReadU16(op) || magic != kProtocolMagic ||
        ver != kProtocolVersion || op != kOpInvokeAction) {
        return false;
    }
    return r.ReadI32(out.hr);
}

[[nodiscard]] inline std::vector<uint8_t> EncodeQuerySubmenuRequest(const QuerySubmenuRequest& req) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpQuerySubmenu);
    w.WriteU64(req.session_id);
    w.WriteU32(req.submenu_id);
    w.WriteU32(req.timeout_ms);
    return w.Data();
}

[[nodiscard]] inline bool DecodeQuerySubmenuRequest(WireReader& r, QuerySubmenuRequest& out) {
    return r.ReadU64(out.session_id) && r.ReadU32(out.submenu_id) && r.ReadU32(out.timeout_ms);
}

[[nodiscard]] inline std::vector<uint8_t> EncodeQuerySubmenuResponse(const QuerySubmenuResponse& resp) {
    WireWriter w;
    w.WriteU32(kProtocolMagic);
    w.WriteU16(kProtocolVersion);
    w.WriteU16(kOpQuerySubmenu);
    const uint32_t n_count =
        static_cast<uint32_t>((resp.nodes.size() > kMaxNodesPerLevel) ? kMaxNodesPerLevel : resp.nodes.size());
    w.WriteU32(n_count);
    for (uint32_t i = 0; i < n_count; ++i) {
        WriteNode(w, resp.nodes[i], 1u);
    }
    return w.Data();
}

[[nodiscard]] inline bool DecodeQuerySubmenuResponse(
    const uint8_t* data,
    size_t size,
    QuerySubmenuResponse& out) {
    WireReader r(data, size);
    uint32_t magic = 0;
    uint16_t ver = 0;
    uint16_t op = 0;
    uint32_t n_count = 0;
    if (!r.ReadU32(magic) || !r.ReadU16(ver) || !r.ReadU16(op) || magic != kProtocolMagic ||
        ver != kProtocolVersion || op != kOpQuerySubmenu) {
        return false;
    }
    if (!r.ReadU32(n_count) || n_count > kMaxNodesPerLevel) {
        return false;
    }
    out.nodes.resize(n_count);
    for (uint32_t i = 0; i < n_count; ++i) {
        if (!ReadNode(r, out.nodes[i], 1u)) {
            return false;
        }
    }
    return true;
}

} // namespace liteshell::ext_bridge
