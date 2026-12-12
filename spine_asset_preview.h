#pragma once

#if NX_WITH_EDITOR
#include "app/debug/asset_previews.h"

namespace nxe::spine2d {

class SpineSystem;

/// The list of the animations a Spine preview plays on its first track, and
/// of the skins it wears combined.
inline constexpr nx::string_view PREVIEW_ANIMATION = "animation";
inline constexpr nx::string_view PREVIEW_SKIN = "skin";
/// The tracks a preview plays over its first, each a list `track <n>` of
/// the animations, none among them, offered once the track below plays, and
/// settings `track <n> alpha` and `track <n> loop` once it plays itself.
inline constexpr usize PREVIEW_TRACKS = 4;
/// The setting of the seconds an animation mixes from the one before it on
/// its track.
inline constexpr nx::string_view PREVIEW_MIX = "mix";

/// Previews `.nxspine` skeletons through @p system (docs/systems/editor.md,
/// "Asset previews"): its animations and skins to choose.
[[nodiscard]] AssetPreviewKind asset_preview_kind(SpineSystem &system);

} // namespace nxe::spine2d
#endif
