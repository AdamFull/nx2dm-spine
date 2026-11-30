#pragma once

#if NX_WITH_EDITOR
#include "app/debug/asset_previews.h"

namespace nxe::spine2d {

class SpineSystem;

/// The list of a Spine preview's animations, and of its skins.
inline constexpr nx::string_view PREVIEW_ANIMATION = "animation";
inline constexpr nx::string_view PREVIEW_SKIN = "skin";

/// Previews `.nxspine` skeletons through @p system (docs/systems/editor.md,
/// "Asset previews"): its animations and skins to choose.
[[nodiscard]] AssetPreviewKind asset_preview_kind(SpineSystem &system);

} // namespace nxe::spine2d
#endif
