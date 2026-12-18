#include "spine/spine_system.h"
#include "core/foundation/math/names.h"

#include "core/foundation/diagnostics/log.h"
#include "core/foundation/diagnostics/profiler.h"
#include "core/foundation/strings/format.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/vfs.h"
#include "rendering/render2d/material_system.h"
#include "rendering/render2d/scene_renderer.h"
#include "scene/animation/animation_graph.h"
#include "scene/asset/assets.h"
#include "spine/spine_assets.h"

#include <spine/AnimationState.h>
#include <spine/Physics.h>
#include <spine/Skeleton.h>
#include <spine/SkeletonRenderer.h>

#include <limits>

namespace nxe::spine2d {
namespace {

[[nodiscard]] u64
source_stamp(const std::span<const nx::string> dependencies) noexcept {
  return nx::vfs::files_generation(dependencies);
}

/// An additive slot in premultiplied content is drawn as a normal one with
/// alpha zero: the premultiplied over operator then adds its colour and leaves
/// what is behind it, so the skeleton stays on one pipeline.
[[nodiscard]] u32 tint(const u32 argb, const float4 &color,
                       const bool premultiplied, const bool additive) noexcept {
  constexpr f32 INV = 1.f / 255.f;
  float4 rgba(nx::cast<f32>((argb >> 16) & 0xFFu) * INV * color.x,
              nx::cast<f32>((argb >> 8) & 0xFFu) * INV * color.y,
              nx::cast<f32>(argb & 0xFFu) * INV * color.z,
              nx::cast<f32>((argb >> 24) & 0xFFu) * INV * color.w);
  if (premultiplied) {
    rgba.x *= rgba.w;
    rgba.y *= rgba.w;
    rgba.z *= rgba.w;
    if (additive)
      rgba.w = 0.f;
  }
  return nx_pack_rgba8(rgba);
}

[[nodiscard]] r2d::MeshBlend blend_of(const ::spine::BlendMode mode,
                                      const bool premultiplied) noexcept {
  switch (mode) {
  case ::spine::BlendMode_Additive:
    return premultiplied ? r2d::MeshBlend::NormalPremultiplied
                         : r2d::MeshBlend::Additive;
  case ::spine::BlendMode_Multiply:
    return r2d::MeshBlend::Multiply;
  case ::spine::BlendMode_Screen:
    return r2d::MeshBlend::Screen;
  case ::spine::BlendMode_Normal:
    break;
  }
  return premultiplied ? r2d::MeshBlend::NormalPremultiplied
                       : r2d::MeshBlend::Normal;
}

class ContextSpineReader final : public SpineReader {
public:
  explicit ContextSpineReader(nx::vfs::AsyncIoContext &context) noexcept
      : m_context(context) {}

  [[nodiscard]] nx::vfs::FileInfo stat(const nx::string_view path) override {
    return m_context.stat(path);
  }
  [[nodiscard]] std::optional<nx::blob<u8>> read(const nx::string_view path,
                                                 const u64 max_bytes) override {
    const nx::vfs::FileInfo info = m_context.stat(path);
    if (!info.exists || info.is_directory || info.size > max_bytes)
      return std::nullopt;
    auto bytes = m_context.read(path, max_bytes);
    if (!bytes)
      return std::nullopt;
    return std::move(bytes.value());
  }

private:
  nx::vfs::AsyncIoContext &m_context;
};

[[nodiscard]] bool in_flight(const nx::vfs::AssetPipelineStage stage) noexcept {
  using Stage = nx::vfs::AssetPipelineStage;
  return stage == Stage::Queued || stage == Stage::Acquiring ||
         stage == Stage::WaitingToPrepare || stage == Stage::Preparing;
}

} // namespace

SpineSystem::~SpineSystem() {
  shutdown_loads();
  for (const EmitChunk &chunk : m_emit_chunks)
    delete chunk.renderer;
  delete m_pick_renderer;
}

namespace {

/// Whether @p p is in the triangle @p a, @p b, @p c, either way round.
[[nodiscard]] bool in_triangle(const float2 p, const float2 a, const float2 b,
                               const float2 c) {
  const auto side = [](const float2 from, const float2 to, const float2 at) {
    return (to.x - from.x) * (at.y - from.y) -
           (to.y - from.y) * (at.x - from.x);
  };
  const f32 ab = side(a, b, p);
  const f32 bc = side(b, c, p);
  const f32 ca = side(c, a, p);
  return (ab >= 0.f && bc >= 0.f && ca >= 0.f) ||
         (ab <= 0.f && bc <= 0.f && ca <= 0.f);
}

} // namespace

void SpineSystem::pick(const scene::registry_t &registry,
                       const float2 world_point, const PickFn found) {
  if (m_pick_renderer == nullptr)
    m_pick_renderer = new ::spine::SkeletonRenderer();
  registry
      .view<const SpineComponent, const SpineInstance,
            const scene::WorldTransform2D>()
      .each([&](const scene::Entity e, const SpineComponent &component,
                const SpineInstance &instance,
                const scene::WorldTransform2D &node) {
        if (!component.visible || !instance.valid())
          return;
        // The renderer's positions are in the skeleton's space.
        const float2 local = nx::math::mul(nx::math::inverse(node.world),
                                           float3(world_point, 1.f))
                                 .xy();
        for (const ::spine::RenderCommand *command =
                 m_pick_renderer->render(*instance.skeleton());
             command != nullptr; command = command->next) {
          const auto at = [&](const usize index) {
            const usize i = command->indices[index];
            return float2(command->positions[i * 2],
                          command->positions[i * 2 + 1]);
          };
          for (usize t = 0; t + 2 < nx::cast<usize>(command->numIndices);
               t += 3)
            if (in_triangle(local, at(t), at(t + 1), at(t + 2))) {
              found(e, component.layer);
              return;
            }
        }
      });
}

void SpineSystem::pick_within(const scene::registry_t &registry,
                              const float2 lo, const float2 hi,
                              const PickFn found) {
  if (m_pick_renderer == nullptr)
    m_pick_renderer = new ::spine::SkeletonRenderer();
  registry
      .view<const SpineComponent, const SpineInstance,
            const scene::WorldTransform2D>()
      .each([&](const scene::Entity e, const SpineComponent &component,
                const SpineInstance &instance,
                const scene::WorldTransform2D &node) {
        if (!component.visible || !instance.valid())
          return;
        float2 min{std::numeric_limits<f32>::max()};
        float2 max{std::numeric_limits<f32>::lowest()};
        for (const ::spine::RenderCommand *command =
                 m_pick_renderer->render(*instance.skeleton());
             command != nullptr; command = command->next)
          for (usize i = 0; i < nx::cast<usize>(command->numVertices); ++i) {
            const float2 world =
                nx::math::mul(node.world,
                              float3(command->positions[i * 2],
                                     command->positions[i * 2 + 1], 1.f))
                    .xy();
            min = nx::math::min(min, world);
            max = nx::math::max(max, world);
          }
        if (min.x <= hi.x && max.x >= lo.x && min.y <= hi.y && max.y >= lo.y)
          found(e, component.layer);
      });
}

void SpineSystem::register_components(scene::registry_t &registry) {
  registry.register_component<SpineComponent>({.name = "SpineComponent"});
  registry.register_component<SpineInstance>({.name = "SpineInstance"});
  registry.register_component<SpineEventLog>({.name = "SpineEventLog"});
  registry.register_component<SpinePreviewMix>({.name = "SpinePreviewMix"});
}

SpineInstance &SpineSystem::attach(scene::registry_t &registry,
                                   const scene::Entity e,
                                   const SkeletonAsset &asset) {
  SpineComponent *component = registry.try_get<SpineComponent>(e);
  if (component == nullptr)
    component = &registry.emplace<SpineComponent>(e);
  component->asset = asset;
  component->source.clear();
  return registry.emplace_or_replace<SpineInstance>(e, asset, e);
}

SkeletonAsset SpineSystem::load(const nx::string_view path, nx::string *error) {
  return load_cached(path, error);
}

SkeletonAsset SpineSystem::load_cached(const nx::string_view path,
                                       nx::string *error) {
  if (error != nullptr)
    error->clear();
  if (const auto cached = m_assets.find(path); cached != m_assets.end())
    return cached->second.asset;

  if (!m_async) {
    SkeletonAsset asset;
    nx::string why;
    if (!load_skeleton(path, m_resolve, asset, why)) {
      if (error != nullptr)
        *error = std::move(why);
      return {};
    }
    cache(path, asset);
    return asset;
  }

  // A barrier over the same pipeline request() uses, asking afresh even for a
  // path that failed before.
  (void)m_failed.erase(path);
  want(path);
  for (const LoadingSkeleton &loading : m_loading)
    if (loading.path == path)
      (void)m_loads.wait(loading.handle);
  take_loads();
  if (const auto cached = m_assets.find(path); cached != m_assets.end())
    return cached->second.asset;
  if (error != nullptr) {
    const auto failed = m_failed.find(path);
    *error = failed != m_failed.end() ? failed->second
                                      : nx::format("'{}' did not load", path);
  }
  return {};
}

void SpineSystem::cache(const nx::string_view path,
                        const SkeletonAsset &asset) {
  cache(path, asset, source_stamp(asset.dependencies()));
}

void SpineSystem::cache(const nx::string_view path, const SkeletonAsset &asset,
                        const u64 stamp) {
  m_assets.insert_or_assign(nx::string(path), CachedAsset{asset, stamp});
}

bool SpineSystem::loading(const nx::string_view path) const noexcept {
  for (const LoadingSkeleton &load : m_loading)
    if (load.path == path)
      return true;
  return false;
}

void SpineSystem::bind_loads(nx::vfs::AsyncIoService &io,
                             nx::thread_pool &workers) {
  m_loads.bind(io, workers);
  m_async = true;
}

void SpineSystem::shutdown_loads() noexcept {
  for (const LoadingSkeleton &loading : m_loading)
    (void)m_loads.release(loading.handle);
  m_loading.clear();
  m_loads.shutdown();
  m_async = false;
}

void SpineSystem::want(const nx::string_view path) {
  if (m_assets.find(path) != m_assets.end() ||
      m_failed.find(path) != m_failed.end() || loading(path))
    return;
  if (!m_async) {
    nx::string why;
    if (!load_cached(path, &why).valid()) {
      nx::logw("spine: '{}' did not load: {}", path, why);
      m_failed.insert_or_assign(nx::string(path), std::move(why));
    }
    return;
  }
  start_load(path, {});
}

void SpineSystem::start_load(const nx::string_view path,
                             const std::optional<u64> reload) {
  const nx::vfs::AssetLoadHandle handle = m_loads.request(
      {.key = path, .generation = ++m_load_generation},
      SkeletonLoadPipeline::AcquireFn(
          [path = nx::string(path)](
              nx::vfs::AsyncIoContext &context, const nx::string_view,
              const nx::cancellation_token &cancellation) {
            cancellation.throw_if_requested();
            GatheredSkeleton gathered;
            ContextSpineReader reader(context);
            gathered.ok = gather_skeleton(path.view(), reader, gathered.source,
                                          gathered.error);
            return gathered;
          }),
      SkeletonLoadPipeline::PrepareFn(
          [](GatheredSkeleton &&gathered, const nx::string_view,
             const nx::cancellation_token &cancellation) {
            cancellation.throw_if_requested();
            PreparedSkeleton prepared;
            if (!gathered.ok) {
              prepared.error = std::move(gathered.error);
              return prepared;
            }
            prepared.ok = build_gathered_skeleton(
                gathered.source, {}, prepared.asset, prepared.error);
            return prepared;
          }));
  if (handle.valid())
    m_loading.push_back({nx::string(path), handle, reload});
}

void SpineSystem::take_loads() {
  if (m_loading.empty())
    return;
  m_loads.pump();
  for (usize i = 0; i < m_loading.size();) {
    LoadingSkeleton &loading = m_loading[i];
    const nx::vfs::AssetPipelineStage stage = m_loads.stage(loading.handle);
    if (in_flight(stage)) {
      ++i;
      continue;
    }
    nx::string why = "the load was cancelled";
    bool published = false;
    if (stage == nx::vfs::AssetPipelineStage::ReadyToPublish)
      (void)m_loads.publish(
          loading.handle,
          [&](PreparedSkeleton &&prepared, const nx::string_view, const u64) {
            if (!prepared.ok) {
              why = std::move(prepared.error);
              return false;
            }
            // Pages bind here, on the owner thread, as textures that arrive
            // late do.
            (void)spine2d::refresh_textures(prepared.asset, m_resolve);
            if (loading.reload.has_value()) {
              cache(loading.path.view(), prepared.asset, *loading.reload);
              (void)m_reload_failed.erase(loading.path);
              ++m_reloads_taken;
              nx::logd("spine: reloaded '{}'", loading.path);
            } else {
              cache(loading.path.view(), prepared.asset);
            }
            published = true;
            return true;
          });
    if (!published && loading.reload.has_value()) {
      nx::logw("spine: '{}' changed but its last valid generation remains: {}",
               loading.path, why);
      m_reload_failed.insert_or_assign(loading.path, std::move(why));
    } else if (!published) {
      nx::logw("spine: '{}' did not load: {}", loading.path, why);
      m_failed.insert_or_assign(loading.path, std::move(why));
    }
    (void)m_loads.release(loading.handle);
    m_loading[i] = std::move(m_loading.back());
    m_loading.pop_back();
  }
}

SpineComponent &SpineSystem::request(scene::registry_t &registry,
                                     const scene::Entity e,
                                     const nx::string_view path) {
  SpineComponent *component = registry.try_get<SpineComponent>(e);
  if (component == nullptr)
    component = &registry.emplace<SpineComponent>(e);
  if (component->source == path && component->asset.valid())
    return *component;
  component->source = nx::string(path);
  const auto cached = m_assets.find(path);
  component->asset =
      cached != m_assets.end() ? cached->second.asset : SkeletonAsset{};
  if (!component->asset.valid())
    want(path);
  return *component;
}

SpineInstance *SpineSystem::attach(scene::registry_t &registry,
                                   const scene::Entity e,
                                   const nx::string_view path,
                                   nx::string *error) {
  const SkeletonAsset asset = load_cached(path, error);
  if (!asset.valid())
    return nullptr;
  SpineComponent *component = registry.try_get<SpineComponent>(e);
  if (component == nullptr)
    component = &registry.emplace<SpineComponent>(e);
  component->asset = asset;
  component->source = nx::string(path);
  return &registry.emplace_or_replace<SpineInstance>(e, asset, e);
}

usize SpineSystem::reload_changed(scene::registry_t &registry) {
  scene::registry_t *const one[] = {&registry};
  return reload_changed(one);
}

usize SpineSystem::reload_changed(
    const std::span<scene::registry_t *const> registries) {
  m_failed.clear();
  usize count = 0;
  for (auto &[path, cached] : m_assets) {
    if (loading(path.view()))
      continue;
    const u64 changed = source_stamp(cached.asset.dependencies());
    if (changed == cached.stamp)
      continue;
    cached.stamp = changed;
    if (m_async) {
      start_load(path.view(), changed);
      ++count;
      continue;
    }

    SkeletonAsset fresh;
    nx::string error;
    if (!load_skeleton(path.view(), m_resolve, fresh, error)) {
      nx::logw("spine: '{}' changed but its last valid generation remains: {}",
               path, error);
      m_reload_failed.insert_or_assign(path, std::move(error));
      continue;
    }
    (void)m_reload_failed.erase(path);
    cached.asset = fresh;
    for (scene::registry_t *const registry : registries)
      registry->view<SpineComponent>().each(
          [&](const scene::Entity, SpineComponent &component) {
            if (component.source == path)
              component.asset = fresh;
          });
    ++count;
    nx::logd("spine: reloaded '{}'", path);
  }
  return count;
}

usize SpineSystem::refresh_textures() {
  usize changed = 0;
  for (auto &[_, cached] : m_assets)
    changed +=
        spine2d::refresh_textures(cached.asset, m_resolve) != 0 ? 1u : 0u;
  return changed;
}

usize SpineSystem::release_unused(scene::registry_t &registry) {
  scene::registry_t *const one[] = {&registry};
  return release_unused(one);
}

usize SpineSystem::release_unused(
    const std::span<scene::registry_t *const> registries) {
  usize released = 0;
  for (auto it = m_assets.begin(); it != m_assets.end();) {
    bool used = false;
    for (scene::registry_t *const registry : registries)
      registry->view<const SpineComponent>().each(
          [&](const scene::Entity, const SpineComponent &component) {
            // One still waiting for it takes it at its scene's next pose.
            used = used || component.asset.same_version(it->second.asset) ||
                   (!component.asset.valid() && component.source == it->first);
          });
    if (used) {
      ++it;
      continue;
    }
    it = m_assets.erase(it);
    ++released;
  }
  return released;
}

usize SpineSystem::textures_in_use(scene::registry_t &registry,
                                   nx::vector<nx::string_view> &out) const {
  usize components = 0;
  registry.view<const SpineComponent>().each(
      [&](const scene::Entity, const SpineComponent &component) {
        ++components;
        texture_paths(component.asset, out);
      });
  return components;
}

nx::string_view SpineSystem::failure(const nx::string_view path) const {
  if (const auto failed = m_failed.find(path); failed != m_failed.end())
    return failed->second.view();
  if (const auto stale = m_reload_failed.find(path);
      stale != m_reload_failed.end())
    return stale->second.view();
  return {};
}

void SpineSystem::clear_assets() {
  m_assets.clear();
  m_reload_failed.clear();
  m_resolve = {};
}

usize SpineSystem::update(scene::registry_t &registry,
                          const scene::AssetRegistry &assets, const f32 dt) {
  NX_PROFILE_ZONE("spine::update");
  const usize posed = pose_all(registry, assets, dt);
  m_events.clear();
  for (SpineInstance *const instance : m_posed)
    instance->take_events(m_events);
  return posed;
}

usize SpineSystem::pose(scene::registry_t &registry,
                        const scene::AssetRegistry &assets, const f32 dt) {
  NX_PROFILE_ZONE("spine::pose");
  const usize posed = pose_all(registry, assets, dt);
  for (SpineInstance *const instance : m_posed) {
    if (SpineEventLog *const log =
            registry.try_get<SpineEventLog>(instance->entity()))
      log->keep(instance->events());
    instance->clear_events();
  }
  return posed;
}

usize SpineSystem::pose_all(scene::registry_t &registry,
                            const scene::AssetRegistry &assets, const f32 dt) {
  take_loads();
  registry.view<SpineComponent>().each(
      [&](const scene::Entity, SpineComponent &component) {
        if (component.source.empty() ||
            (component.asset.valid() && m_reloads_taken == 0))
          return;
        if (const auto cached = m_assets.find(component.source);
            cached != m_assets.end())
          component.asset = cached->second.asset;
        else if (!component.asset.valid())
          want(component.source.view());
      });

  m_pending.clear();
  registry.view<const SpineComponent>().each(
      [&](const scene::Entity e, const SpineComponent &component) {
        const SpineInstance *const instance =
            registry.try_get<SpineInstance>(e);
        if ((component.asset.valid() &&
             (instance == nullptr || !instance->valid() ||
              !instance->uses(component.asset))) ||
            (!component.asset.valid() && instance != nullptr))
          m_pending.push_back(e);
      });
  for (const scene::Entity e : m_pending) {
    const SkeletonAsset &asset = registry.get<SpineComponent>(e).asset;
    if (asset.valid()) {
      if (SpineInstance *const instance = registry.try_get<SpineInstance>(e);
          instance != nullptr && instance->valid())
        (void)instance->rebind(asset);
      else
        registry.emplace_or_replace<SpineInstance>(e, asset, e);
    } else
      (void)registry.remove<SpineInstance>(e);
  }

  m_posed.clear();
  m_posed_data.clear();
  m_posed_steps.clear();
  registry.view<const SpineComponent, SpineInstance>().each(
      [&](const scene::Entity e, const SpineComponent &component,
          SpineInstance &instance) {
        if (!instance.valid())
          return;
        f32 step = dt * component.time_scale;
        if (auto *controller =
                registry.try_get<scene::AnimationGraphComponent>(e);
            controller != nullptr && !controller->clip_set.valid()) {
          const scene::AnimationGraph *const graph =
              assets.graph(controller->graph);
          if (graph != nullptr) {
            const auto duration = [&](const u32 slot, const u16, f32 &seconds) {
              return instance.animation_duration(graph->clip_slot_name(slot),
                                                 seconds);
            };
            scene::GraphTick tick;
            if (scene::update_animation_state_machine(*controller, *graph,
                                                      duration, step, tick)) {
              const scene::AnimationState *const state =
                  graph->state(controller->state);
              if (state != nullptr) {
                const f32 speed = state->speed * controller->speed;
                if (tick.entered != scene::INVALID_STATE)
                  (void)instance.play(
                      graph->clip_slot_name(state->clip_slot),
                      state->mode == scene::PlayMode::Loop, 0,
                      controller->blending() ? controller->blend_duration : 0.f,
                      speed, controller->time);
                else
                  (void)instance.set_speed(speed);
              }
              if (!controller->playing)
                step = 0.f;
            }
          }
        }
        m_posed.push_back(&instance);
        m_posed_data.push_back(&component);
        m_posed_steps.push_back(step);
      });

  const auto pose = [&](const usize i) {
    SpineInstance &instance = *m_posed[i];
    const f32 step = m_posed_steps[i];
    instance.animation()->update(step);
    instance.animation()->apply(*instance.skeleton());
    instance.skeleton()->update(step);
    instance.skeleton()->updateWorldTransform(::spine::Physics_Update);
  };

  if (m_threads != nullptr && m_posed.size() >= PARALLEL_THRESHOLD)
    m_threads->parallel_for(0, m_posed.size(), 0, pose);
  else
    for (usize i = 0; i < m_posed.size(); ++i)
      pose(i);
  return m_posed.size();
}

usize SpineSystem::update(scene::registry_t &registry, const f32 dt) {
  static const scene::AssetRegistry no_graph_assets;
  return update(registry, no_graph_assets, dt);
}

void SpineSystem::emit_range(EmitChunk &chunk, const usize begin,
                             const usize end, const SpineView &view) const {
  chunk.meshes.clear();
  if (chunk.renderer == nullptr)
    chunk.renderer = new ::spine::SkeletonRenderer();

  for (usize item = begin; item < end; ++item) {
    const SpineComponent &component = *m_emit_items[item].component;
    SpineInstance &instance = *m_emit_items[item].instance;
    const scene::WorldTransform2D &node = *m_emit_items[item].node;

    const bool premultiplied = instance.premultiplied();
    u32 batch = 0u;
    u32 material_offset = 0u;
    if (view.materials != nullptr && component.material != 0u) {
      batch = view.materials->batch_of(component.material);
      material_offset = view.materials->offset_of(component.material);
    }
    const u32 layer =
        nx::cast<u32>(nx::clamp(component.layer, -32768, 32767) + 32768);
    const u32 key =
        nx_make_sort_key(layer,
                         r2d::quantize_depth(node.world.columns[2][1],
                                             view.depth_min, view.depth_max),
                         0u);

    for (const ::spine::RenderCommand *command =
             chunk.renderer->render(*instance.skeleton());
         command != nullptr; command = command->next) {
      if (command->numVertices == 0 || command->numIndices == 0)
        continue;

      const bool additive = command->blendMode == ::spine::BlendMode_Additive;
      const usize vertices = nx::cast<usize>(command->numVertices);
      chunk.vertices.clear();
      chunk.vertices.reserve(vertices);
      for (usize i = 0; i < vertices; ++i) {
        const f32 x = command->positions[i * 2];
        const f32 y = command->positions[i * 2 + 1];
        r2d::MeshVertex vertex;
        vertex.position =
            float2(node.world.columns[0][0] * x + node.world.columns[1][0] * y +
                       node.world.columns[2][0],
                   node.world.columns[0][1] * x + node.world.columns[1][1] * y +
                       node.world.columns[2][1]);
        vertex.uv = float2(command->uvs[i * 2], command->uvs[i * 2 + 1]);
        vertex.color =
            tint(command->colors[i], component.color, premultiplied, additive);
        chunk.vertices.push_back(vertex);
      }

      const usize indices = nx::cast<usize>(command->numIndices);
      chunk.indices.clear();
      chunk.indices.reserve(indices);
      for (usize i = 0; i < indices; ++i)
        chunk.indices.push_back(nx::cast<u32>(command->indices[i]));

      // The atlas page holds its texture's word as spine's renderer object.
      const NxTexture2D<float4> texture =
          NxTexture2D<float4>::from_packed(nx::cast<u32>(
              reinterpret_cast<uintptr_t>(command->texture) & 0xFFFFFFFFu));
      const r2d::MeshBlend blend = blend_of(command->blendMode, premultiplied);

      // spine-cpp also splits where only the slot colour changes; colour is
      // per vertex here, so such a command joins the draw before it.
      r2d::MeshChannel &out = chunk.meshes;
      if (!out.draws.empty()) {
        r2d::MeshDraw &last = out.draws.back();
        if (last.texture == texture && last.blend == blend &&
            last.sort_key == key && last.camera == view.camera &&
            last.batch == batch && last.material == material_offset &&
            last.first_index + last.index_count == out.indices.size()) {
          const u32 base =
              nx::cast<u32>(out.vertices.size()) - last.vertex_offset;
          out.vertices.insert(out.vertices.end(), chunk.vertices.begin(),
                              chunk.vertices.end());
          for (const u32 index : chunk.indices)
            out.indices.push_back(index + base);
          last.index_count += nx::cast<u32>(chunk.indices.size());
          continue;
        }
      }

      r2d::MeshDraw &draw = out.append(chunk.vertices, chunk.indices);
      draw.texture = texture;
      draw.sort_key = key;
      draw.camera = view.camera;
      draw.blend = blend;
      draw.batch = batch;
      draw.material = material_offset;
    }
  }
}

usize SpineSystem::emit(scene::registry_t &registry, r2d::MeshChannel &out,
                        const SpineView &view) {
  NX_PROFILE_ZONE("spine::emit");

  m_emit_items.clear();
  registry
      .view<const SpineComponent, SpineInstance,
            const scene::WorldTransform2D>()
      .each([&](const scene::Entity, const SpineComponent &component,
                SpineInstance &instance, const scene::WorldTransform2D &node) {
        if (component.visible && instance.valid())
          m_emit_items.push_back({&component, &instance, &node});
      });
  const usize count = m_emit_items.size();
  if (count == 0)
    return 0;

  // Skeletons render into a buffer per chunk, then join the channel in their
  // original order, so the draws come out as they did from one thread.
  const bool parallel = m_threads != nullptr && m_threads->worker_count() > 0 &&
                        count >= PARALLEL_THRESHOLD;
  const usize chunks =
      parallel ? nx::min<usize>(count, m_threads->worker_count() + 1u) : 1u;
  if (m_emit_chunks.size() < chunks)
    m_emit_chunks.resize(chunks);
  const usize per_chunk = (count + chunks - 1) / chunks;
  const auto run = [&](const usize c) {
    NX_PROFILE_ZONE("spine::emit_range");
    const usize begin = nx::min(c * per_chunk, count);
    emit_range(m_emit_chunks[c], begin, nx::min(begin + per_chunk, count),
               view);
  };
  if (parallel)
    m_threads->parallel_for(0, chunks, 1, run);
  else
    run(0);

  usize appended = 0;
  for (usize c = 0; c < chunks; ++c) {
    const r2d::MeshChannel &local = m_emit_chunks[c].meshes;
    const u32 base_vertex = nx::cast<u32>(out.vertices.size());
    const u32 base_index = nx::cast<u32>(out.indices.size());
    out.vertices.insert(out.vertices.end(), local.vertices.begin(),
                        local.vertices.end());
    out.indices.insert(out.indices.end(), local.indices.begin(),
                       local.indices.end());
    for (r2d::MeshDraw draw : local.draws) {
      draw.first_index += base_index;
      draw.vertex_offset += base_vertex;
      out.draws.push_back(draw);
    }
    appended += local.draws.size();
  }
  return appended;
}

} // namespace nxe::spine2d
