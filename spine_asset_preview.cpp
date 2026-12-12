#include "spine/spine_asset_preview.h"

#if NX_WITH_EDITOR
#include "core/foundation/containers/small_vector.h"
#include "core/foundation/math/names.h"
#include "core/foundation/strings/format.h"
#include "rendering/render2d/debug_lines.h"
#include "scene/components.h"

#include "spine/spine_component.h"
#include "spine/spine_system.h"

#include <spine/Animation.h>
#include <spine/AnimationState.h>
#include <spine/Bone.h>
#include <spine/BoneData.h>
#include <spine/BonePose.h>
#include <spine/BoundingBoxAttachment.h>
#include <spine/Event.h>
#include <spine/EventData.h>
#include <spine/EventTimeline.h>
#include <spine/MeshAttachment.h>
#include <spine/RegionAttachment.h>
#include <spine/Skeleton.h>
#include <spine/SkeletonData.h>
#include <spine/Skin.h>
#include <spine/Slot.h>
#include <spine/SlotPose.h>
#include <spine/SpineString.h>

#include <algorithm>
#include <cmath>

namespace nxe::spine2d {

namespace {

/// The overlays a skeleton's preview draws, and their colours, rgba8.
constexpr nx::string_view OVERLAY_BONES = "bones";
constexpr nx::string_view OVERLAY_REGIONS = "regions";
constexpr nx::string_view OVERLAY_MESHES = "meshes";
constexpr nx::string_view OVERLAY_BOXES = "boxes";
constexpr u32 BONE_RGBA = 0xff40b0ffu;
constexpr u32 REGION_RGBA = 0xffffc060u;
constexpr u32 MESH_HULL_RGBA = 0xffd070ffu;
constexpr u32 MESH_EDGE_RGBA = 0x80d070ffu;
constexpr u32 BOX_RGBA = 0xff80ff60u;
/// How many pixels across a bone's joint is drawn.
constexpr f32 JOINT_PIXELS = 4.f;

[[nodiscard]] nx::string text(const ::spine::String &name) {
  return nx::string(
      nx::string_view(name.buffer(), nx::cast<usize>(name.length())));
}

[[nodiscard]] SpineInstance *shown(scene::Scene &scene, const scene::Entity e) {
  SpineInstance *const instance = scene.registry().try_get<SpineInstance>(e);
  return instance != nullptr && instance->valid() ? instance : nullptr;
}

void mark_events(::spine::Animation &animation, AssetPreviewState &out) {
  ::spine::Array<::spine::Timeline *> &timelines = animation.getTimelines();
  for (usize i = 0; i < timelines.size(); ++i) {
    if (!timelines[i]->getRTTI().isExactly(::spine::EventTimeline::rtti))
      continue;
    ::spine::Array<::spine::Event *> &events =
        static_cast<::spine::EventTimeline *>(timelines[i])->getEvents();
    for (usize j = 0; j < events.size(); ++j)
      out.marks.push_back({.name = text(events[j]->getData().getName()),
                           .time = events[j]->getTime()});
  }
  std::stable_sort(out.marks.begin(), out.marks.end(),
                   [](const AssetPreviewMark &a, const AssetPreviewMark &b) {
                     return a.time < b.time;
                   });
}

void tell_happened(const SpineEventLog &log, AssetPreviewState &out) {
  out.logs = true;
  u64 number = log.fired - log.kept.size();
  for (const SpineEvent &event : log.kept) {
    AssetPreviewHappening happening{.number = ++number,
                                    .name = event.name,
                                    .time = event.time,
                                    .track = event.track};
    if (event.int_value != 0)
      happening.fields.push_back({.name = nx::string("int"),
                                  .value = nx::format("{}", event.int_value)});
    if (event.float_value != 0.f)
      happening.fields.push_back(
          {.name = nx::string("float"),
           .value = nx::format("{}", event.float_value)});
    if (!event.string_value.empty())
      happening.fields.push_back(
          {.name = nx::string("string"), .value = event.string_value});
    out.happened.push_back(std::move(happening));
  }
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
  out.controls = AssetPreviewControl::Loop | AssetPreviewControl::Speed |
                 AssetPreviewControl::Pause | AssetPreviewControl::Seek;
  for (const nx::string_view overlay :
       {OVERLAY_BONES, OVERLAY_REGIONS, OVERLAY_MESHES, OVERLAY_BOXES})
    out.overlays.push_back(nx::string(overlay));
  if (const SpineEventLog *const log =
          scene.registry().try_get<SpineEventLog>(e))
    tell_happened(*log, out);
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
    mark_events(playing->getAnimation(), out);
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
  const f32 speed = choice.paused ? 0.f : choice.speed;
  ::spine::TrackEntry *const playing = instance->animation()->getTrack(0);
  if (!choice.seek.has_value() && playing != nullptr &&
      text(playing->getAnimation().getName()) == animation) {
    playing->setLoop(choice.loop);
    playing->setTimeScale(nx::max(speed, 0.f));
    return;
  }
  (void)instance->play(animation.view(), choice.loop, 0, 0.f, speed,
                       choice.seek.value_or(0.f));
}

struct Overlaid {
  const float3x3 &world;
  r2d::DebugLines &lines;

  [[nodiscard]] float2 at(const f32 x, const f32 y) const {
    return nx::math::mul(world, float3(x, y, 1.f)).xy();
  }
  void loop(const nx::small_vector<f32, 64> &xy, const usize count,
            const u32 rgba) const {
    nx::small_vector<float2, 32> points;
    for (usize i = 0; i < count; ++i)
      points.push_back(at(xy[i * 2], xy[i * 2 + 1]));
    lines.polyline(points, rgba, true);
  }
};

void draw_bones(::spine::Skeleton &skeleton, const Overlaid &out,
                const f32 world_per_pixel) {
  ::spine::Array<::spine::Bone *> &bones = skeleton.getBones();
  for (usize i = 0; i < bones.size(); ++i) {
    if (!bones[i]->isActive())
      continue;
    ::spine::BonePose &pose = bones[i]->getAppliedPose();
    const f32 length = bones[i]->getData().getLength();
    const float2 from = out.at(pose.getWorldX(), pose.getWorldY());
    out.lines.circle(from, JOINT_PIXELS * 0.5f * world_per_pixel, BONE_RGBA, 8);
    if (length > 0.f)
      out.lines.line(from,
                     out.at(pose.getWorldX() + pose.getA() * length,
                            pose.getWorldY() + pose.getC() * length),
                     BONE_RGBA);
  }
}

void draw_attachments(::spine::Skeleton &skeleton,
                      const AssetPreviewChoice &choice, const Overlaid &out) {
  const bool regions = choice.draws(OVERLAY_REGIONS);
  const bool meshes = choice.draws(OVERLAY_MESHES);
  const bool boxes = choice.draws(OVERLAY_BOXES);
  nx::small_vector<f32, 64> xy;
  ::spine::Array<::spine::Slot *> &slots = skeleton.getSlots();
  for (usize i = 0; i < slots.size(); ++i) {
    ::spine::Slot &slot = *slots[i];
    ::spine::Attachment *const attachment =
        slot.getAppliedPose().getAttachment();
    if (attachment == nullptr || !slot.getBone().isActive())
      continue;
    const ::spine::RTTI &type = attachment->getRTTI();
    if (regions && type.isExactly(::spine::RegionAttachment::rtti)) {
      auto &region = *static_cast<::spine::RegionAttachment *>(attachment);
      xy.resize(8);
      region.computeWorldVertices(
          slot, region.getOffsets(slot.getAppliedPose()).buffer(), xy.data(), 0,
          2);
      out.loop(xy, 4, REGION_RGBA);
    } else if (meshes && type.isExactly(::spine::MeshAttachment::rtti)) {
      auto &mesh = *static_cast<::spine::MeshAttachment *>(attachment);
      xy.resize(mesh.getWorldVerticesLength());
      mesh.computeWorldVertices(skeleton, slot, 0, xy.size(), xy.data(), 0, 2);
      ::spine::Array<unsigned short> &triangles = mesh.getTriangles();
      for (usize t = 0; t + 2 < triangles.size(); t += 3)
        for (usize side = 0; side < 3; ++side) {
          const usize a = triangles[t + side];
          const usize b = triangles[t + (side + 1) % 3];
          out.lines.line(out.at(xy[a * 2], xy[a * 2 + 1]),
                         out.at(xy[b * 2], xy[b * 2 + 1]), MESH_EDGE_RGBA);
        }
      out.loop(xy, nx::cast<usize>(mesh.getHullLength()) / 2, MESH_HULL_RGBA);
    } else if (boxes && type.isExactly(::spine::BoundingBoxAttachment::rtti)) {
      auto &box = *static_cast<::spine::BoundingBoxAttachment *>(attachment);
      xy.resize(box.getWorldVerticesLength());
      box.computeWorldVertices(skeleton, slot, 0, xy.size(), xy.data(), 0, 2);
      out.loop(xy, xy.size() / 2, BOX_RGBA);
    }
  }
}

void draw_flat(scene::Scene &scene, const scene::Entity e,
               const AssetPreviewChoice &choice, const f32 world_per_pixel,
               r2d::DebugLines &lines) {
  SpineInstance *const instance = shown(scene, e);
  const scene::WorldTransform2D *const node =
      scene.registry().try_get<scene::WorldTransform2D>(e);
  if (instance == nullptr || node == nullptr)
    return;
  const Overlaid out{.world = node->world, .lines = lines};
  ::spine::Skeleton &skeleton = *instance->skeleton();
  draw_attachments(skeleton, choice, out);
  if (choice.draws(OVERLAY_BONES))
    draw_bones(skeleton, out, world_per_pixel);
}

} // namespace

AssetPreviewKind asset_preview_kind(SpineSystem &system) {
  AssetPreviewKind kind;
  kind.suffixes.push_back(nx::string(".nxspine"));
  kind.spawn = AssetPreviewKind::Spawn(
      [&system](scene::Scene &scene, const nx::string_view path) {
        const scene::Entity e = scene.create_node("spine preview");
        scene.registry().emplace<SpineEventLog>(e);
        (void)system.request(scene.registry(), e, path);
        return e;
      });
  kind.describe = AssetPreviewKind::Describe(
      [&system](scene::Scene &scene, const scene::Entity e,
                AssetPreviewState &out) { describe(system, scene, e, out); });
  kind.apply = AssetPreviewKind::Apply(apply);
  kind.draw_flat = AssetPreviewKind::DrawFlat(draw_flat);
  return kind;
}

} // namespace nxe::spine2d
#endif
