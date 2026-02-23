#include <Windows.h>
#include <algorithm>
#include <cwctype>
#include <string>

#include <spdlog/spdlog.h>

#include "StereoStuff.hpp"

#include "FTexture.hpp"

namespace {
bool is_shf_executable() {
    static const bool cached = []() {
        wchar_t module_path[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, module_path, MAX_PATH) == 0) {
            return false;
        }

        std::wstring lowered{module_path};
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](wchar_t c) {
            return (wchar_t)towlower(c);
        });

        return lowered.find(L"shf-win64-shipping.exe") != std::wstring::npos;
    }();

    return cached;
}
}

namespace sdk {
bool FTexture::update_rhi_resource_offset_texture2d(FTexture* tex) {
    if (s_rhi_resource_offset) {
        return true;
    }

    if (tex == nullptr) {
        return false;
    }

    const auto vtable = FRHITexture2D::get_vtable();

    if (vtable == nullptr) {
        SPDLOG_ERROR("FRHITexture2D vtable is null, cannot update render resource offset");
        return false;
    }

    // UE5.4 titles can place TextureRHI past the legacy first 0x100 bytes.
    // Probe a wider span so render-resource discovery can converge.
    constexpr uint32_t probe_limit = 0x400;

    for (uint32_t j = 0; j < probe_limit; j += sizeof(void*)) try {
        const auto candidate = *(void***)((uintptr_t)tex + j);

        if (candidate == nullptr) {
            continue;
        }

        const auto candidate_vtable = *candidate;
        if (candidate_vtable == nullptr) {
            continue;
        }

        if (candidate_vtable == vtable) {
            if (is_shf_executable() && j < 0x40) {
                // SHf false positives often appear as tiny offsets into wrapper
                // structs (for example +0x10) and are not real TextureRHI fields.
                continue;
            }

            SPDLOG_INFO("Found FTexture::TextureRHI offset: {:x}", j);
            s_rhi_resource_offset = j;
            return true;
        }
    } catch(...) {

    }

    return false;
}
}
