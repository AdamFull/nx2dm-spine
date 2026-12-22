#include "spine/spine_assets.h"

#include "spine/spine_asset_bundle.h"

#include "core/foundation/diagnostics/log.h"
#include "core/foundation/platform/filesystem.h"
#include "core/foundation/strings/format.h"
#include "core/foundation/vfs/vfs.h"
#include "rendering/interop/nx_interop.h"
#include "spine/spine_platform.h"

#include <algorithm>
#include <optional>

#include <spine/AnimationStateData.h>
#include <spine/Atlas.h>
#include <spine/SkeletonBinary.h>
#include <spine/SkeletonData.h>
#include <spine/SkeletonJson.h>
#include <spine/SpineString.h>
#include <spine/TextureLoader.h>

namespace nxe::spine2d {
namespace {

class ResolvingLoader final : public ::spine::TextureLoader {
public:
  explicit ResolvingLoader(TextureResolver resolve)
      : m_resolve(std::move(resolve)) {}

  void load(::spine::AtlasPage &page, const ::spine::String &path) override {
    m_premultiplied = m_premultiplied || page.pma;
    const nx::string_view where(path.buffer(), nx::cast<usize>(path.length()));
    bool known = false;
    for (const nx::string &held : m_pages)
      known |= held == where;
    if (!known)
      m_pages.push_back(nx::string(where));
    const u32 packed = m_resolve ? m_resolve(where, page.pma).value
                                 : NxTexture2D<float4>::none().value;
    page.texture = reinterpret_cast<void *>(static_cast<uintptr_t>(packed));
  }

  void unload(void *) override {}

  [[nodiscard]] bool premultiplied() const noexcept { return m_premultiplied; }
  [[nodiscard]] const nx::vector<nx::string> &pages() const noexcept {
    return m_pages;
  }

private:
  TextureResolver m_resolve;
  bool m_premultiplied = false;
  nx::vector<nx::string> m_pages;
};

[[nodiscard]] nx::string_view to_view(const ::spine::String &text) noexcept {
  return {text.buffer(), nx::cast<usize>(text.length())};
}

[[nodiscard]] nx::string beside(const nx::string_view descriptor,
                                const nx::string_view relative) {
  return nx::fs::path::join(nx::fs::path::parent_path(descriptor), relative);
}

} // namespace

namespace detail {

struct SpineObjectDeleter {
  template <typename T> void operator()(T *const object) const noexcept {
    delete object;
  }
};

class SkeletonAssetData {
public:
  // Declaration order gives the required reverse destruction: mixes, data,
  // atlas, then loader. Their class-specific delete returns memory through
  // VfsExtension to nx::mem_free; the unique pointers provide only ownership.
  nx::unique_ptr<::spine::TextureLoader, SpineObjectDeleter> loader;
  nx::unique_ptr<::spine::Atlas, SpineObjectDeleter> atlas;
  nx::unique_ptr<::spine::SkeletonData, SpineObjectDeleter> data;
  nx::unique_ptr<::spine::AnimationStateData, SpineObjectDeleter> mixes;
  bool premultiplied = false;
  nx::vector<nx::string> dependencies;
};

} // namespace detail

namespace {

[[nodiscard]] bool build_skeleton(
    const nx::string_view skeleton_path, const std::span<const u8> skeleton,
    const nx::string_view atlas_path, const std::span<const u8> atlas,
    TextureResolver resolve,
    nx::shared_ptr<detail::SkeletonAssetData> &loaded_out, nx::string &error) {
  if (skeleton.empty() || atlas.empty())
    return false;

  const nx::string dir(nx::fs::path::parent_path(atlas_path));
  nx::shared_ptr<detail::SkeletonAssetData> loaded =
      nx::make_shared<detail::SkeletonAssetData>();
  if (loaded == nullptr) {
    error = "out of memory while loading skeleton";
    return false;
  }

  loaded->loader.reset(new ResolvingLoader(std::move(resolve)));
  loaded->atlas.reset(new ::spine::Atlas(
      reinterpret_cast<const char *>(atlas.data()), nx::cast<int>(atlas.size()),
      dir.c_str(), loaded->loader.get()));
  if (loaded->atlas->getPages().size() == 0) {
    error = nx::format("'{}' names no pages", atlas_path);
    return false;
  }

  ::spine::SkeletonData *data = nullptr;
  if (skeleton_path.ends_with(".skel")) {
    ::spine::SkeletonBinary reader(*loaded->atlas);
    data = reader.readSkeletonData(
        reinterpret_cast<const unsigned char *>(skeleton.data()),
        nx::cast<int>(skeleton.size()));
    if (data == nullptr)
      error = nx::format("{}: {}", skeleton_path, to_view(reader.getError()));
  } else {
    const nx::string text(nx::string_view(
        reinterpret_cast<const char *>(skeleton.data()), skeleton.size()));
    ::spine::SkeletonJson reader(*loaded->atlas);
    data = reader.readSkeletonData(text.c_str());
    if (data == nullptr)
      error = nx::format("{}: {}", skeleton_path, to_view(reader.getError()));
  }
  if (data == nullptr)
    return false;

  loaded->data.reset(data);
  loaded->mixes.reset(new ::spine::AnimationStateData(*data));
  loaded->premultiplied =
      static_cast<ResolvingLoader *>(loaded->loader.get())->premultiplied();
  loaded->dependencies =
      static_cast<ResolvingLoader *>(loaded->loader.get())->pages();
  loaded_out = std::move(loaded);
  return true;
}

void log_loaded(const nx::string_view path, const SkeletonAsset &out) {
  nx::logd("spine: '{}' - {} bones, {} slots, {} animations{}", path,
           out.bone_count(), out.slot_count(), out.animation_count(),
           out.premultiplied() ? ", premultiplied" : "");
}

} // namespace

bool SkeletonAsset::valid() const noexcept {
  return m_version != nullptr && m_version->data != nullptr;
}

::spine::SkeletonData *SkeletonAsset::data() const noexcept {
  return m_version == nullptr ? nullptr : m_version->data.get();
}

::spine::Atlas *SkeletonAsset::atlas() const noexcept {
  return m_version == nullptr ? nullptr : m_version->atlas.get();
}

::spine::AnimationStateData *SkeletonAsset::mixes() const noexcept {
  return m_version == nullptr ? nullptr : m_version->mixes.get();
}

bool SkeletonAsset::premultiplied() const noexcept {
  return m_version != nullptr && m_version->premultiplied;
}

usize SkeletonAsset::bone_count() const noexcept {
  return data() == nullptr ? 0u : nx::cast<usize>(data()->getBones().size());
}

usize SkeletonAsset::slot_count() const noexcept {
  return data() == nullptr ? 0u : nx::cast<usize>(data()->getSlots().size());
}

usize SkeletonAsset::animation_count() const noexcept {
  return data() == nullptr ? 0u
                           : nx::cast<usize>(data()->getAnimations().size());
}

usize SkeletonAsset::skin_count() const noexcept {
  return data() == nullptr ? 0u : nx::cast<usize>(data()->getSkins().size());
}

bool SkeletonAsset::has_animation(const nx::string_view name) const noexcept {
  if (data() == nullptr || name.empty())
    return false;
  const nx::string owned(name);
  return data()->findAnimation(::spine::String(owned.c_str())) != nullptr;
}

std::span<const nx::string> SkeletonAsset::dependencies() const noexcept {
  if (m_version == nullptr)
    return {};
  return {m_version->dependencies.data(), m_version->dependencies.size()};
}

usize refresh_textures(const SkeletonAsset &asset,
                       const TextureResolver &resolve) {
  ::spine::Atlas *const atlas = asset.atlas();
  if (atlas == nullptr || !resolve)
    return 0;
  usize changed = 0;
  ::spine::Array<::spine::AtlasPage *> &pages = atlas->getPages();
  for (usize i = 0; i < nx::cast<usize>(pages.size()); ++i) {
    ::spine::AtlasPage &page = *pages[i];
    void *const texture = reinterpret_cast<void *>(static_cast<uintptr_t>(
        resolve(to_view(page.texturePath), page.pma).value));
    changed += page.texture != texture ? 1u : 0u;
    page.texture = texture;
  }
  // Each region took its page's texture when the atlas was read.
  if (changed != 0) {
    ::spine::Array<::spine::AtlasRegion *> &regions = atlas->getRegions();
    for (usize i = 0; i < nx::cast<usize>(regions.size()); ++i)
      regions[i]->setRendererObject(regions[i]->getPage()->texture);
  }
  return changed;
}

void texture_paths(const SkeletonAsset &asset,
                   nx::vector<nx::string_view> &out) {
  ::spine::Atlas *const atlas = asset.atlas();
  if (atlas == nullptr)
    return;
  ::spine::Array<::spine::AtlasPage *> &pages = atlas->getPages();
  for (usize i = 0; i < nx::cast<usize>(pages.size()); ++i)
    out.push_back(to_view(pages[i]->texturePath));
}

bool load_skeleton(const nx::string_view skeleton_path,
                   const nx::string_view atlas_path, TextureResolver resolve,
                   SkeletonAsset &out, nx::string &error) {
  install_platform();
  out.m_version.reset();
  error.clear();
#if defined(NX_BUILD_SHIPPING)
  (void)skeleton_path;
  (void)atlas_path;
  (void)resolve;
  error = "Shipping requires an atomic .nxspine.nxb asset";
  return false;
#else
  const auto skeleton = nx::vfs::read(skeleton_path);
  const auto atlas = nx::vfs::read(atlas_path);
  if (!skeleton || skeleton->empty() ||
      skeleton->size() > MAX_SPINE_RESOURCE_BYTES) {
    error = nx::format("no bounded skeleton at '{}'", skeleton_path);
    return false;
  }
  if (!atlas || atlas->empty() || atlas->size() > MAX_SPINE_RESOURCE_BYTES) {
    error = nx::format("no bounded atlas at '{}'", atlas_path);
    return false;
  }
  nx::shared_ptr<detail::SkeletonAssetData> loaded;
  if (!build_skeleton(skeleton_path, {skeleton->data(), skeleton->size()},
                      atlas_path, {atlas->data(), atlas->size()},
                      std::move(resolve), loaded, error))
    return false;
  loaded->dependencies.push_back(nx::string(skeleton_path));
  loaded->dependencies.push_back(nx::string(atlas_path));
  out.m_version = std::move(loaded);
  log_loaded(skeleton_path, out);
  return true;
#endif
}

bool gather_skeleton(const nx::string_view asset_path,
                     nx::vfs::SourceReader &reader, SpineSource &out,
                     nx::string &error) {
  out = {};
  error.clear();
  try {
    const nx::vfs::CookedSibling paths = nx::vfs::cooked_sibling(asset_path);
    const nx::string &descriptor_path = paths.authored_path;
    const nx::string &cooked_path = paths.cooked_path;
    out.label = descriptor_path;
    nx::vfs::CookedOrAuthored file;
    const nx::vfs::CookedReadError failure = nx::vfs::read_cooked_or_authored(
        reader, paths,
        {.cooked = MAX_SPINE_BUNDLE_BYTES,
         .authored = MAX_SPINE_DESCRIPTOR_BYTES},
        file);
    if (failure != nx::vfs::CookedReadError::None) {
      error = nx::vfs::describe(failure, cooked_path, descriptor_path,
                                "Spine asset");
      return false;
    }
    if (file.cooked) {
      const auto bundle =
          open_spine_bundle({file.bytes.data(), file.bytes.size()});
      if (!bundle) {
        error = nx::format("cooked Spine asset '{}' is malformed", cooked_path);
        return false;
      }
      out.skeleton_path =
          beside(descriptor_path.view(), bundle->descriptor.skeleton.view());
      out.atlas_path =
          beside(descriptor_path.view(), bundle->descriptor.atlas.view());
      const std::span<const u8> skeleton = bundle->skeleton();
      const std::span<const u8> atlas = bundle->atlas();
      out.skeleton = nx::blob<u8>(skeleton.size());
      std::copy(skeleton.begin(), skeleton.end(), out.skeleton.data());
      out.atlas = nx::blob<u8>(atlas.size());
      std::copy(atlas.begin(), atlas.end(), out.atlas.data());
      out.dependencies.push_back(cooked_path);
      return true;
    }

    SpineDescriptor descriptor;
    if (!parse_spine_descriptor(
            nx::string_view(reinterpret_cast<const char *>(file.bytes.data()),
                            file.bytes.size()),
            descriptor, error)) {
      error = nx::format("{}: {}", descriptor_path, error);
      return false;
    }
    out.skeleton_path =
        beside(descriptor_path.view(), descriptor.skeleton.view());
    out.atlas_path = beside(descriptor_path.view(), descriptor.atlas.view());
    std::optional<nx::blob<u8>> skeleton =
        reader.read(out.skeleton_path.view(), MAX_SPINE_RESOURCE_BYTES);
    std::optional<nx::blob<u8>> atlas =
        reader.read(out.atlas_path.view(), MAX_SPINE_RESOURCE_BYTES);
    if (!skeleton || skeleton->empty()) {
      error = nx::format("no bounded skeleton at '{}'", out.skeleton_path);
      return false;
    }
    if (!atlas || atlas->empty()) {
      error = nx::format("no bounded atlas at '{}'", out.atlas_path);
      return false;
    }
    out.skeleton = std::move(*skeleton);
    out.atlas = std::move(*atlas);
    out.dependencies.push_back(descriptor_path);
    out.dependencies.push_back(cooked_path);
    out.dependencies.push_back(out.skeleton_path);
    out.dependencies.push_back(out.atlas_path);
    return true;
  } catch (...) {
    error = nx::format("resource exhaustion while loading Spine asset '{}'",
                       asset_path);
    return false;
  }
}

bool build_gathered_skeleton(const SpineSource &source, TextureResolver resolve,
                             SkeletonAsset &out, nx::string &error) {
  install_platform();
  out.m_version.reset();
  error.clear();
  try {
    nx::shared_ptr<detail::SkeletonAssetData> loaded;
    if (!build_skeleton(source.skeleton_path.view(),
                        {source.skeleton.data(), source.skeleton.size()},
                        source.atlas_path.view(),
                        {source.atlas.data(), source.atlas.size()},
                        std::move(resolve), loaded, error))
      return false;
    for (const nx::string &dependency : source.dependencies)
      loaded->dependencies.push_back(dependency);
    out.m_version = std::move(loaded);
    log_loaded(source.label.view(), out);
    return true;
  } catch (...) {
    error = nx::format("resource exhaustion while loading Spine asset '{}'",
                       source.label);
    return false;
  }
}

bool load_skeleton(const nx::string_view asset_path, TextureResolver resolve,
                   SkeletonAsset &out, nx::string &error) {
  out = {};
  nx::vfs::VfsSourceReader reader;
  SpineSource source;
  return gather_skeleton(asset_path, reader, source, error) &&
         build_gathered_skeleton(source, std::move(resolve), out, error);
}

} // namespace nxe::spine2d
