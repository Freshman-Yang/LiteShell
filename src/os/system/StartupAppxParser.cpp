#include "os/pch.h"
#include "os/system/StartupInternal.h"

#include <appmodel.h>
#include <xmllite.h>

namespace liteshell::os::startup_detail {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::optional<std::filesystem::path> QuerySinglePackageInstallDir(
    const wchar_t* package_full_name) {
    if (package_full_name == nullptr || package_full_name[0] == L'\0') {
        return std::nullopt;
    }

    auto query_with_fn = [&](auto api_fn) -> std::optional<std::filesystem::path> {
        UINT32 path_cch = 0;
        LONG rc = api_fn(package_full_name, &path_cch, nullptr);
        if (rc != ERROR_INSUFFICIENT_BUFFER || path_cch == 0 || path_cch > 32768u) {
            return std::nullopt;
        }

        std::vector<wchar_t> buf(path_cch + 1u, L'\0');
        UINT32 actual_cch = static_cast<UINT32>(buf.size());
        rc = api_fn(package_full_name, &actual_cch, buf.data());
        if (rc != ERROR_SUCCESS) {
            return std::nullopt;
        }

        const size_t len = ::wcsnlen(buf.data(), buf.size());
        if (len == 0) {
            return std::nullopt;
        }
        return std::filesystem::path(std::wstring_view(buf.data(), len));
    };

    if (auto effective_dir = query_with_fn(&::GetPackagePathByFullName);
        effective_dir.has_value()) {
        return effective_dir;
    }
    return query_with_fn(&::GetStagedPackagePathByFullName);
}

[[nodiscard]] std::optional<AppxStartupTaskSpec> ParseAppxManifestFromStream(
    IStream* stream,
    std::wstring_view package_family_name,
    std::wstring_view target_task_id) {
    if (stream == nullptr) {
        return std::nullopt;
    }

    ComPtr<IXmlReader> reader;
    if (FAILED(::CreateXmlReader(
            __uuidof(IXmlReader),
            reinterpret_cast<void**>(reader.GetAddressOf()),
            nullptr)) ||
        !reader) {
        return std::nullopt;
    }

    (void)reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
    if (FAILED(reader->SetInput(stream))) {
        return std::nullopt;
    }

    struct AliasCandidate {
        std::wstring alias;
        std::wstring ext_executable;
    };

    bool in_application = false;
    int app_depth = -1;
    std::wstring cur_app_id;
    std::wstring cur_app_exe;
    std::vector<AliasCandidate> cur_aliases;
    std::optional<AppxStartupTaskSpec> pending_match_in_app;

    bool in_extension = false;
    int ext_depth = -1;
    std::wstring cur_ext_category;
    std::wstring cur_ext_exe;
    std::wstring cur_ext_params;

    auto reset_extension_state = [&]() noexcept {
        in_extension = false;
        ext_depth = -1;
        cur_ext_category.clear();
        cur_ext_exe.clear();
        cur_ext_params.clear();
    };

    auto reset_application_state = [&]() noexcept {
        reset_extension_state();
        in_application = false;
        app_depth = -1;
        cur_app_id.clear();
        cur_app_exe.clear();
        cur_aliases.clear();
        pending_match_in_app.reset();
    };

    auto finalize_application = [&]() -> std::optional<AppxStartupTaskSpec> {
        if (!pending_match_in_app.has_value()) {
            return std::nullopt;
        }
        AppxStartupTaskSpec spec = std::move(*pending_match_in_app);
        pending_match_in_app.reset();

        const std::wstring effective_task_exe =
            !spec.task_executable.empty() ? spec.task_executable : spec.application_executable;
        const std::wstring norm_task_exe =
            NormalizePathWithoutTrailingSlash(effective_task_exe);

        if (!norm_task_exe.empty()) {
            for (const auto& cand : cur_aliases) {
                if (cand.alias.empty()) {
                    continue;
                }
                const std::wstring norm_alias_exe =
                    NormalizePathWithoutTrailingSlash(cand.ext_executable);
                if (!norm_alias_exe.empty() &&
                    EqualsIgnoreCaseWide(norm_alias_exe, norm_task_exe)) {
                    spec.matched_execution_alias = cand.alias;
                    break;
                }
            }
        }
        return spec;
    };

    int depth = 0;
    XmlNodeType node_type = XmlNodeType_None;
    HRESULT read_hr = S_OK;

    while ((read_hr = reader->Read(&node_type)) == S_OK) {
        if (node_type == XmlNodeType_Element) {
            // Query IsEmptyElement BEFORE moving to attributes.
            const BOOL is_empty_element = reader->IsEmptyElement();

            LPCWSTR raw_local_name = nullptr;
            UINT local_len = 0;
            if (FAILED(reader->GetLocalName(&raw_local_name, &local_len)) ||
                raw_local_name == nullptr) {
                if (!is_empty_element) {
                    ++depth;
                }
                continue;
            }
            const std::wstring elem_name(raw_local_name, local_len);
            const int this_elem_depth = depth + 1;

            if (!in_application && EqualsIgnoreCaseWide(elem_name, L"Application")) {
                reset_application_state();
                in_application = true;
                app_depth = this_elem_depth;

                for (HRESULT ahr = reader->MoveToFirstAttribute(); ahr == S_OK;
                     ahr = reader->MoveToNextAttribute()) {
                    LPCWSTR attr_local = nullptr;
                    LPCWSTR attr_val = nullptr;
                    if (SUCCEEDED(reader->GetLocalName(&attr_local, nullptr)) &&
                        SUCCEEDED(reader->GetValue(&attr_val, nullptr)) &&
                        attr_local != nullptr && attr_val != nullptr) {
                        if (EqualsIgnoreCaseWide(attr_local, L"Id")) {
                            cur_app_id = TrimWideWhitespace(attr_val);
                        } else if (EqualsIgnoreCaseWide(attr_local, L"Executable")) {
                            cur_app_exe = TrimWideWhitespace(attr_val);
                        }
                    }
                }
            } else if (in_application && !in_extension &&
                       EqualsIgnoreCaseWide(elem_name, L"Extension")) {
                reset_extension_state();
                in_extension = true;
                ext_depth = this_elem_depth;

                for (HRESULT ahr = reader->MoveToFirstAttribute(); ahr == S_OK;
                     ahr = reader->MoveToNextAttribute()) {
                    LPCWSTR attr_local = nullptr;
                    LPCWSTR attr_val = nullptr;
                    if (SUCCEEDED(reader->GetLocalName(&attr_local, nullptr)) &&
                        SUCCEEDED(reader->GetValue(&attr_val, nullptr)) &&
                        attr_local != nullptr && attr_val != nullptr) {
                        if (EqualsIgnoreCaseWide(attr_local, L"Category")) {
                            cur_ext_category = TrimWideWhitespace(attr_val);
                        } else if (EqualsIgnoreCaseWide(attr_local, L"Executable")) {
                            cur_ext_exe = TrimWideWhitespace(attr_val);
                        } else if (EqualsIgnoreCaseWide(attr_local, L"Parameters")) {
                            // Matches both uap10:Parameters="..." and Parameters="..." via GetLocalName
                            cur_ext_params = attr_val;
                        }
                    }
                }
            } else if (in_application && in_extension &&
                       EqualsIgnoreCaseWide(cur_ext_category, L"windows.startupTask") &&
                       EqualsIgnoreCaseWide(elem_name, L"StartupTask")) {
                std::wstring task_id_val;
                std::wstring task_level_params;
                for (HRESULT ahr = reader->MoveToFirstAttribute(); ahr == S_OK;
                     ahr = reader->MoveToNextAttribute()) {
                    LPCWSTR attr_local = nullptr;
                    LPCWSTR attr_val = nullptr;
                    if (SUCCEEDED(reader->GetLocalName(&attr_local, nullptr)) &&
                        SUCCEEDED(reader->GetValue(&attr_val, nullptr)) &&
                        attr_local != nullptr && attr_val != nullptr) {
                        if (EqualsIgnoreCaseWide(attr_local, L"TaskId")) {
                            task_id_val = TrimWideWhitespace(attr_val);
                        } else if (EqualsIgnoreCaseWide(attr_local, L"Parameters")) {
                            task_level_params = attr_val;
                        }
                    }
                }

                if (!task_id_val.empty() &&
                    EqualsIgnoreCaseWide(task_id_val, target_task_id) &&
                    !cur_app_id.empty() &&
                    !pending_match_in_app.has_value()) {
                    AppxStartupTaskSpec spec{};
                    spec.application_id = cur_app_id;
                    spec.application_executable = cur_app_exe;
                    spec.task_id = task_id_val;
                    spec.task_executable = cur_ext_exe;
                    spec.parameters =
                        !cur_ext_params.empty() ? cur_ext_params : task_level_params;
                    spec.aumid = std::wstring(package_family_name) + L"!" + cur_app_id;

                    const std::wstring norm_app_exe =
                        NormalizePathWithoutTrailingSlash(cur_app_exe);
                    const std::wstring norm_task_exe =
                        NormalizePathWithoutTrailingSlash(cur_ext_exe);
                    spec.has_custom_executable =
                        !norm_task_exe.empty() &&
                        !EqualsIgnoreCaseWide(norm_task_exe, norm_app_exe);

                    pending_match_in_app = std::move(spec);
                }
            } else if (in_application && in_extension &&
                       EqualsIgnoreCaseWide(cur_ext_category, L"windows.appExecutionAlias") &&
                       EqualsIgnoreCaseWide(elem_name, L"ExecutionAlias")) {
                std::wstring alias_val;
                for (HRESULT ahr = reader->MoveToFirstAttribute(); ahr == S_OK;
                     ahr = reader->MoveToNextAttribute()) {
                    LPCWSTR attr_local = nullptr;
                    LPCWSTR attr_val = nullptr;
                    if (SUCCEEDED(reader->GetLocalName(&attr_local, nullptr)) &&
                        SUCCEEDED(reader->GetValue(&attr_val, nullptr)) &&
                        attr_local != nullptr && attr_val != nullptr) {
                        if (EqualsIgnoreCaseWide(attr_local, L"Alias")) {
                            alias_val = TrimWideWhitespace(attr_val);
                        }
                    }
                }
                if (!alias_val.empty()) {
                    cur_aliases.push_back(AliasCandidate{
                        std::move(alias_val),
                        !cur_ext_exe.empty() ? cur_ext_exe : cur_app_exe,
                    });
                }
            }

            if (is_empty_element) {
                if (in_extension && this_elem_depth == ext_depth) {
                    reset_extension_state();
                }
                if (in_application && this_elem_depth == app_depth) {
                    auto found = finalize_application();
                    reset_application_state();
                    if (found.has_value()) {
                        return found;
                    }
                }
            } else {
                depth = this_elem_depth;
            }
        } else if (node_type == XmlNodeType_EndElement) {
            if (in_extension && depth == ext_depth) {
                reset_extension_state();
            }
            if (in_application && depth == app_depth) {
                auto found = finalize_application();
                reset_application_state();
                if (found.has_value()) {
                    return found;
                }
            }
            if (depth > 0) {
                --depth;
            }
        }
    }

    if (FAILED(read_hr)) {
        return std::nullopt;
    }
    return finalize_application();
}

} // namespace

std::vector<std::filesystem::path> QueryPackageInstallDirectories(
    std::wstring_view package_family_name) {
    std::vector<std::filesystem::path> dirs;
    const std::wstring_view trimmed_pfn = TrimWideWhitespace(package_family_name);
    if (trimmed_pfn.empty()) {
        return dirs;
    }

    const std::wstring pfn_str(trimmed_pfn);
    constexpr UINT32 kFilters = PACKAGE_FILTER_HEAD | PACKAGE_FILTER_DIRECT;

    UINT32 count = 0;
    UINT32 buffer_cch = 0;
    LONG rc = ::FindPackagesByPackageFamily(
        pfn_str.c_str(), kFilters, &count, nullptr, &buffer_cch, nullptr, nullptr);
    if (rc == ERROR_SUCCESS || count == 0 || buffer_cch == 0) {
        return dirs;
    }
    if (rc != ERROR_INSUFFICIENT_BUFFER) {
        return dirs;
    }

    std::vector<PWSTR> full_names;
    std::vector<wchar_t> name_buffer;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (count > 256u || buffer_cch > 65536u) {
            return dirs;
        }
        full_names.assign(count, nullptr);
        name_buffer.assign(buffer_cch, L'\0');
        rc = ::FindPackagesByPackageFamily(
            pfn_str.c_str(),
            kFilters,
            &count,
            full_names.data(),
            &buffer_cch,
            name_buffer.data(),
            nullptr);
        if (rc != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
    }

    if (rc != ERROR_SUCCESS || count == 0) {
        return dirs;
    }

    dirs.reserve(count);
    for (UINT32 i = 0; i < count; ++i) {
        if (auto pkg_dir = QuerySinglePackageInstallDir(full_names[i]); pkg_dir.has_value()) {
            dirs.push_back(std::move(*pkg_dir));
        }
    }
    return dirs;
}

std::optional<AppxStartupTaskSpec> ParseAppxStartupTaskFromManifestFile(
    const std::filesystem::path& manifest_path,
    std::wstring_view package_family_name,
    std::wstring_view target_task_id) {
    const std::wstring_view trimmed_pfn = TrimWideWhitespace(package_family_name);
    const std::wstring_view trimmed_task = TrimWideWhitespace(target_task_id);
    if (manifest_path.empty() || trimmed_pfn.empty() || trimmed_task.empty()) {
        return std::nullopt;
    }

    ComPtr<IStream> file_stream;
    if (FAILED(::SHCreateStreamOnFileEx(
            manifest_path.c_str(),
            STGM_READ | STGM_SHARE_DENY_NONE,
            FILE_ATTRIBUTE_NORMAL,
            FALSE,
            nullptr,
            file_stream.GetAddressOf())) ||
        !file_stream) {
        return std::nullopt;
    }

    return ParseAppxManifestFromStream(file_stream.Get(), trimmed_pfn, trimmed_task);
}

} // namespace liteshell::os::startup_detail
