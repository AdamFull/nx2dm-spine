#include "spine/spine_asset_preview.h"

#if NX_WITH_EDITOR
#include "core/foundation/math/names.h"

#include "spine/spine_component.h"
#include "spine/spine_system.h"

#include <spine/Animation.h>
#include <spine/AnimationState.h>
#include <spine/Skeleton.h>
#include <spine/SkeletonData.h>
#include <spine/Skin.h>
#include <spine/SpineString.h>

#include <cmath>

namespace nxe::spine2d {

namespace {

[[nodiscard]] nx::string text(const ::spine::String &name) {
  return nx::string(
      nx::string_view(name.buffer(), nx::cast<usize>(name.length())));
}

[[nodiscard]] SpineInstance *shown(scene::Scene &scene, const scene::Entity e) {
  SpineInstance *const instance = scene.registry().try_get<SpineInstance>(e);
  return instance != nullptr && instance->valid() ? instance : nullptr;
}

void describe(const SpineSystem &system, scene::Scene &scene,
              const scene::Entity e, AssetPreviewState &out) {
  const SpineComponent *const component =
      scene.registry().try_get<SpineComponent>(e);
  if (component == nullptr)
    return;
  out.error = nx::string(system.failure(component->source.view()));
  SpineInstance *const instance = shown(scene, e);
  if (instance == nullptr) {
    if (!out.error.empty())
      out.status = AssetPreviewState::Status::Failed;
    return;
  }
  out.status = AssetPreviewState::Status::Shown;
  out.controls = AssetPreviewControl::Loop | AssetPreviewControl::Speed;
  ::spine::Skeleton &skeleton = *instance->skeleton();
  ::spine::SkeletonData &data = skeleton.getData();
  ::spine::TrackEntry *const playing = instance->animation()->getTrack(0);

  AssetPreviewList animations{.name = nx::string(PREVIEW_ANIMATION)};
  ::spine::Array<::spine::Animation *> &all = data.getAnimations();
  for (usize i = 0; i < all.size(); ++i)
    animations.values.push_back(text(all[i]->getName()));
  if (playing != nullptr)
    animations.value = text(playing->getAnimation().getName());
  out.lists.push_back(std::move(animations));

  AssetPreviewList skins{.name = nx::string(PREVIEW_SKIN)};
  ::spine::Array<::spine::Skin *> &each = data.getSkins();
  for (usize i = 0; i < each.size(); ++i)
    skins.values.push_back(text(each[i]->getName()));
  if (::spine::Skin *const skin = skeleton.getSkin())
    skins.value = text(skin->getName());
  else if (::spine::Skin *const fallback = data.getDefaultSkin())
    skins.value = text(fallback->getName());
  out.lists.push_back(std::move(skins));

  f32 x = 0.f;
  f32 y = 0.f;
  f32 width = 0.f;
  f32 height = 0.f;
  skeleton.getBounds(x, y, width, height);
  if (std::isfinite(width) && std::isfinite(height)) {
    out.lo = {x, y};
    out.hi = {x + width, y + height};
  }

  if (playing != nullptr) {
    const f32 duration = playing->getAnimation().getDuration();
    const f32 time = playing->getTrackTime();
    out.duration = duration;
    out.time = duration <= 0.f      ? 0.f
               : playing->getLoop() ? std::fmod(time, duration)
                                    : nx::min(time, duration);
  }
}

void apply(scene::Scene &scene, const scene::Entity e,
           const AssetPreviewChoice &choice) {
  SpineInstance *const instance = shown(scene, e);
  if (instance == nullptr)
    return;
  if (const std::optional<nx::string_view> skin = choice.value(PREVIEW_SKIN);
      skin.has_value() && !skin->empty())
    (void)instance->set_skin(*skin);

  ::spine::SkeletonData &data = instance->skeleton()->getData();
  nx::string animation;
  if (const std::optional<nx::string_view> chosen =
          choice.value(PREVIEW_ANIMATION);
      chosen.has_value() && !chosen->empty())
    animation = nx::string(*chosen);
  else if (::spine::TrackEntry *const playing =
               instance->animation()->getTrack(0))
    animation = text(playing->getAnimation().getName());
  else if (data.getAnimations().size() > 0)
    animation = text(data.getAnimations()[0]->getName());
  if (animation.empty())
    return;
  (void)instance->play(animation.view(), choice.loop, 0, 0.f, choice.speed);
}

} // namespace

AssetPreviewKind asset_preview_kind(SpineSystem &system) {
  AssetPreviewKind kind;
  kind.suffixes.push_back(nx::string(".nxspine"));
  kind.spawn = AssetPreviewKind::Spawn(
      [&system](scene::Scene &scene, const nx::string_view path) {
        const scene::Entity e = scene.create_node("spine preview");
        (void)system.request(scene.registry(), e, path);
        return e;
      });
  kind.describe = AssetPreviewKind::Describe(
      [&system](scene::Scene &scene, const scene::Entity e,
                AssetPreviewState &out) { describe(system, scene, e, out); });
  kind.apply = AssetPreviewKind::Apply(apply);
  return kind;
}

} // namespace nxe::spine2d
#endif
