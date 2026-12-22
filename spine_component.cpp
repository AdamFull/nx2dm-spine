#include "spine/spine_component.h"

#include "spine/spine_assets.h"

#include <spine/Animation.h>
#include <spine/AnimationState.h>
#include <spine/AnimationStateData.h>
#include <spine/Event.h>
#include <spine/EventData.h>
#include <spine/Skeleton.h>
#include <spine/SkeletonData.h>
#include <spine/Skin.h>
#include <spine/SpineString.h>

namespace nxe::spine2d {
namespace {

[[nodiscard]] ::spine::String owned(const nx::string_view text) {
  const nx::string copy(text);
  return ::spine::String(copy.c_str());
}

// spine-cpp asserts on an empty name; here it is one more unknown name.
[[nodiscard]] ::spine::Animation *find_animation(::spine::SkeletonData &data,
                                                 const nx::string_view name) {
  return name.empty() ? nullptr : data.findAnimation(owned(name));
}

[[nodiscard]] nx::string_view view_of(const ::spine::String &text) noexcept {
  return {text.buffer(), nx::cast<usize>(text.length())};
}

[[nodiscard]] bool kind_of(const ::spine::EventType type,
                           SpineEventKind &out) noexcept {
  switch (type) {
  case ::spine::EventType_Start:
    out = SpineEventKind::Started;
    return true;
  case ::spine::EventType_Interrupt:
    out = SpineEventKind::Interrupted;
    return true;
  case ::spine::EventType_End:
    out = SpineEventKind::Ended;
    return true;
  case ::spine::EventType_Complete:
    out = SpineEventKind::Completed;
    return true;
  case ::spine::EventType_Event:
    out = SpineEventKind::Custom;
    return true;
  case ::spine::EventType_Dispose:
    break;
  }
  return false;
}

}

namespace detail {

class SpineEventSink final : public ::spine::AnimationStateListenerObject {
public:
  explicit SpineEventSink(const scene::Entity owner) noexcept
      : m_entity(owner) {}

  void callback(::spine::AnimationState *, const ::spine::EventType type,
                ::spine::TrackEntry *const entry,
                ::spine::Event *const event) override {
    SpineEvent record;
    record.entity = m_entity;
    if (!kind_of(type, record.kind))
      return;
    if (entry != nullptr) {
      record.track = nx::cast<u32>(entry->getTrackIndex());
      record.animation = nx::string(view_of(entry->getAnimation().getName()));
      record.time = entry->getTrackTime();
    }
    if (event != nullptr) {
      record.name = nx::string(view_of(event->getData().getName()));
      record.string_value = nx::string(view_of(event->getString()));
      record.int_value = event->getInt();
      record.float_value = event->getFloat();
      record.time = event->getTime();
    }
    events.push_back(std::move(record));
  }

  nx::vector<SpineEvent> events;

private:
  scene::Entity m_entity;
};

void SpineInstanceObjectDeleter::operator()(
    ::spine::Skeleton *const skeleton) const noexcept {
  delete skeleton;
}

void SpineInstanceObjectDeleter::operator()(
    ::spine::AnimationState *const animation) const noexcept {
  delete animation;
}

void SpineInstanceObjectDeleter::operator()(
    ::spine::Skin *const skin) const noexcept {
  delete skin;
}

void SpineEventSinkDeleter::operator()(
    SpineEventSink *const sink) const noexcept {
  nx::release(sink);
}

}

SpineInstance::SpineInstance(const SkeletonAsset &asset,
                             const scene::Entity owner)
    : m_asset(asset), m_entity(owner) {
  if (!asset.valid())
    return;
  m_skeleton.reset(new ::spine::Skeleton(*asset.data()));
  m_animation.reset(new ::spine::AnimationState(*asset.mixes()));
  m_sink.reset(nx::allocate<detail::SpineEventSink>(owner));
  if (m_sink == nullptr) {
    reset();
    return;
  }
  m_animation->setListener(m_sink.get());
}

SpineInstance::~SpineInstance() { reset(); }

SpineInstance::SpineInstance(SpineInstance &&other) noexcept
    : m_asset(std::move(other.m_asset)),
      m_combined(std::move(other.m_combined)),
      m_skins(std::move(other.m_skins)),
      m_skeleton(std::move(other.m_skeleton)),
      m_animation(std::move(other.m_animation)),
      m_sink(std::move(other.m_sink)), m_entity(other.m_entity) {}

SpineInstance &SpineInstance::operator=(SpineInstance &&other) noexcept {
  if (this != &other) {
    reset();
    m_asset = std::move(other.m_asset);
    m_combined = std::move(other.m_combined);
    m_skins = std::move(other.m_skins);
    m_skeleton = std::move(other.m_skeleton);
    m_animation = std::move(other.m_animation);
    m_sink = std::move(other.m_sink);
    m_entity = other.m_entity;
  }
  return *this;
}

void SpineInstance::reset() noexcept {
  m_animation.reset();
  m_skeleton.reset();
  m_combined.reset();
  m_skins.clear();
  m_sink.reset();
}

bool SpineInstance::play(const nx::string_view name, const bool loop,
                         const usize track, const f32 mix_duration,
                         const f32 speed, const f32 start_time) {
  if (m_animation == nullptr)
    return false;
  ::spine::Animation *const found =
      find_animation(m_animation->getData().getSkeletonData(), name);
  if (found == nullptr)
    return false;
  ::spine::TrackEntry &entry = m_animation->setAnimation(track, *found, loop);
  if (mix_duration >= 0.f)
    entry.setMixDuration(mix_duration);
  entry.setTimeScale(nx::max(speed, 0.f));
  if (start_time > 0.f) {
    entry.setTrackTime(start_time);
    // Else the first update fires every event before where it starts.
    entry.setAnimationLast(entry.getAnimationTime());
  }
  return true;
}

bool SpineInstance::rebind(const SkeletonAsset &asset) {
  if (!asset.valid())
    return false;

  struct Track {
    nx::string name;
    usize index = 0;
    f32 time = 0.f;
    f32 speed = 1.f;
    f32 alpha = 1.f;
    bool loop = true;
  };
  nx::vector<Track> tracks;
  if (m_animation != nullptr) {
    auto &active = m_animation->getTracks();
    tracks.reserve(nx::cast<usize>(active.size()));
    for (usize i = 0; i < nx::cast<usize>(active.size()); ++i) {
      ::spine::TrackEntry *const entry = active[nx::cast<int>(i)];
      if (entry == nullptr)
        continue;
      tracks.push_back(
          {.name = nx::string(view_of(entry->getAnimation().getName())),
           .index = nx::cast<usize>(entry->getTrackIndex()),
           .time = entry->getTrackTime(),
           .speed = entry->getTimeScale(),
           .alpha = entry->getAlpha(),
           .loop = entry->getLoop()});
    }
  }

  const nx::small_vector<nx::string, 2> skins = m_skins;

  SpineInstance fresh(asset, m_entity);
  if (!fresh.valid())
    return false;
  if (!skins.empty())
    (void)fresh.set_skins({skins.data(), skins.size()});
  for (const Track &track : tracks)
    if (fresh.play(track.name.view(), track.loop, track.index, 0.f, track.speed,
                   track.time))
      fresh.m_animation->getTrack(track.index)->setAlpha(track.alpha);
  *this = std::move(fresh);
  return true;
}

bool SpineInstance::animation_duration(const nx::string_view name,
                                       f32 &duration) const {
  if (m_animation == nullptr)
    return false;
  ::spine::Animation *const found =
      find_animation(m_animation->getData().getSkeletonData(), name);
  if (found == nullptr)
    return false;
  duration = found->getDuration();
  return true;
}

bool SpineInstance::set_speed(const f32 speed, const usize track) {
  if (m_animation == nullptr)
    return false;
  ::spine::TrackEntry *const entry = m_animation->getTrack(track);
  if (entry == nullptr)
    return false;
  entry->setTimeScale(nx::max(speed, 0.f));
  return true;
}

bool SpineInstance::queue(const nx::string_view name, const bool loop,
                          const f32 delay, const usize track) {
  if (m_animation == nullptr)
    return false;
  ::spine::Animation *const found =
      find_animation(m_animation->getData().getSkeletonData(), name);
  if (found == nullptr)
    return false;
  m_animation->addAnimation(track, *found, loop, delay);
  return true;
}

void SpineInstance::stop(const usize track, const f32 fade) {
  if (m_animation == nullptr || m_animation->getTrack(track) == nullptr)
    return;
  if (fade > 0.f)
    m_animation->setEmptyAnimation(track, fade);
  else
    m_animation->clearTrack(track);
}

bool SpineInstance::set_skin(const nx::string_view name) {
  const nx::string one(name);
  return set_skins({&one, 1});
}

bool SpineInstance::set_skins(const std::span<const nx::string> names) {
  if (m_skeleton == nullptr)
    return false;
  nx::small_vector<::spine::Skin *, 2> found;
  for (const nx::string &name : names) {
    ::spine::Skin *const skin =
        name.empty() ? nullptr
                     : m_skeleton->getData().findSkin(owned(name.view()));
    if (skin == nullptr)
      return false;
    found.push_back(skin);
  }
  nx::unique_ptr<::spine::Skin, detail::SpineInstanceObjectDeleter> combined;
  ::spine::Skin *worn = found.empty() ? nullptr : found.front();
  if (found.size() > 1) {
    combined.reset(new ::spine::Skin(owned("combined")));
    for (::spine::Skin *const skin : found)
      combined->addSkin(*skin);
    worn = combined.get();
  }
  m_skeleton->setSkin(worn);
  m_skeleton->setupPoseSlots();
  m_combined = std::move(combined);
  m_skins.assign(names.begin(), names.end());
  return true;
}

void SpineEventLog::keep(const std::span<const SpineEvent> events) {
  for (const SpineEvent &event : events) {
    if (event.kind != SpineEventKind::Custom)
      continue;
    kept.push_back(event);
    ++fired;
  }
  if (kept.size() > MOST)
    kept.erase(kept.begin(),
               kept.begin() + nx::cast<std::ptrdiff_t>(kept.size() - MOST));
}

std::span<const SpineEvent> SpineInstance::events() const noexcept {
  if (m_sink == nullptr)
    return {};
  return {m_sink->events.data(), m_sink->events.size()};
}

void SpineInstance::take_events(nx::vector<SpineEvent> &out) {
  if (m_sink == nullptr)
    return;
  for (SpineEvent &event : m_sink->events)
    out.push_back(std::move(event));
  m_sink->events.clear();
}

void SpineInstance::clear_events() noexcept {
  if (m_sink != nullptr)
    m_sink->events.clear();
}

}
