#include <utility/Module.hpp>
#include <utility/Scan.hpp>
#include <spdlog/spdlog.h>

#include "Utility.hpp"
#include "FSceneViewFamily.hpp"
#include "FSceneView.hpp"

namespace sdk {
namespace {
bool is_valid_reflected_object(const void* ptr) {
    if (ptr == nullptr || IsBadReadPtr(ptr, sizeof(void*))) {
        return false;
    }

    const auto vtable = *(uintptr_t* const*)ptr;

    if (vtable == nullptr || IsBadReadPtr(vtable, sizeof(void*))) {
        return false;
    }

    const auto first_fn = vtable[0];

    return first_fn != 0 && !IsBadReadPtr((void*)first_fn, sizeof(void*)) && utility::get_module_within((void*)first_fn).has_value();
}

bool has_sane_offset_ranges(uint32_t views_offset, uint32_t render_target_offset, uint32_t scene_interface_offset) {
    if (views_offset >= 0x40 || render_target_offset >= 0x100 || scene_interface_offset >= 0x100) {
        return false;
    }

    if (render_target_offset < views_offset || scene_interface_offset <= render_target_offset) {
        return false;
    }

    return true;
}

bool validate_views_array(FSceneViewFamily* view_family, sdk::TArray<FSceneView*>* views, uint32_t max_count = 8) {
    if (views == nullptr || views->data == nullptr || views->count == 0 || views->capacity == 0) {
        return false;
    }

    if (views->count > max_count || views->capacity < views->count || IsBadReadPtr(views->data, sizeof(void*) * views->count)) {
        return false;
    }

    for (uint32_t i = 0; i < views->count && i < 4; ++i) {
        auto view = views->data[i];

        if (view == nullptr || IsBadReadPtr(view, sizeof(void*)) || ((uintptr_t)view & 1) != 0) {
            return false;
        }

        if (view->get_view_family() != view_family) {
            return false;
        }
    }

    return true;
}

bool validate_offsets(FSceneViewFamily* view_family, uint32_t views_offset, uint32_t render_target_offset, uint32_t scene_interface_offset, sdk::FRenderTarget* rt_in_family) {
    if (!has_sane_offset_ranges(views_offset, render_target_offset, scene_interface_offset)) {
        return false;
    }

    try {
        auto views = (sdk::TArray<FSceneView*>*)((uintptr_t)view_family + views_offset);

        if (!validate_views_array(view_family, views)) {
            return false;
        }

        const auto all_views_offset = views_offset + (uint32_t)sizeof(sdk::TArray<FSceneView*>);
        if (all_views_offset < render_target_offset) {
            auto all_views = (sdk::TArray<FSceneView*>*)((uintptr_t)view_family + all_views_offset);

            if (all_views == nullptr || all_views->data == nullptr || all_views->count < views->count || all_views->capacity < all_views->count ||
                all_views->count > 16 || IsBadReadPtr(all_views->data, sizeof(void*) * all_views->count))
            {
                return false;
            }

            for (uint32_t i = 0; i < all_views->count && i < 4; ++i) {
                auto view = all_views->data[i];

                if (view == nullptr || IsBadReadPtr(view, sizeof(void*)) || view->get_view_family() != view_family) {
                    return false;
                }
            }
        }

        const auto render_target = *(void**)((uintptr_t)view_family + render_target_offset);
        if (rt_in_family != nullptr && render_target != rt_in_family) {
            return false;
        }

        if (!is_valid_reflected_object(render_target)) {
            return false;
        }

        const auto scene_interface = *(void**)((uintptr_t)view_family + scene_interface_offset);
        if (!is_valid_reflected_object(scene_interface)) {
            return false;
        }
    } catch (...) {
        return false;
    }

    return true;
}

bool try_resolve_source_order_layout(FSceneViewFamily* view_family, sdk::FRenderTarget* rt_in_family, bool has_vtable) {
    const auto base = has_vtable ? (uint32_t)sizeof(void*) : 0u;
    const auto views_offset = base;
    const auto render_target_offset = base + 0x28;

    auto try_layout = [&](uint32_t scene_interface_offset) {
        if (!validate_offsets(view_family, views_offset, render_target_offset, scene_interface_offset, rt_in_family)) {
            return false;
        }

        FSceneViewFamily::set_offsets(views_offset, render_target_offset, scene_interface_offset);

        SPDLOG_INFO("[FSceneViewFamily] Resolved offsets from source-order layout: views=0x{:x}, render_target=0x{:x}, scene=0x{:x}",
            views_offset, render_target_offset, scene_interface_offset);

        return true;
    };

    // UE 4.27+ / UE5 source layouts place RenderTargetDepth between
    // RenderTarget and Scene. Prefer the source-confirmed Scene slot first,
    // then fall back for older/custom layouts that omit RenderTargetDepth.
    if (try_layout(base + 0x38)) {
        return true;
    }

    if (!try_layout(base + 0x30)) {
        return false;
    }

    return true;
}
}

bool FSceneViewFamily::update_offsets(FSceneViewFamily* view_family, sdk::FRenderTarget* rt_in_family) try {
    if (s_views_offset && s_render_target_offset && s_scene_interface_offset &&
        validate_offsets(view_family, *s_views_offset, *s_render_target_offset, *s_scene_interface_offset, rt_in_family))
    {
        if (rt_in_family != nullptr) {
            s_attempted_update_with_rt = true;
        }

        return true;
    }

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

    SPDLOG_DEBUG("[FSceneViewFamily] Attempting to find offsets for FSceneViewFamily");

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

    SPDLOG_DEBUG("[FSceneViewFamily] Has vtable? {}", s_has_vtable.value_or(false));

    const auto module = utility::get_module_within((void*)vtable_first_fn).value_or(nullptr);

    if (module != nullptr) {
        if (const auto cached = discovery_cache::load_entry("fsceneviewfamily_offsets", module)) {
            const auto views_offset = cached->value("views_offset", UINT32_MAX);
            const auto render_target_offset = cached->value("render_target_offset", UINT32_MAX);
            const auto scene_interface_offset = cached->value("scene_interface_offset", UINT32_MAX);

            if (has_sane_offset_ranges(views_offset, render_target_offset, scene_interface_offset) &&
                validate_offsets(view_family, views_offset, render_target_offset, scene_interface_offset, rt_in_family))
            {
                s_views_offset = views_offset;
                s_render_target_offset = render_target_offset;
                s_scene_interface_offset = scene_interface_offset;

                if (rt_in_family != nullptr) {
                    s_attempted_update_with_rt = true;
                }

                return true;
            }

            if (!has_sane_offset_ranges(views_offset, render_target_offset, scene_interface_offset)) {
                discovery_cache::invalidate_entry("fsceneviewfamily_offsets");
            }
        }
    }

    if (try_resolve_source_order_layout(view_family, rt_in_family, s_has_vtable.value_or(false))) {
        if (rt_in_family != nullptr) {
            s_attempted_update_with_rt = true;
        }

        if (module != nullptr) {
            discovery_cache::save_entry("fsceneviewfamily_offsets", module, {
                {"views_offset", *s_views_offset},
                {"render_target_offset", *s_render_target_offset},
                {"scene_interface_offset", *s_scene_interface_offset}
            });
        }

        return true;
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

    if (rt_in_family != nullptr && s_views_offset && s_render_target_offset && s_scene_interface_offset) {
        s_attempted_update_with_rt = true;
    }

    return true;
} catch(...) {
    SPDLOG_ERROR("[FSceneViewFamily] Failed to find offsets for FSceneViewFamily, unknown exception");
    return false;
}
}
