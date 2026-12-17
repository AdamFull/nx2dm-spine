#include "app/rendering/frame_capture_runtime.h"
#include "framework/nxtest.h"
#include "rendering/owned_device.h"

#include "fixture.h"

#include "engine/stub_platform.h"

#include "app/engine.h"
#if NX_WITH_EDITOR
#include "app/debug/editor_host.h"
#endif
#include "app/module_system/module.h"
#include "core/foundation/threading/thread.h"
#include "core/foundation/vfs/vfs.h"
#include "spine/spine_asset_preview.h"
#include "spine/spine_assets.h"
#include "spine/spine_module.h"

#include <spine/AnimationState.h>
#include <spine/SkeletonData.h>
#include <spine/Skin.h>
#include <spine/SlotData.h>

#include <chrono>
#include <cmath>
#include <optional>

namespace gfx = nx::gfx;

namespace {

using namespace nxe;
using namespace nxm::spine_test;

void quiet_configure(EngineConfig &config) {
  config.calibrate = false;
  config.action_map = {};
  config.physics_rules = {};
  config.audio = false;
  // Read back, so a test can see what a window drew.
  config.offscreen_render = true;
  config.swapchain_format = gfx::format::RGBA8_UNORM;
}

struct Harness {
  test::StubPlatform platform;
  std::unique_ptr<Engine> engine;
  bool ready = false;

  Harness() {
    engine = std::make_unique<Engine>(Game{.configure = quiet_configure});
    for (const ModuleFactory factory : enabled_module_factories())
      engine->add_module(factory());
    platform.set_assets_path(NX_TEST_RUNTIME_DIR);
    rt::AppConfig config;
    engine->configure(config);
    ready = engine->on_create(platform);
  }
  ~Harness() {
    if (engine && ready)
      engine->on_destroy();
  }

  Harness(const Harness &) = delete;
  Harness &operator=(const Harness &) = delete;
};

#if NX_WITH_EDITOR
/// @p state's list named @p name; null for none.
[[nodiscard]] const AssetPreviewList *list_named(const AssetPreviewState &state,
                                                 const nx::string_view name) {
  for (const AssetPreviewList &list : state.lists)
    if (list.name == name)
      return &list;
  return nullptr;
}

[[nodiscard]] bool lists(const AssetPreviewList &list,
                         const nx::string_view value) {
  for (const nx::string &each : list.values)
    if (each == value)
      return true;
  return false;
}

/// @p state's setting named @p name; null for none.
[[nodiscard]] const AssetPreviewSetting *
setting_named(const AssetPreviewState &state, const nx::string_view name) {
  for (const AssetPreviewSetting &setting : state.settings)
    if (setting.name == name)
      return &setting;
  return nullptr;
}

/// The pixels of @p a and @p b that differ by more than a little.
[[nodiscard]] usize differ(const FrameCapture &a, const FrameCapture &b) {
  usize changed = 0;
  for (usize i = 0; i + 3 < a.pixels.size() && i + 3 < b.pixels.size(); i += 4)
    for (usize c = 0; c < 3; ++c)
      if (std::abs(nx::cast<int>(a.pixels[i + c]) -
                   nx::cast<int>(b.pixels[i + c])) > 40) {
        ++changed;
        break;
      }
  return changed;
}

/// What @p window's preview shows once its asset is no longer loading.
[[nodiscard]] std::optional<AssetPreviews::Description>
settled(Harness &h, const rt::WindowId window) {
  std::optional<AssetPreviews::Description> seen;
  for (u32 frame = 0; frame < 3000; ++frame) {
    h.engine->on_tick(h.platform, 1.0 / 60.0);
    seen = h.engine->editor().asset_previews().describe(window);
    if (!seen.has_value() ||
        seen->state.status != AssetPreviewState::Status::Loading)
      return seen;
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return seen;
}
#endif

/// How far @p e's first track has played.
[[nodiscard]] f32 track_time(scene::Scene &scene, const scene::Entity e) {
  spine2d::SpineInstance &instance =
      scene.registry().get<spine2d::SpineInstance>(e);
  return instance.animation()->getTrack(0)->getTrackTime();
}

/// @p window's next frame, once no pipeline has been compiling for a while:
/// they compile asynchronously, and a frame drawn before is missing draws.
[[nodiscard]] std::optional<FrameCapture> capture(Harness &h,
                                                  const rt::WindowId window) {
  u32 quiet = 0;
  for (u32 tick = 0; tick < 5000 && quiet < 30u; ++tick) {
    h.engine->on_tick(h.platform, 1.0 / 60.0);
    const GpuPipelineLoadStats loads =
        h.engine->graphics().pipeline_load_stats();
    quiet = loads.pending_pipelines == 0 && loads.pending_shader_sources == 0
                ? quiet + 1u
                : 0u;
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const u64 token = h.engine->frame_captures().request(window);
  for (u32 frame = 0; frame < 600 && token != 0; ++frame) {
    h.engine->on_tick(h.platform, 1.0 / 60.0);
    if (h.engine->frame_captures().status(token) == FrameCaptureStatus::Ready)
      return h.engine->frame_captures().take(token);
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return std::nullopt;
}

/// @p window's frame once a few more have drawn the same.
[[nodiscard]] FrameCapture settled_capture(Harness &h,
                                           const rt::WindowId window) {
  std::optional<FrameCapture> image;
  for (u32 frame = 0; frame < 4; ++frame)
    image = capture(h, window);
  return image.value_or(FrameCapture{});
}

/// Pixels of @p image that are not the clear colour.
[[nodiscard]] usize drawn(const FrameCapture &image) {
  usize count = 0;
  for (usize i = 0; i + 3 < image.pixels.size(); i += 4)
    count += image.pixels[i] > 40u || image.pixels[i + 1] > 40u ||
                     image.pixels[i + 2] > 40u
                 ? 1u
                 : 0u;
  return count;
}

} // namespace

TEST_CASE("spine: a preview scene's skeletons play while the game is paused, "
          "and a game scene's wait for it") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  spine2d::SpineSystem *const system = spine2d::system(*h.engine);
  REQUIRE(system != nullptr);

  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/fixture", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())),
      100);
  REQUIRE(fixture.valid());
  spine2d::SkeletonAsset asset;
  nx::string error;
  REQUIRE(spine2d::load_skeleton(
      nx::string("/fixture") + nx::string(SKELETON),
      nx::string("/fixture") + nx::string(ATLAS_PMA),
      spine2d::TextureResolver([](nx::string_view, bool) {
        return NxTexture2D<float4>::from_indices(1, 0);
      }),
      asset, error));

  const auto walking = [&](const scene::SceneId id) {
    scene::Scene &held = *h.engine->scenes().find(id);
    const scene::Entity e = held.create_node("walker");
    REQUIRE(system->attach(held.registry(), e, asset).play("walk"));
    return e;
  };
  const scene::SceneId game = h.engine->scenes().create();
  const scene::SceneId preview = h.engine->scenes().create_preview();
  const scene::Entity in_game = walking(game);
  const scene::Entity in_preview = walking(preview);

  h.engine->frame_control().set_paused(true);
  for (u32 i = 0; i < 5; ++i)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  CHECK(track_time(*h.engine->scenes().find(preview), in_preview) > 0.f);
  CHECK(track_time(*h.engine->scenes().find(game), in_game) == 0.f);

  h.engine->frame_control().set_paused(false);
  for (u32 i = 0; i < 5; ++i)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  CHECK(track_time(*h.engine->scenes().find(game), in_game) > 0.f);

  asset = spine2d::SkeletonAsset();
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: a skeleton a preview shows stays cached when the game's "
          "last one goes") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  spine2d::SpineSystem *const system = spine2d::system(*h.engine);
  REQUIRE(system != nullptr);
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());

  scene::Scene &preview =
      *h.engine->scenes().find(h.engine->scenes().create_preview());
  const scene::Entity shown = preview.create_node("shown");
  nx::string error;
  REQUIRE(system->attach(preview.registry(), shown, BUNDLE, &error) != nullptr);
  scene::Scene &game = h.engine->scene();
  const scene::Entity played = game.create_node("played");
  REQUIRE(system->attach(game.registry(), played, BUNDLE, &error) != nullptr);
  for (u32 i = 0; i < 3; ++i)
    h.engine->on_tick(h.platform, 1.0 / 60.0);

  // The game's goes, which sweeps the cache: the preview's still uses it.
  game.destroy_node(played);
  for (u32 i = 0; i < 3; ++i)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  const spine2d::SkeletonAsset again = system->load(BUNDLE);
  CHECK(again.same_version(
      preview.registry().get<spine2d::SpineComponent>(shown).asset));
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: a requested skeleton loads off the frame and attaches when "
          "it arrives") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  spine2d::SpineSystem *const system = spine2d::system(*h.engine);
  REQUIRE(system != nullptr);
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());

  scene::Scene &game = h.engine->scene();
  scene::registry_t &reg = game.registry();
  const scene::Entity boy = game.create_node("boy");
  CHECK_FALSE(system->request(reg, boy, BUNDLE).asset.valid());
  CHECK(system->loads_in_flight() == 1u);
  const scene::Entity missing = game.create_node("missing");
  (void)system->request(reg, missing, "/spine/missing.nxspine");

  const auto attached = [&](const scene::Entity e) {
    const spine2d::SpineInstance *const instance =
        reg.try_get<spine2d::SpineInstance>(e);
    return instance != nullptr && instance->valid();
  };
  for (u32 i = 0; i < 2000 && !attached(boy); ++i) {
    h.engine->on_tick(h.platform, 1.0 / 60.0);
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(attached(boy));
  CHECK(system->loads_in_flight() == 0u);
  CHECK_FALSE(attached(missing));

  // Cached now, so another asks and has it at once.
  const scene::Entity girl = game.create_node("girl");
  CHECK(system->request(reg, girl, BUNDLE)
            .asset.same_version(reg.get<spine2d::SpineComponent>(boy).asset));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  CHECK(attached(girl));
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: a window layer bound to a scene draws its skeletons") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  spine2d::SpineSystem *const system = spine2d::system(*h.engine);
  REQUIRE(system != nullptr);
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());

  const scene::SceneId id = h.engine->scenes().create_preview();
  scene::Scene &preview = *h.engine->scenes().find(id);
  nx::string error;
  REQUIRE(system->attach(preview.registry(), preview.create_node("boy"), BUNDLE,
                         &error) != nullptr);
  const rt::WindowId window =
      h.engine->windows().open({.title = "preview", .width = 64, .height = 64});
  REQUIRE(window.valid());
  REQUIRE(h.engine->windows().set_frame(window, WindowFrame::Preview));
  // Spineboy stands about 700 units tall from his feet at the origin.
  REQUIRE(
      h.engine->bind_layer_view(window, PREVIEW_LAYER, id,
                                {.eye = {0.f, 350.f}, .ortho_height = 1000.f}));
  usize seen = 0;
  for (u32 attempt = 0; attempt < 20 && seen < 40u; ++attempt) {
    const std::optional<FrameCapture> image = capture(h, window);
    REQUIRE(image.has_value());
    seen = drawn(*image);
  }
  CHECK(seen >= 40u);
  h.engine->windows().close(window);
  nx::vfs::unmount(fixture);
}

#if NX_WITH_EDITOR
TEST_CASE("spine: an asset preview lists spineboy's animations and skins and "
          "plays the one chosen") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  REQUIRE(previews.claim(BUNDLE) != nullptr);
  const rt::WindowId window =
      previews.open({.path = nx::string(BUNDLE), .size = {64.f, 64.f}});
  REQUIRE(window.valid());
  // Chosen while it loads, played once it has.
  AssetPreviewChoice jump;
  jump.set(spine2d::PREVIEW_ANIMATION, "jump");
  jump.loop = false;
  REQUIRE(previews.set(window, BUNDLE, jump));

  std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
  const AssetPreviewList *animations =
      list_named(seen->state, spine2d::PREVIEW_ANIMATION);
  const AssetPreviewList *const skins =
      list_named(seen->state, spine2d::PREVIEW_SKIN);
  REQUIRE(animations != nullptr);
  REQUIRE(skins != nullptr);
  for (const nx::string_view name : {"walk", "run", "jump", "idle"})
    CHECK(lists(*animations, name));
  CHECK(animations->value == "jump");
  CHECK(lists(*skins, "default"));
  CHECK(skins->several);
  CHECK(skins->chosen ==
        nx::small_vector<nx::string, 2>{nx::string("default")});
  CHECK(!seen->loop);
  REQUIRE(seen->state.duration.has_value());
  CHECK(*seen->state.duration > 0.f);
  // Spineboy stands some hundreds of units tall, and the camera shows him.
  const f32 tall = seen->state.hi.y - seen->state.lo.y;
  CHECK(tall > 100.f);
  CHECK(previews.view_height(window) >= tall);

  AssetPreviewChoice walk;
  walk.set(spine2d::PREVIEW_ANIMATION, "walk");
  REQUIRE(previews.set(window, BUNDLE, walk));
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  animations = list_named(seen->state, spine2d::PREVIEW_ANIMATION);
  REQUIRE(animations != nullptr);
  CHECK(animations->value == "walk");
  CHECK(seen->loop);

  // A skeleton that is not there fails, and says why.
  REQUIRE(previews.set(window, "/spine/missing.nxspine", {}));
  seen = settled(h, window);
  REQUIRE(seen.has_value());
  CHECK(seen->state.status == AssetPreviewState::Status::Failed);
  CHECK(!seen->state.error.empty());
  REQUIRE(previews.close(window));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: an asset preview marks its animation's events, tells them "
          "as they fire, and pauses and seeks") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  const rt::WindowId window =
      previews.open({.path = nx::string(BUNDLE), .size = {64.f, 64.f}});
  REQUIRE(window.valid());
  AssetPreviewChoice walk;
  walk.set(spine2d::PREVIEW_ANIMATION, "walk");
  REQUIRE(previews.set(window, BUNDLE, walk));
  std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
  CHECK(seen->state.controls.has(AssetPreviewControl::Pause));
  CHECK(seen->state.controls.has(AssetPreviewControl::Seek));
  CHECK(seen->state.logs);
  REQUIRE(seen->state.duration.has_value());
  const f32 duration = *seen->state.duration;
  const nx::vector<AssetPreviewMark> marks = seen->state.marks;
  REQUIRE(marks.size() == 2u);
  for (const AssetPreviewMark &mark : marks) {
    CHECK(mark.name == "footstep");
    CHECK(mark.time >= 0.f);
    CHECK(mark.time < duration);
  }
  CHECK(marks[0].time < marks[1].time);

  // A loop and a bit: both footsteps fire, numbered in order.
  for (u32 frame = 0; frame < 75; ++frame)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  const nx::vector<AssetPreviewHappening> &fired = seen->state.happened;
  REQUIRE(fired.size() >= 2u);
  for (usize i = 0; i < fired.size(); ++i) {
    CHECK(fired[i].number == i + 1u);
    CHECK(fired[i].name == "footstep");
    CHECK(fired[i].track == 0u);
  }
  CHECK(std::abs(fired[0].time - marks[0].time) < 1e-3f);
  CHECK(std::abs(fired[1].time - marks[1].time) < 1e-3f);

  // Paused just before the second footstep, it stays there and fires none.
  AssetPreviewChoice still;
  still.paused = true;
  still.seek = marks[1].time - 0.05f;
  REQUIRE(previews.set(window, BUNDLE, still));
  for (u32 frame = 0; frame < 30; ++frame)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  CHECK(std::abs(seen->state.time - (marks[1].time - 0.05f)) < 1e-3f);
  const usize before = seen->state.happened.size();
  const u64 last = seen->state.happened.back().number;

  // Played on from there without seeking, the second footstep fires next.
  AssetPreviewChoice on;
  REQUIRE(previews.set(window, BUNDLE, on));
  for (u32 frame = 0; frame < 6; ++frame)
    h.engine->on_tick(h.platform, 1.0 / 60.0);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.happened.size() == before + 1u);
  CHECK(seen->state.happened.back().number == last + 1u);
  CHECK(std::abs(seen->state.happened.back().time - marks[1].time) < 1e-3f);
  REQUIRE(previews.close(window));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: an asset preview draws its skeleton's pages while the game "
          "is paused") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());
  h.engine->frame_control().set_paused(true);
  AssetPreviews &previews = h.engine->editor().asset_previews();
  const rt::WindowId window =
      previews.open({.path = nx::string(BUNDLE), .size = {128.f, 128.f}});
  REQUIRE(window.valid());
  const std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);

  // A page with no texture draws white; spineboy's own pages are coloured.
  usize coloured = 0;
  for (u32 attempt = 0; attempt < 20 && coloured < 200u; ++attempt) {
    const std::optional<FrameCapture> image = capture(h, window);
    REQUIRE(image.has_value());
    coloured = 0;
    for (usize i = 0; i + 3 < image->pixels.size(); i += 4) {
      const u8 r = image->pixels[i];
      const u8 g = image->pixels[i + 1];
      const u8 b = image->pixels[i + 2];
      const bool drawn_here = r > 40u || g > 40u || b > 40u;
      const bool white = r > 230u && g > 230u && b > 230u;
      coloured += drawn_here && !white ? 1u : 0u;
    }
  }
  CHECK(coloured >= 200u);
  REQUIRE(previews.close(window));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: an asset preview offers its skeleton's bones, regions, "
          "meshes and boxes, and draws those chosen over it") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  const rt::WindowId window =
      previews.open({.path = nx::string(BUNDLE), .size = {128.f, 128.f}});
  REQUIRE(window.valid());
  AssetPreviewChoice still;
  still.paused = true;
  REQUIRE(previews.set(window, BUNDLE, still));
  const std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
  CHECK(seen->offers ==
        AssetPreviewOverlays{nx::string("bones"), nx::string("regions"),
                             nx::string("meshes"), nx::string("boxes")});
  CHECK(seen->overlays.empty());

  const auto settle = [&] { return settled_capture(h, window); };
  const FrameCapture bare = settle();
  CHECK(differ(bare, settle()) == 0u);
  for (const nx::string_view overlay : {"bones", "regions", "meshes"}) {
    AssetPreviewChoice drawn = still;
    drawn.overlays.push_back(nx::string(overlay));
    REQUIRE(previews.set(window, BUNDLE, drawn));
    CHECK(previews.describe(window)->overlays ==
          AssetPreviewOverlays{nx::string(overlay)});
    CHECK(differ(bare, settle()) > 30u);
  }
  REQUIRE(previews.set(window, BUNDLE, still));
  CHECK(differ(bare, settle()) == 0u);

  // Over a colour the skeleton still draws, the colour round it.
  AssetPreviewChoice behind = still;
  behind.background = float3(0.f, 0.f, 1.f);
  REQUIRE(previews.set(window, BUNDLE, behind));
  const FrameCapture blue = settle();
  usize over = 0;
  for (usize i = 0; i + 3 < blue.pixels.size(); i += 4)
    over += blue.pixels[i] > 40u || blue.pixels[i + 1] > 40u ||
                    blue.pixels[i + 2] < 200u
                ? 1u
                : 0u;
  CHECK(blue.pixels[2] > 200u);
  CHECK(blue.pixels[0] < 40u);
  CHECK(over > 200u);
  REQUIRE(previews.close(window));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  nx::vfs::unmount(fixture);
}

TEST_CASE("spine: an asset preview plays tracks over its first, mixes what "
          "it changes to, and wears skins combined") {
  NX_REQUIRE_FIXTURE();
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  spine2d::SpineSystem *const system = spine2d::system(*h.engine);
  REQUIRE(system != nullptr);
  const nx::vfs::MountId fixture = nx::vfs::mount(
      "/", nx::vfs::make_host_device(nx::fs::path_view(fixture_dir())), 100);
  REQUIRE(fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  const rt::WindowId window =
      previews.open({.path = nx::string(BUNDLE), .size = {128.f, 128.f}});
  REQUIRE(window.valid());
  AssetPreviewChoice still;
  still.set(spine2d::PREVIEW_ANIMATION, "walk");
  still.paused = true;
  still.seek = 0.3f;
  REQUIRE(previews.set(window, BUNDLE, still));
  std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
  const AssetPreviewList *track = list_named(seen->state, "track 1");
  REQUIRE(track != nullptr);
  REQUIRE(!track->values.empty());
  CHECK(track->values[0].empty());
  CHECK(lists(*track, "aim"));
  CHECK(track->value.empty());
  CHECK(list_named(seen->state, "track 2") == nullptr);
  CHECK(setting_named(seen->state, "track 1 alpha") == nullptr);
  const AssetPreviewSetting *mix =
      setting_named(seen->state, spine2d::PREVIEW_MIX);
  REQUIRE(mix != nullptr);
  CHECK(mix->hi > 0.f);
  const FrameCapture walking = settled_capture(h, window);

  // Aiming over walking, at most of its weight, once and mixed into.
  AssetPreviewChoice both = still;
  both.set("track 1", "aim");
  both.set_setting("track 1 alpha", 0.75f);
  both.set_setting("track 1 loop", 0.f);
  both.set_setting(spine2d::PREVIEW_MIX, 0.25f);
  REQUIRE(previews.set(window, BUNDLE, both));
  CHECK(differ(walking, settled_capture(h, window)) > 30u);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  track = list_named(seen->state, "track 1");
  REQUIRE(track != nullptr);
  CHECK(track->value == "aim");
  CHECK(list_named(seen->state, spine2d::PREVIEW_ANIMATION)->value == "walk");
  CHECK(list_named(seen->state, "track 2") != nullptr);
  const AssetPreviewSetting *alpha =
      setting_named(seen->state, "track 1 alpha");
  REQUIRE(alpha != nullptr);
  CHECK(alpha->value == nxtest::Approx(0.75f));
  const AssetPreviewSetting *loop = setting_named(seen->state, "track 1 loop");
  REQUIRE(loop != nullptr);
  CHECK(loop->toggle);
  CHECK(loop->value == 0.f);
  mix = setting_named(seen->state, spine2d::PREVIEW_MIX);
  REQUIRE(mix != nullptr);
  CHECK(mix->value == nxtest::Approx(0.25f));

  // None on the track takes it away.
  AssetPreviewChoice alone = both;
  alone.set("track 1", "");
  REQUIRE(previews.set(window, BUNDLE, alone));
  CHECK(differ(walking, settled_capture(h, window)) == 0u);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  CHECK(list_named(seen->state, "track 1")->value.empty());
  CHECK(list_named(seen->state, "track 2") == nullptr);

  // Spineboy wears one skin, so two are made: one puts the gun where his
  // head is, the other his head where the gun is.
  ::spine::SkeletonData &data = *system->load(BUNDLE).data();
  ::spine::Skin &own = *data.getDefaultSkin();
  const usize head = nx::cast<usize>(data.findSlot("head")->getIndex());
  const usize gun = nx::cast<usize>(data.findSlot("gun")->getIndex());
  ::spine::Attachment *const head_image = own.getAttachment(head, "head");
  ::spine::Attachment *const gun_image = own.getAttachment(gun, "gun");
  REQUIRE(head_image != nullptr);
  REQUIRE(gun_image != nullptr);
  auto *const gunhead = new ::spine::Skin("gunhead");
  gunhead->setAttachment(head, "head", gun_image);
  auto *const headgun = new ::spine::Skin("headgun");
  headgun->setAttachment(gun, "gun", head_image);
  data.getSkins().add(gunhead);
  data.getSkins().add(headgun);

  const auto wear = [&](std::initializer_list<nx::string> skins) {
    AssetPreviewChoice worn = alone;
    worn.set(spine2d::PREVIEW_SKIN,
             std::span<const nx::string>(skins.begin(), skins.size()));
    CHECK(previews.set(window, BUNDLE, worn));
    return settled_capture(h, window);
  };
  const FrameCapture first = wear({nx::string("gunhead")});
  const FrameCapture second = wear({nx::string("headgun")});
  const FrameCapture combined =
      wear({nx::string("gunhead"), nx::string("headgun")});
  CHECK(differ(walking, first) > 30u);
  CHECK(differ(first, combined) > 30u);
  CHECK(differ(second, combined) > 30u);
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  const AssetPreviewList *const skins =
      list_named(seen->state, spine2d::PREVIEW_SKIN);
  REQUIRE(skins != nullptr);
  CHECK(lists(*skins, "headgun"));
  CHECK(skins->chosen == nx::small_vector<nx::string, 2>{
                             nx::string("gunhead"), nx::string("headgun")});
  // A skin it does not have changes nothing.
  (void)wear({nx::string("gunhead"), nx::string("nobody")});
  seen = previews.describe(window);
  REQUIRE(seen.has_value());
  CHECK(list_named(seen->state, spine2d::PREVIEW_SKIN)->chosen.size() == 2u);
  REQUIRE(previews.close(window));
  h.engine->on_tick(h.platform, 1.0 / 60.0);
  nx::vfs::unmount(fixture);
}
#endif
