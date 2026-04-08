#include <utility/Module.hpp>
#include <utility/Scan.hpp>
#include <spdlog/spdlog.h>

#include "Utility.hpp"
#include "FSceneViewFamily.hpp"

namespace sdk {
bool FSceneViewFamily::update_offsets(FSceneViewFamily* view_family, sdk::FRenderTarget* rt_in_family) try {
    if (rt_in_family == nullptr) {
        if (s_attempted_update) {
            return true;
        }
    } else if (s_attempted_update_with_rt) {
        return true;
    }

    if (view_family == nullptr) {
        return false;
    }

    SPDLOG_INFO("[FSceneViewFamily] Attempting to find offsets for FSceneViewFamily");

    if (IsBadReadPtr(view_family, sizeof(void*))) {
        SPDLOG_ERROR("[FSceneViewFamily] Invalid view family pointer");
        return false;
    }

    s_attempted_update = true;

    // Check if we have a valid vtable first
    const auto vtable = *(uintptr_t**)view_family;
    const auto vtable_ptr_is_valid = vtable != nullptr && !IsBadReadPtr(vtable, sizeof(void*)) && utility::get_module_within(vtable).has_value();
    const auto vtable_first_fn = vtable_ptr_is_valid ? vtable[0] : 0;
    const auto vtable_first_fn_is_valid = vtable_first_fn != 0 && !IsBadReadPtr((void*)vtable_first_fn, sizeof(void*)) && utility::get_module_within((void*)vtable_first_fn).has_value();

    s_has_vtable = vtable_ptr_is_valid && vtable_first_fn_is_valid;
    s_vtable_ptr = s_has_vtable.value_or(false) ? (uintptr_t)vtable : 0;

    SPDLOG_INFO("[FSceneViewFamily] Has vtable? {}", s_has_vtable.value_or(false));

    const auto module = utility::get_module_within((void*)vtable_first_fn).value_or(nullptr);

    auto validate_cached_offsets = [&](uint32_t views_offset, uint32_t render_target_offset, uint32_t scene_interface_offset) {
        if (views_offset >= 0x40 || render_target_offset >= 0x100 || scene_interface_offset >= 0x100 ||
            render_target_offset < views_offset || scene_interface_offset <= render_target_offset)
        {
            return false;
        }

        try {
            auto& potential_views = *(sdk::TArray<FSceneView*>*)((uintptr_t)view_family + views_offset);

            if (potential_views.data == nullptr || potential_views.count == 0 || potential_views.capacity == 0 || IsBadReadPtr(potential_views.data, sizeof(void*))) {
                return false;
            }

            if (potential_views.count > 4 || potential_views.capacity < potential_views.count) {
                return false;
            }

            for (auto view : potential_views) {
                if (view == nullptr || IsBadReadPtr(view, sizeof(void*)) || ((uintptr_t)view & 1) != 0) {
                    return false;
                }
            }

            const auto render_target = *(void**)((uintptr_t)view_family + render_target_offset);

            if (render_target == nullptr || IsBadReadPtr(render_target, sizeof(void*))) {
                return false;
            }

            const auto render_target_vtable = *(uintptr_t**)render_target;

            if (render_target_vtable == nullptr || IsBadReadPtr(render_target_vtable, sizeof(void*)) || !utility::get_module_within(render_target_vtable).has_value()) {
                return false;
            }

            const auto scene_interface = *(void**)((uintptr_t)view_family + scene_interface_offset);

            if (scene_interface == nullptr || IsBadReadPtr(scene_interface, sizeof(void*))) {
                return false;
            }

            const auto scene_interface_vtable = *(uintptr_t**)scene_interface;

            if (scene_interface_vtable == nullptr || IsBadReadPtr(scene_interface_vtable, sizeof(void*)) || !utility::get_module_within(scene_interface_vtable).has_value()) {
                return false;
            }
        } catch (...) {
            return false;
        }

        return true;
    };

    if (module != nullptr) {
        if (const auto cached = discovery_cache::load_entry("fsceneviewfamily_offsets", module)) {
            const auto views_offset = cached->value("views_offset", UINT32_MAX);
            const auto render_target_offset = cached->value("render_target_offset", UINT32_MAX);
            const auto scene_interface_offset = cached->value("scene_interface_offset", UINT32_MAX);

            if (validate_cached_offsets(views_offset, render_target_offset, scene_interface_offset)) {
                s_views_offset = views_offset;
                s_render_target_offset = render_target_offset;
                s_scene_interface_offset = scene_interface_offset;
                return true;
            }

            discovery_cache::invalidate_entry("fsceneviewfamily_offsets");
        }
    }

    for (uint32_t i = s_has_vtable.value_or(false) ? (uint32_t)sizeof(void*) : 0; i < 0x30; i += sizeof(void*)) try {
        // Look for something that looks like a TArray<FSceneView*>.
        auto& potential_views = *(sdk::TArray<FSceneView*>*)((uintptr_t)view_family + i);

        if (potential_views.data == nullptr || potential_views.count == 0 || potential_views.capacity == 0 || IsBadReadPtr(potential_views.data, sizeof(void*))) {
            continue;
        }

        if (potential_views.count > 4 || potential_views.capacity < potential_views.count) {
            continue;
        }

        bool all_valid = true;

        for (auto view : potential_views) try {
            if (view == nullptr || IsBadReadPtr(view, sizeof(void*)) || ((uintptr_t)view & 1) != 0) {
                all_valid = false;
                break; // They should all be valid
            }
        } catch(...) {
            all_valid = false;
            break;
        }

        if (all_valid) {
            s_views_offset = i;
            SPDLOG_INFO("[FSceneViewFamily] Found views offset at 0x{:x}", *s_views_offset);
            break;
        }
    } catch(...) {

    }

    if (!s_views_offset) {
        s_views_offset = s_has_vtable.value_or(false) ? (uint32_t)sizeof(void*) : 0;
        SPDLOG_INFO("[FSceneViewFamily] Failed to find views offset, defaulting to 0x{:x}", *s_views_offset);
    }

    auto look_for_next_valid_vtable_object = [&](uint32_t start_offset, uint32_t max_offset, std::string_view debug_name) -> std::optional<uint32_t> {
        for (uint32_t i = start_offset; i < max_offset; i += sizeof(void*)) try {
            const auto potential_obj = *(void**)((uintptr_t)view_family + i);
            const auto potential_obj_is_valid = potential_obj != nullptr && !IsBadReadPtr(potential_obj, sizeof(void*));
            const auto potential_obj_vtable = potential_obj_is_valid ? *(uintptr_t**)potential_obj : nullptr;
            const auto potential_obj_vtable_is_valid = potential_obj_vtable != nullptr && !IsBadReadPtr(potential_obj_vtable, sizeof(void*)) && utility::get_module_within(potential_obj_vtable).has_value();
            const auto potential_obj_vtable_first_fn = potential_obj_vtable_is_valid ? potential_obj_vtable[0] : 0;
            const auto potential_obj_vtable_first_fn_is_valid = potential_obj_vtable_first_fn != 0 && !IsBadReadPtr((void*)potential_obj_vtable_first_fn, sizeof(void*)) && utility::get_module_within((void*)potential_obj_vtable_first_fn).has_value();

            if (potential_obj_is_valid && potential_obj_vtable_is_valid && potential_obj_vtable_first_fn_is_valid) {
                SPDLOG_INFO("[FSceneViewFamily] Found {} at 0x{:x} (vtable {:x})", debug_name, i, (uintptr_t)potential_obj_vtable);
                return i;
            }
        } catch(...) {

        }

        return std::nullopt;
    };

    auto find_rt_from_first_valid_ptr = [&]() {
        SPDLOG_ERROR("[FSceneViewFamily] Failed to find render target offset, defaulting to first valid pointer");
        const auto start_offset = *s_views_offset + (uint32_t)sizeof(sdk::TArray<FSceneView*>*);

        s_render_target_offset = look_for_next_valid_vtable_object(start_offset, 0x100, "render target");

        if (s_render_target_offset) {
            SPDLOG_INFO("[FSceneViewFamily] Found render target offset at 0x{:x}", *s_render_target_offset);
        } else {
            SPDLOG_WARN("[FSceneViewFamily] Failed to find render target offset, defaulting to 0x{:x}", start_offset);
            s_render_target_offset = start_offset;
        }
    };

    if (rt_in_family != nullptr) {
        s_attempted_update_with_rt = true;
        const auto rt_ptr = utility::scan_ptr((uintptr_t)view_family, 0x100, (uintptr_t)rt_in_family);

        if (rt_ptr) {
            s_render_target_offset = (uint32_t)(*rt_ptr - (uintptr_t)view_family);
            SPDLOG_INFO("[FSceneViewFamily] Found render target offset at 0x{:x}", *s_render_target_offset);
        }
    }

    if (!s_render_target_offset) {
        find_rt_from_first_valid_ptr();
    }

    if (!s_render_target_offset) {
        s_render_target_offset = *s_views_offset + (uint32_t)sizeof(sdk::TArray<sdk::FSceneView*>*) + (uint32_t)sizeof(void*);
        SPDLOG_WARN("[FSceneViewFamily] Could not find render target offset, defaulting to 0x{:x}", *s_render_target_offset);
    }

    auto find_scene_after_render_target = [&]() {
        const auto start_offset = *s_render_target_offset + (uint32_t)sizeof(FRenderTarget*);

        s_scene_interface_offset = look_for_next_valid_vtable_object(start_offset, 0x100, "scene interface");

        if (s_scene_interface_offset) {
            SPDLOG_INFO("[FSceneViewFamily] Found scene interface offset at 0x{:x}", *s_scene_interface_offset);
        } else {
            SPDLOG_WARN("[FSceneViewFamily] Failed to find scene interface offset, defaulting to 0x{:x}", start_offset);
            s_scene_interface_offset = start_offset;
        }
    };

    find_scene_after_render_target();

    if (module != nullptr && s_views_offset && s_render_target_offset && s_scene_interface_offset) {
        discovery_cache::save_entry("fsceneviewfamily_offsets", module, {
            {"views_offset", *s_views_offset},
            {"render_target_offset", *s_render_target_offset},
            {"scene_interface_offset", *s_scene_interface_offset}
        });
    }

    return true;
} catch(...) {
    SPDLOG_ERROR("[FSceneViewFamily] Failed to find offsets for FSceneViewFamily, unknown exception");
    return false;
}
}
