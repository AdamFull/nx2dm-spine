
#include "core/foundation/math/names.h"
#include "framework/nxtest.h"

#include "fixture.h"

#include "core/foundation/platform/filesystem.h"
#include "core/foundation/threading/thread.h"
#include "core/foundation/threading/thread_pool.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/vfs.h"
#include "rendering/interop/2d/scene.h"
#include "rendering/render2d/material_system.h"
#include "rendering/render2d/scene_renderer.h"
#include "scene/animation/animation_graph.h"
#include "scene/asset/assets.h"
#include "spine/spine_assets.h"
#include "spine/spine_system.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

#include <spine/BlendMode.h>
#include <spine/Animation.h>
#include <spine/AnimationState.h>
#include <spine/SkeletonData.h>
#include <spine/SlotData.h>

namespace {

using namespace nxm::spine_test;

namespace spine2d = nxe::spine2d;
namespace scene = nxe::scene;
namespace r2d = nxe::r2d;

struct Loaded {
  explicit Loaded(const nx::string_view atlas = ATLAS_PMA,
                  const NxTexture2D<float4> texture =
                      NxTexture2D<float4>::from_indices(7, 1)) {
    nx::vfs::initialize();
    m_device = nx::vfs::make_host_device(
        nx::fs::path_view(nxm::spine_test::fixture_dir()));
    if (m_device == nullptr)
      return;
    nx::vfs::mount("/", m_device);
    nx::string error;
    m_ok = spine2d::load_skeleton(
        SKELETON, atlas,
        spine2d::TextureResolver(
            [texture](nx::string_view, bool) { return texture; }),
        asset, error);
  }
  ~Loaded() {
    asset = spine2d::SkeletonAsset();
    nx::vfs::shutdown();
  }

  Loaded(const Loaded &) = delete;
  Loaded &operator=(const Loaded &) = delete;

  [[nodiscard]] bool ok() const noexcept { return m_ok; }

  spine2d::SkeletonAsset asset;
  nx::vfs::Device *m_device = nullptr;
  bool m_ok = false;
};

[[nodiscard]] scene::registry_t bare_registry() {
  scene::registry_t registry;
  registry.register_component<scene::WorldTransform2D>(
      {.name = "WorldTransform2D"});
  spine2d::SpineSystem::register_components(registry);
  return registry;
}

scene::Entity place(scene::registry_t &registry, spine2d::SpineSystem &system,
                    const spine2d::SkeletonAsset &asset, const float2 at,
                    const nx::string_view animation = "walk") {
  const scene::Entity e = registry.create();
  scene::WorldTransform2D &world = registry.emplace<scene::WorldTransform2D>(e);
  world.world.columns[2][0] = at.x;
  world.world.columns[2][1] = at.y;
  system.attach(registry, e, asset).play(animation);
  return e;
}

[[nodiscard]] float2 centroid(const r2d::MeshChannel &channel) {
  float2 sum(0.f);
  for (const r2d::MeshVertex &v : channel.vertices)
    sum += v.position;
  return channel.vertices.empty()
             ? sum
             : sum / nx::cast<f32>(channel.vertices.size());
}
}

TEST_CASE("spine: skeletons emitted on the pool match one thread exactly") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  nx::thread_pool pool;
  const auto emit = [&](nx::thread_pool *threads, r2d::MeshChannel &out) {
    scene::registry_t registry = bare_registry();
    spine2d::SpineSystem system(threads);
    for (u32 i = 0; i < 24; ++i)
      place(registry, system, loaded.asset,
            {nx::cast<f32>(i) * 50.f, nx::cast<f32>(i % 5) * 30.f},
            i % 2 != 0 ? "run" : "walk");
    REQUIRE(system.update(registry, 0.37f) == 24u);
    return system.emit(registry, out, {});
  };

  r2d::MeshChannel serial, parallel;
  const usize serial_draws = emit(nullptr, serial);
  const usize parallel_draws = emit(&pool, parallel);

  REQUIRE(serial_draws >= 24u);
  CHECK(parallel_draws == serial_draws);
  REQUIRE(parallel.draws.size() == serial.draws.size());
  REQUIRE(parallel.vertices.size() == serial.vertices.size());
  REQUIRE(parallel.indices.size() == serial.indices.size());
  usize mismatched = 0;
  for (usize i = 0; i < serial.draws.size(); ++i) {
    const r2d::MeshDraw &a = serial.draws[i];
    const r2d::MeshDraw &b = parallel.draws[i];
    if (a.first_index != b.first_index || a.index_count != b.index_count ||
        a.vertex_offset != b.vertex_offset || a.texture != b.texture ||
        a.sort_key != b.sort_key || a.blend != b.blend)
      ++mismatched;
  }
  for (usize i = 0; i < serial.vertices.size(); ++i)
    if (serial.vertices[i].position != parallel.vertices[i].position ||
        serial.vertices[i].uv != parallel.vertices[i].uv ||
        serial.vertices[i].color != parallel.vertices[i].color)
      ++mismatched;
  for (usize i = 0; i < serial.indices.size(); ++i)
    if (serial.indices[i] != parallel.indices[i])
      ++mismatched;
  CHECK(mismatched == 0u);
}

TEST_CASE("spine: a posed skeleton becomes mesh draws") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  place(registry, system, loaded.asset, {0.f, 0.f});

  CHECK(system.update(registry, 0.1f) == 1u);

  r2d::MeshChannel channel;
  const usize draws = system.emit(registry, channel, {});
  REQUIRE(draws > 0u);
  CHECK(channel.draws.size() == draws);
  CHECK(!channel.vertices.empty());

  for (const r2d::MeshDraw &draw : channel.draws) {
    CHECK(draw.index_count % 3u == 0u);
    const usize end = nx::cast<usize>(draw.first_index) + draw.index_count;
    REQUIRE(end <= channel.indices.size());
    u32 highest = 0;
    for (usize i = draw.first_index; i < end; ++i)
      highest = nx::max(highest, channel.indices[i]);
    CHECK(nx::cast<usize>(draw.vertex_offset) + highest <
          channel.vertices.size());
  }
}

TEST_CASE("spine: a component's material rides every draw") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  system.update(registry, 0.1f);

  r2d::MaterialSystem materials;
  materials.init();
  const r2d::MaterialInstanceId mat = materials.load_json(
      R"({"domain": "mesh2d", "shader": "mesh_grayscale", "blend": "alpha"})");
  REQUIRE(mat != materials.plain());
  registry.get<spine2d::SpineComponent>(e).material = mat;

  spine2d::SpineView view;
  view.materials = &materials;
  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, view) > 0u);

  const u32 batch = materials.batch_of(mat);
  const u32 offset = materials.offset_of(mat);
  REQUIRE(batch != 0u);
  for (const r2d::MeshDraw &draw : channel.draws) {
    CHECK(draw.batch == batch);
    CHECK(draw.material == offset);
  }

  r2d::MeshChannel plain;
  REQUIRE(system.emit(registry, plain, {}) > 0u);
  for (const r2d::MeshDraw &draw : plain.draws)
    CHECK(draw.batch == 0u);
}

TEST_CASE("spine: every draw of one skeleton carries the same key") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 3.f});
  registry.get<spine2d::SpineComponent>(e).layer = 5;

  loaded.asset.data()->getSlots()[26]->setBlendMode(
      ::spine::BlendMode_Multiply);
  system.update(registry, 0.1f);

  const spine2d::SpineView view{2u, -1024.f, 1024.f};
  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, view) > 1u);

  const u32 expected = nx_make_sort_key(
      nx::cast<u32>(5 + 32768),
      r2d::quantize_depth(3.f, view.depth_min, view.depth_max), 0u);
  for (const r2d::MeshDraw &draw : channel.draws) {
    CHECK(draw.sort_key == expected);
    CHECK(draw.camera == 2u);
    CHECK(draw.texture == NxTexture2D<float4>::from_indices(7, 1));
  }

  usize multiply = 0;
  for (const r2d::MeshDraw &draw : channel.draws)
    if (draw.blend == r2d::MeshBlend::Multiply)
      ++multiply;
  CHECK(multiply == 1u);
  loaded.asset.data()->getSlots()[26]->setBlendMode(::spine::BlendMode_Normal);
}

TEST_CASE("spine: a premultiplied additive slot stays in the skeleton's draw") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  REQUIRE(registry.get<spine2d::SpineInstance>(e).premultiplied());

  const auto clear_alpha = [](const r2d::MeshChannel &channel) {
    usize count = 0;
    for (const r2d::MeshVertex &vertex : channel.vertices)
      if ((vertex.color >> 24) == 0u && (vertex.color & 0x00FFFFFFu) != 0u)
        ++count;
    return count;
  };

  system.update(registry, 0.1f);
  r2d::MeshChannel plain;
  const usize plain_draws = system.emit(registry, plain, {});
  REQUIRE(plain_draws > 0u);

  loaded.asset.data()->getSlots()[26]->setBlendMode(
      ::spine::BlendMode_Additive);
  system.update(registry, 0.f);
  r2d::MeshChannel folded;
  CHECK(system.emit(registry, folded, {}) == plain_draws);
  loaded.asset.data()->getSlots()[26]->setBlendMode(::spine::BlendMode_Normal);

  for (const r2d::MeshDraw &draw : folded.draws)
    CHECK(draw.blend == r2d::MeshBlend::NormalPremultiplied);
  CHECK(folded.vertices.size() == plain.vertices.size());
  CHECK(clear_alpha(folded) > clear_alpha(plain));
}

TEST_CASE("spine: two skeletons sort by layer, then by depth") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity front = place(registry, system, loaded.asset, {0.f, 8.f});
  place(registry, system, loaded.asset, {0.f, 0.f});
  registry.get<spine2d::SpineComponent>(front).layer = 1;
  system.update(registry, 0.1f);

  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, {}) > 0u);

  nx::vector<r2d::MeshDraw> sorted(channel.draws.begin(), channel.draws.end());
  r2d::sort_draws(sorted);
  const u32 back_key = sorted.front().sort_key;
  const u32 front_key = sorted.back().sort_key;
  CHECK(back_key < front_key);
  CHECK(nx_sort_key_layer(front_key) == nx::cast<u16>(1 + 32768));
  CHECK(nx_sort_key_layer(back_key) == nx::cast<u16>(32768));
}

TEST_CASE("spine: the node's transform is what places the skeleton") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  system.update(registry, 0.1f);

  r2d::MeshChannel at_origin;
  REQUIRE(system.emit(registry, at_origin, {}) > 0u);

  registry.get<scene::WorldTransform2D>(e).world.columns[2][0] = 100.f;
  r2d::MeshChannel moved;
  REQUIRE(system.emit(registry, moved, {}) > 0u);
  REQUIRE(moved.vertices.size() == at_origin.vertices.size());
  for (usize i = 0; i < moved.vertices.size(); ++i) {
    CHECK(moved.vertices[i].position.x ==
          nxtest::Approx(at_origin.vertices[i].position.x + 100.f));
    CHECK(moved.vertices[i].position.y ==
          nxtest::Approx(at_origin.vertices[i].position.y));
  }

  registry.get<scene::WorldTransform2D>(e).world.columns[2][0] = 0.f;
  registry.get<scene::WorldTransform2D>(e).world.columns[0][0] = 0.5f;
  registry.get<scene::WorldTransform2D>(e).world.columns[1][1] = 0.5f;
  r2d::MeshChannel scaled;
  REQUIRE(system.emit(registry, scaled, {}) > 0u);
  CHECK(centroid(scaled).y == nxtest::Approx(centroid(at_origin).y * 0.5f));
}

TEST_CASE("spine: an animation actually moves the pose") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  place(registry, system, loaded.asset, {0.f, 0.f});
  system.update(registry, 0.f);

  r2d::MeshChannel first;
  REQUIRE(system.emit(registry, first, {}) > 0u);

  system.update(registry, 0.5f);
  r2d::MeshChannel later;
  REQUIRE(system.emit(registry, later, {}) > 0u);
  REQUIRE(later.vertices.size() == first.vertices.size());

  usize moved = 0;
  for (usize i = 0; i < later.vertices.size(); ++i)
    if (later.vertices[i].position != first.vertices[i].position)
      ++moved;
  CHECK(moved > later.vertices.size() / 4);
}

TEST_CASE("spine: time_scale is what a frozen character is frozen by") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  registry.get<spine2d::SpineComponent>(e).time_scale = 0.f;
  system.update(registry, 0.f);

  r2d::MeshChannel first;
  REQUIRE(system.emit(registry, first, {}) > 0u);
  system.update(registry, 0.5f);
  r2d::MeshChannel later;
  REQUIRE(system.emit(registry, later, {}) > 0u);

  REQUIRE(later.vertices.size() == first.vertices.size());
  for (usize i = 0; i < later.vertices.size(); ++i)
    CHECK(later.vertices[i].position == first.vertices[i].position);
}

TEST_CASE("spine: a premultiplied atlas picks a different blend and colour") {
  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  r2d::MeshChannel premultiplied;
  r2d::MeshChannel straight;

  {
    const Loaded loaded(ATLAS_PMA);
    NX_REQUIRE_FIXTURE();
    REQUIRE(loaded.ok());
    REQUIRE(loaded.asset.premultiplied());
    const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
    registry.get<spine2d::SpineComponent>(e).color = {1.f, 1.f, 1.f, 0.5f};
    system.update(registry, 0.1f);
    REQUIRE(system.emit(registry, premultiplied, {}) > 0u);
    registry.clear();
  }

  {
    const Loaded loaded(ATLAS_STRAIGHT);
    NX_REQUIRE_FIXTURE();
    REQUIRE(loaded.ok());
    REQUIRE_FALSE(loaded.asset.premultiplied());
    const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
    registry.get<spine2d::SpineComponent>(e).color = {1.f, 1.f, 1.f, 0.5f};
    system.update(registry, 0.1f);
    REQUIRE(system.emit(registry, straight, {}) > 0u);
    registry.clear();
  }

  CHECK(premultiplied.draws[0].blend == r2d::MeshBlend::NormalPremultiplied);
  CHECK(straight.draws[0].blend == r2d::MeshBlend::Normal);

  const u32 pma_colour = premultiplied.vertices[0].color;
  const u32 straight_colour = straight.vertices[0].color;
  CHECK((pma_colour >> 24) == (straight_colour >> 24));
  CHECK((pma_colour & 0xFFu) < (straight_colour & 0xFFu));
}

TEST_CASE("spine: a page nobody could back draws untextured") {
  NX_REQUIRE_FIXTURE();
  nx::vfs::initialize();
  nx::vfs::Device *const device = nx::vfs::make_host_device(
      nx::fs::path_view(nxm::spine_test::fixture_dir()));
  REQUIRE(device != nullptr);
  nx::vfs::mount("/", device);

  spine2d::SkeletonAsset asset;
  nx::string error;
  REQUIRE(spine2d::load_skeleton(SKELETON, ATLAS_PMA, {}, asset, error));

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  place(registry, system, asset, {0.f, 0.f});
  system.update(registry, 0.1f);

  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, {}) > 0u);
  for (const r2d::MeshDraw &draw : channel.draws)
    CHECK(draw.texture.texture_index() == NX_TEXTURE_NONE);

  registry.clear();
  asset = spine2d::SkeletonAsset();
  nx::vfs::shutdown();
}

TEST_CASE("spine: an invisible character emits nothing") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  system.update(registry, 0.1f);

  registry.get<spine2d::SpineComponent>(e).visible = false;
  r2d::MeshChannel channel;
  CHECK(system.emit(registry, channel, {}) == 0u);
  CHECK(channel.empty());

  CHECK(system.update(registry, 0.1f) == 1u);
}

TEST_CASE("spine: a component that arrived without a pose gets one") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = registry.create();
  registry.emplace<scene::WorldTransform2D>(e);
  registry.emplace<spine2d::SpineComponent>(e).asset = loaded.asset;
  CHECK_FALSE(registry.has<spine2d::SpineInstance>(e));

  CHECK(system.update(registry, 0.1f) == 1u);
  REQUIRE(registry.has<spine2d::SpineInstance>(e));
  CHECK(registry.get<spine2d::SpineInstance>(e).valid());

  r2d::MeshChannel channel;
  CHECK(system.emit(registry, channel, {}) > 0u);
}

TEST_CASE("spine: a component and pose retain their asset version") {
  Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  REQUIRE(registry.get<spine2d::SpineInstance>(e).play("walk"));

  loaded.asset = {};
  CHECK(registry.get<spine2d::SpineComponent>(e).asset.valid());
  CHECK(system.update(registry, 0.1f) == 1u);

  r2d::MeshChannel channel;
  CHECK(system.emit(registry, channel, {}) > 0u);
}

TEST_CASE("spine: replacing a component asset rebuilds a coherent pose") {
  Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  REQUIRE(registry.get<spine2d::SpineInstance>(e).premultiplied());

  spine2d::SkeletonAsset replacement;
  nx::string error;
  REQUIRE(spine2d::load_skeleton(
      SKELETON, ATLAS_STRAIGHT,
      spine2d::TextureResolver([](nx::string_view, bool) {
        return NxTexture2D<float4>::from_indices(8, 1);
      }),
      replacement, error));
  REQUIRE_FALSE(replacement.premultiplied());

  registry.get<spine2d::SpineComponent>(e).asset = replacement;
  CHECK(system.update(registry, 0.1f) == 1u);
  const spine2d::SpineInstance &instance =
      registry.get<spine2d::SpineInstance>(e);
  CHECK(instance.uses(replacement));
  CHECK_FALSE(instance.premultiplied());

  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, {}) > 0u);
  CHECK(channel.draws[0].blend == r2d::MeshBlend::Normal);
}

TEST_CASE("spine: clearing a component asset removes its stale pose") {
  Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f});
  REQUIRE(registry.has<spine2d::SpineInstance>(e));

  registry.get<spine2d::SpineComponent>(e).asset = {};
  CHECK(system.update(registry, 0.1f) == 0u);
  CHECK_FALSE(registry.has<spine2d::SpineInstance>(e));
}

TEST_CASE("spine: an invalid component cannot retain a runtime pose") {
  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = registry.create();
  registry.emplace<spine2d::SpineComponent>(e);
  registry.emplace<spine2d::SpineInstance>(e);
  REQUIRE(registry.has<spine2d::SpineInstance>(e));

  CHECK(system.update(registry, 0.1f) == 0u);
  CHECK_FALSE(registry.has<spine2d::SpineInstance>(e));
}

TEST_CASE("spine: a track stopped with a fade mixes out to the setup pose, one "
          "stopped without keeps its last") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const auto shape = [&] {
    r2d::MeshChannel channel;
    REQUIRE(system.emit(registry, channel, {}) > 0u);
    return channel;
  };
  const auto apart = [](const r2d::MeshChannel &a, const r2d::MeshChannel &b) {
    REQUIRE(a.vertices.size() == b.vertices.size());
    f32 most = 0.f;
    for (usize i = 0; i < a.vertices.size(); ++i)
      most = std::max(most, nx::math::length(a.vertices[i].position -
                                             b.vertices[i].position));
    return most;
  };

  const scene::Entity e = place(registry, system, loaded.asset, {0.f, 0.f}, "");
  spine2d::SpineInstance &instance = registry.get<spine2d::SpineInstance>(e);
  system.update(registry, 0.f);
  const r2d::MeshChannel setup = shape();

  REQUIRE(instance.play("walk"));
  system.update(registry, 0.5f);
  const r2d::MeshChannel walking = shape();
  const f32 stride = apart(walking, setup);
  REQUIRE(stride > 0.01f);

  instance.stop();
  system.update(registry, 0.5f);
  CHECK(apart(shape(), walking) < 1e-5f);

  REQUIRE(instance.play("walk", true, 0, 0.f, 0.f, 0.5f));
  system.update(registry, 0.f);
  instance.stop(0, 0.4f);
  system.update(registry, 0.f);
  system.update(registry, 0.2f);
  const f32 halfway = apart(shape(), setup);
  CHECK(halfway > 0.1f * stride);
  CHECK(halfway < 0.9f * stride);
  system.update(registry, 0.3f);
  system.update(registry, 0.1f);
  CHECK(apart(shape(), setup) < 1e-4f);
  // Spine clears a finished track in the update after its last mix.
  system.update(registry, 0.1f);
  CHECK(instance.animation()->getTrack(0) == nullptr);
}

TEST_CASE("spine: an animation the skeleton does not have is refused") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = registry.create();
  registry.emplace<scene::WorldTransform2D>(e);
  spine2d::SpineInstance &instance = system.attach(registry, e, loaded.asset);

  CHECK_FALSE(instance.play("no-such-animation"));
  CHECK_FALSE(instance.queue("no-such-animation"));
  CHECK_FALSE(instance.play(""));
  CHECK_FALSE(instance.queue(""));
  f32 duration = 0.f;
  CHECK_FALSE(instance.animation_duration("", duration));
  CHECK_FALSE(instance.set_skin(""));
  CHECK_FALSE(loaded.asset.has_animation(""));
  CHECK(instance.play("walk"));
  CHECK(instance.queue("jump", false, 0.5f));
  CHECK_FALSE(instance.set_skin("no-such-skin"));
}

TEST_CASE("spine: an engine graph transitions and mixes native animations") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  registry.register_component<scene::AnimationGraphComponent>(
      {.name = "AnimationGraphComponent"});
  spine2d::SpineSystem system;
  const scene::Entity entity = registry.create();
  registry.emplace<scene::WorldTransform2D>(entity);
  system.attach(registry, entity, loaded.asset);

  scene::AnimationGraph graph;
  graph.add_parameter("jump", 0.f);
  const u16 walk = nx::cast<u16>(
      graph.add_state("walk", graph.add_clip_slot("walk")));
  const u16 jump = nx::cast<u16>(
      graph.add_state("jump", graph.add_clip_slot("jump"), 1.f,
                      scene::PlayMode::Once));
  const scene::TransitionCondition go[] = {
      {0, scene::Compare::Greater, 0.5f}};
  graph.add_transition(walk, jump, go, 0.3f);
  scene::AssetRegistry assets;
  const scene::GraphHandle graph_handle = assets.add_graph(std::move(graph));
  scene::AnimationGraphComponent controller;
  controller.graph = graph_handle;
  controller.clip_set = scene::INVALID_CLIP_SET;
  registry.emplace<scene::AnimationGraphComponent>(entity, controller);

  REQUIRE(system.update(registry, assets, 0.f) == 1u);
  auto *entry = registry.get<spine2d::SpineInstance>(entity)
                    .animation()
                    ->getTrack(0);
  REQUIRE(entry != nullptr);
  CHECK(nx::string_view(entry->getAnimation().getName().buffer()) == "walk");

  registry.get<scene::AnimationGraphComponent>(entity).params[0] = 1.f;
  REQUIRE(system.update(registry, assets, 0.016f) == 1u);
  entry = registry.get<spine2d::SpineInstance>(entity).animation()->getTrack(0);
  REQUIRE(entry != nullptr);
  CHECK(nx::string_view(entry->getAnimation().getName().buffer()) == "jump");
  CHECK(entry->getMixDuration() == nxtest::Approx(0.3f));
}

TEST_CASE("spine: many skeletons pose the same way across a pool") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  constexpr usize COUNT = spine2d::SpineSystem::PARALLEL_THRESHOLD * 4;

  nx::thread_pool pool({.thread_count = 4});

  scene::registry_t serial_registry = bare_registry();
  spine2d::SpineSystem serial;
  scene::registry_t pooled_registry = bare_registry();
  spine2d::SpineSystem pooled(&pool);
  for (usize i = 0; i < COUNT; ++i) {
    place(serial_registry, serial, loaded.asset, {0.f, 0.f});
    place(pooled_registry, pooled, loaded.asset, {0.f, 0.f});
  }

  CHECK(serial.update(serial_registry, 0.25f) == COUNT);
  CHECK(pooled.update(pooled_registry, 0.25f) == COUNT);

  r2d::MeshChannel one;
  r2d::MeshChannel many;
  REQUIRE(serial.emit(serial_registry, one, {}) > 0u);
  REQUIRE(pooled.emit(pooled_registry, many, {}) > 0u);

  REQUIRE(many.vertices.size() == one.vertices.size());
  for (usize i = 0; i < many.vertices.size(); ++i)
    CHECK(many.vertices[i].position == one.vertices[i].position);
}

TEST_CASE("spine: a skeleton stands up from its node, not down") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  place(registry, system, loaded.asset, {0.f, 0.f});
  system.update(registry, 0.1f);

  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, {}) > 0u);

  float2 lo(1e30f);
  float2 hi(-1e30f);
  for (const r2d::MeshVertex &v : channel.vertices) {
    lo = nx::math::min(lo, v.position);
    hi = nx::math::max(hi, v.position);
  }
  CHECK(hi.y > 500.f);
  CHECK(lo.y > -100.f);
  CHECK(hi.x - lo.x > 200.f);
  CHECK(hi.y - lo.y > hi.x - lo.x);
}

TEST_CASE("spine: a cached skeleton no component uses is let go, with its "
          "pages") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const auto attach = [&] {
    const scene::Entity e = registry.create();
    registry.emplace<scene::WorldTransform2D>(e);
    nx::string error;
    REQUIRE(system.attach(registry, e, BUNDLE, &error) != nullptr);
    return e;
  };
  const auto pages = [&] {
    nx::vector<nx::string_view> paths;
    (void)system.textures_in_use(registry, paths);
    return paths.size();
  };

  const scene::Entity first = attach();
  const scene::Entity second = attach();
  const usize per_skeleton = pages() / 2u;
  REQUIRE(per_skeleton >= 1u);
  CHECK(system.release_unused(registry) == 0u);

  registry.destroy(first);
  CHECK(system.release_unused(registry) == 0u);
  CHECK(pages() == per_skeleton);

  // Attached by its asset rather than its path, it still holds the cache.
  const scene::Entity by_asset = registry.create();
  registry.emplace<scene::WorldTransform2D>(by_asset);
  (void)system.attach(registry, by_asset, system.load(BUNDLE));
  registry.destroy(second);
  CHECK(system.release_unused(registry) == 0u);

  registry.destroy(by_asset);
  CHECK(pages() == 0u);
  CHECK(system.release_unused(registry) == 1u);
  CHECK(system.release_unused(registry) == 0u);

  const scene::Entity again = attach();
  CHECK(registry.get<spine2d::SpineComponent>(again).asset.valid());
  CHECK(pages() == per_skeleton);
}

TEST_CASE("spine: a bound system reloads a changed skeleton off the frame, "
          "keeping the last valid one through a malformed edit") {
  NX_REQUIRE_FIXTURE();
  namespace fs = std::filesystem;
  const fs::path root =
      fs::temp_directory_path() /
      nx::format("nx_spine_reload_{}", nx::this_thread::os_id()).c_str();
  std::error_code ignored;
  fs::remove_all(root, ignored);
  const fs::path dir = root / "spine/spineboy/export";
  fs::create_directories(dir);
  fs::copy(fs::path(nxm::spine_test::fixture_dir().data()) /
               "spine/spineboy/export",
           dir, fs::copy_options::overwrite_existing);
  const fs::path bundle = dir / "spineboy.nxspine";
  std::string original;
  {
    std::ifstream in(bundle, std::ios::binary);
    original.assign(std::istreambuf_iterator<char>(in), {});
  }
  REQUIRE_FALSE(original.empty());
  const auto rewrite = [&](const std::string &bytes, const int seconds) {
    const fs::file_time_type when = fs::last_write_time(bundle);
    {
      std::ofstream out(bundle, std::ios::binary | std::ios::trunc);
      out.write(bytes.data(), nx::cast<std::streamsize>(bytes.size()));
    }
    fs::last_write_time(bundle, when + std::chrono::seconds(seconds));
  };

  nx::vfs::initialize();
  nx::vfs::Device *const host =
      nx::vfs::make_host_device(nx::fs::path_view(root.string().c_str()));
  REQUIRE(host != nullptr);
  REQUIRE(nx::vfs::mount("/", host));
  {
    nx::thread_pool io_threads(
        {.thread_count = 1, .name = "nx-test-io", .blocking_threads = 2});
    nx::thread_pool workers({.thread_count = 2});
    nx::vfs::AsyncIoService io(io_threads, {.max_concurrent_requests = 2});
    scene::registry_t registry = bare_registry();
    spine2d::SpineSystem system;
    system.set_texture_resolver(
        spine2d::TextureResolver([](nx::string_view, bool) {
          return NxTexture2D<float4>::from_indices(7, 1);
        }));
    system.bind_loads(io, workers);
    const auto settle = [&] {
      for (u32 frame = 0; frame < 2000; ++frame) {
        (void)system.update(registry, 1.f / 60.f);
        if (system.loads_in_flight() == 0)
          return;
        nx::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    };

    const scene::Entity e = registry.create();
    registry.emplace<scene::WorldTransform2D>(e);
    (void)system.request(registry, e, BUNDLE);
    settle();
    const spine2d::SkeletonAsset first =
        registry.get<spine2d::SpineComponent>(e).asset;
    REQUIRE(first.valid());
    CHECK(system.reload_changed(registry) == 0u);

    rewrite("not a spine bundle", 2);
    CHECK(system.reload_changed(registry) == 1u);
    CHECK(system.loads_in_flight() == 1u);
    CHECK(system.reload_changed(registry) == 0u);
    settle();
    CHECK(registry.get<spine2d::SpineComponent>(e).asset.same_version(first));
    CHECK_FALSE(system.failure(BUNDLE).empty());
    CHECK_FALSE(system.failed(BUNDLE));

    rewrite(original, 4);
    CHECK(system.reload_changed(registry) == 1u);
    CHECK(registry.get<spine2d::SpineComponent>(e).asset.same_version(first));
    settle();
    const spine2d::SkeletonAsset second =
        registry.get<spine2d::SpineComponent>(e).asset;
    REQUIRE(second.valid());
    CHECK_FALSE(second.same_version(first));
    CHECK(second.bone_count() == first.bone_count());
    CHECK(system.failure(BUNDLE).empty());
    const spine2d::SpineInstance *const instance =
        registry.try_get<spine2d::SpineInstance>(e);
    REQUIRE(instance != nullptr);
    CHECK(instance->uses(second));
    CHECK(system.reload_changed(registry) == 0u);

    system.shutdown_loads();
    registry.clear();
  }
  nx::vfs::shutdown();
  fs::remove_all(root, ignored);
}

TEST_CASE("spine: a page that arrives after the load is drawn, not reloaded") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const NxTexture2D<float4> none = NxTexture2D<float4>::none();
  const NxTexture2D<float4> page = NxTexture2D<float4>::from_indices(5, 1);
  NxTexture2D<float4> answer = none;
  system.set_texture_resolver(spine2d::TextureResolver(
      [&answer](nx::string_view, bool) { return answer; }));

  const scene::Entity e = registry.create();
  registry.emplace<scene::WorldTransform2D>(e);
  nx::string error;
  spine2d::SpineInstance *const instance =
      system.attach(registry, e, BUNDLE, &error);
  REQUIRE(instance != nullptr);
  (void)instance->play("walk");
  const spine2d::SkeletonAsset first =
      registry.get<spine2d::SpineComponent>(e).asset;

  const auto textures_drawn = [&] {
    (void)system.update(registry, 0.1f);
    r2d::MeshChannel channel;
    CHECK(system.emit(registry, channel, {}) > 0u);
    nx::vector<NxTexture2D<float4>> seen;
    for (const r2d::MeshDraw &draw : channel.draws)
      if (std::find(seen.begin(), seen.end(), draw.texture) == seen.end())
        seen.push_back(draw.texture);
    return seen;
  };
  CHECK(textures_drawn() == nx::vector<NxTexture2D<float4>>{none});
  CHECK(system.refresh_textures() == 0u);

  answer = page;
  CHECK(system.refresh_textures() == 1u);
  CHECK(system.refresh_textures() == 0u);
  CHECK(textures_drawn() == nx::vector<NxTexture2D<float4>>{page});
  CHECK(registry.get<spine2d::SpineComponent>(e).asset.same_version(first));
}

TEST_CASE("spine: a skeleton is picked where it draws, and not beside it") {
  const Loaded loaded;
  NX_REQUIRE_FIXTURE();
  REQUIRE(loaded.ok());

  scene::registry_t registry = bare_registry();
  spine2d::SpineSystem system;
  const scene::Entity e = place(registry, system, loaded.asset, {40.f, 10.f});
  REQUIRE(system.update(registry, 0.1f) == 1u);
  r2d::MeshChannel channel;
  REQUIRE(system.emit(registry, channel, {}) > 0u);
  // The middle of the first triangle it draws.
  const r2d::MeshDraw &draw = channel.draws.front();
  REQUIRE(draw.index_count >= 3u);
  float2 inside{0.f, 0.f};
  for (u32 i = 0; i < 3u; ++i)
    inside += float2(channel
                         .vertices[draw.vertex_offset +
                                   channel.indices[draw.first_index + i]]
                         .position);
  inside /= 3.f;

  nx::vector<scene::Entity> found;
  const auto collect = [&](const scene::Entity hit, i32) {
    found.push_back(hit);
  };
  system.pick(registry, inside, collect);
  REQUIRE(found.size() == 1u);
  CHECK(found.front() == e);
  found.clear();
  system.pick(registry, {-5000.f, -5000.f}, collect);
  CHECK(found.empty());
  system.pick_within(registry, inside - float2(0.01f), inside + float2(0.01f),
                     collect);
  REQUIRE(found.size() == 1u);
  CHECK(found.front() == e);
  found.clear();

  registry.get<spine2d::SpineComponent>(e).visible = false;
  system.pick(registry, inside, collect);
  CHECK(found.empty());
}
