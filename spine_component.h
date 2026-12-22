#pragma once

#include "rendering/render2d/mesh_channel.h"
#include "scene/components.h"
#include "spine/spine_assets.h"

#include "core/foundation/math/names.h"

#include <optional>
#include <span>

namespace spine {
class Skeleton;
class AnimationState;
class Skin;
}

namespace nxe::spine2d {

enum class SpineEventKind : u8 {
  Started,
  Interrupted,
  Ended,
  Completed,
  Custom
};

struct SpineEvent {
  scene::Entity entity;
  SpineEventKind kind = SpineEventKind::Custom;
  u32 track = 0;
  nx::string animation;
  nx::string name;
  nx::string string_value;
  i32 int_value = 0;
  f32 float_value = 0.f;
  f32 time = 0.f;
};

/// The keyed (Custom) events a skeleton posed outside the game fired, newest
/// last, for a viewer: SpineSystem::pose keeps the last MOST of them.
struct SpineEventLog {
  static constexpr usize MOST = 64;
  nx::vector<SpineEvent> kept;
  /// How many it has kept in all.
  u64 fired = 0;

  void keep(std::span<const SpineEvent> events);
};

/// The seconds a skeleton an editor previews mixes an animation from the
/// one before it on its track, which the preview's choice sets; the
/// skeleton's own mixes until it does.
struct SpinePreviewMix {
  std::optional<f32> seconds;
};

struct SpineComponent {
  SkeletonAsset asset;
  /// Non-empty for assets owned by SpineSystem's path cache. Direct handles
  /// remain supported, but have no file generation to follow.
  nx::string source;
  float4 color{1.f, 1.f, 1.f, 1.f};
  f32 time_scale = 1.f;
  i32 layer = 0;
  bool visible = true;
  u32 material = 0;
};

namespace detail {
class SpineEventSink;
struct SpineInstanceObjectDeleter {
  void operator()(::spine::Skeleton *skeleton) const noexcept;
  void operator()(::spine::AnimationState *animation) const noexcept;
  void operator()(::spine::Skin *skin) const noexcept;
};
struct SpineEventSinkDeleter {
  void operator()(SpineEventSink *sink) const noexcept;
};
}

class SpineInstance {
public:
  SpineInstance() = default;
  explicit SpineInstance(const SkeletonAsset &asset, scene::Entity owner = {});
  ~SpineInstance();

  SpineInstance(const SpineInstance &) = delete;
  SpineInstance &operator=(const SpineInstance &) = delete;
  SpineInstance(SpineInstance &&other) noexcept;
  SpineInstance &operator=(SpineInstance &&other) noexcept;

  [[nodiscard]] bool valid() const noexcept { return m_skeleton != nullptr; }

  [[nodiscard]] ::spine::Skeleton *skeleton() const noexcept {
    return m_skeleton.get();
  }
  [[nodiscard]] ::spine::AnimationState *animation() const noexcept {
    return m_animation.get();
  }

  [[nodiscard]] scene::Entity entity() const noexcept { return m_entity; }

  [[nodiscard]] bool uses(const SkeletonAsset &asset) const noexcept {
    return m_asset.same_version(asset);
  }
  [[nodiscard]] bool premultiplied() const noexcept {
    return m_asset.premultiplied();
  }

  /// Recreates Spine's runtime objects on a fresh asset version while
  /// preserving active track names, playheads, loop flags, speeds and skin.
  [[nodiscard]] bool rebind(const SkeletonAsset &asset);

  bool play(nx::string_view name, bool loop = true, usize track = 0,
            f32 mix_duration = -1.f, f32 speed = 1.f,
            f32 start_time = 0.f);
  bool queue(nx::string_view name, bool loop = true, f32 delay = 0.f,
             usize track = 0);
  /// Ends what plays on @p track, mixing its pose out over @p fade seconds.
  /// With no fade the skeleton stays as the track left it until another poses
  /// it.
  void stop(usize track = 0, f32 fade = 0.f);
  bool set_speed(f32 speed, usize track = 0);
  [[nodiscard]] bool animation_duration(nx::string_view name,
                                        f32 &duration) const;

  bool set_skin(nx::string_view name);
  /// Wears @p names' skins combined, the default skin alone for none; false,
  /// changing nothing, when the skeleton has no skin of one of them.
  bool set_skins(std::span<const nx::string> names);
  /// The skins it wears, as set_skins was given them.
  [[nodiscard]] std::span<const nx::string> skins() const noexcept {
    return {m_skins.data(), m_skins.size()};
  }

  [[nodiscard]] std::span<const SpineEvent> events() const noexcept;
  void take_events(nx::vector<SpineEvent> &out);
  void clear_events() noexcept;

private:
  void reset() noexcept;

  SkeletonAsset m_asset;
  /// The skin it wears when it wears several, which outlives the skeleton.
  nx::unique_ptr<::spine::Skin, detail::SpineInstanceObjectDeleter> m_combined;
  nx::small_vector<nx::string, 2> m_skins;
  nx::unique_ptr<::spine::Skeleton, detail::SpineInstanceObjectDeleter>
      m_skeleton;
  nx::unique_ptr<::spine::AnimationState, detail::SpineInstanceObjectDeleter>
      m_animation;
  nx::unique_ptr<detail::SpineEventSink, detail::SpineEventSinkDeleter> m_sink;
  scene::Entity m_entity;
};

}
