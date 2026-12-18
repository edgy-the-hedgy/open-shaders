#include "NativeTextures.h"
#include "TextureSourcePolicy.h"

#include "Features/DX12/DX12Control.h"
#include "Globals.h"
#include "State.h"
#include "Hooks.h"
#include "RE/B/BSLightingShaderMaterial.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSGrassShaderProperty.h"
#include "RE/B/BSShaderTextureSet.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/T/TESObjectLAND.h"
#include "RE/T/TESLandTexture.h"
#include "RE/B/BSGeometry.h"
#include "TruePBR.h"
#include "Util.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/N/NiStream.h"
#include "Utils/D3D.h"
#include "Utils/StringUtils.h"

#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace NativeTextures
{
	namespace
	{
		using Material = RE::BSLightingShaderMaterialBase;
		using Pointer = RE::NiSourceTexturePtr;
		struct LoadContext
		{
			Material* material = nullptr;
			RE::BSTextureSet* set = nullptr;
		};
		thread_local LoadContext loadContext;
		thread_local bool protectedLoad = false;
		thread_local bool loadingDummy = false;
		thread_local bool landscapeLoad = false;
		std::atomic<unsigned> dummyCount{ 0 }, dummyBytes{ 0 };

		struct SourceAlias
		{
			const RE::BSTextureSet* set = nullptr;
			const RE::NiSourceTexture* dummy = nullptr;
			std::string path;
		};
		struct SourceAliases
		{
			std::mutex mutex;
			std::unordered_map<const Material*, std::array<SourceAlias, kAuthoredSlots>> entries;
		};
		SourceAliases& SourceRegistry()
		{
			static SourceAliases registry;
			return registry;
		}
		void ForgetSourceAliases(const Material* material)
		{
			auto& registry = SourceRegistry();
			std::scoped_lock lock(registry.mutex);
			registry.entries.erase(material);
		}
		bool RememberSourceAlias(const std::string& path, const Pointer& dummy, uint32_t slot)
		{
			if (!loadContext.material || !loadContext.set || !dummy || slot >= kAuthoredSlots)
				return false;
			constexpr size_t kMaxSourceAliases = 8192;
			auto& registry = SourceRegistry();
			std::scoped_lock lock(registry.mutex);
			if (registry.entries.size() >= kMaxSourceAliases && !registry.entries.contains(loadContext.material))
				return false;
			registry.entries[loadContext.material][slot] = SourceAlias{ loadContext.material->textureSet.get(), dummy.get(), path };
			return true;
		}

		bool ValidSet(RE::BSTextureSet* set)
		{
			const auto* expected = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
			return set && expected && set->GetRTTI() && set->GetRTTI()->IsKindOf(expected);
		}

		struct TextureRequest
		{
			static void thunk(const char* path, bool demand, RE::NiPointer<RE::NiTexture>& out, bool isHeightMap);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool ProtectedModel(std::string_view path)
		{
			const auto normalized = Util::NormalizeMeshPath(path);
			for (const auto prefix : { "meshes\\interface\\", "meshes\\menus\\", "meshes\\loadscreen\\",
				 "meshes\\inventoryart\\", "meshes\\bookart\\", "meshes\\loadscreenart\\", "meshes\\loadscreens\\", "meshes\\mainmenu\\" })
				if (normalized.starts_with(prefix))
					return true;
			return normalized.find("worldmap") != std::string::npos || normalized.find("mapmenu") != std::string::npos ||
				normalized.find("loadscreen") != std::string::npos || normalized.find("mainmenu") != std::string::npos;
		}

		struct DummyPool
		{
			std::mutex mutex;
			std::array<Pointer, static_cast<size_t>(DummyKind::Count)> textures;
		};

		Pointer GetDummy(DummyKind kind)
		{
			const auto index = static_cast<size_t>(kind);
			const bool cube = kind == DummyKind::Cube;
			const char* asset = cube ? kCubeDummyAsset : kind == DummyKind::White ? kWhiteDummyAsset :
				kind == DummyKind::Normal ? kNormalDummyAsset : kBlackDummyAsset;
			// A single engine-owned intrusive pointer must not be released after
			// Skyrim's memory manager shuts down. No material ownership is retained.
			static auto* pool = new DummyPool;
			{
				std::scoped_lock lock(pool->mutex);
				if (pool->textures[index])
					return pool->textures[index];
			}
			if (loadingDummy)
				return {};
			struct Guard { Guard() { loadingDummy = true; } ~Guard() { loadingDummy = false; } } guard;
			RE::NiPointer<RE::NiTexture> texture;
			// Use the original trampoline to avoid recursively redirecting the dummy request.
			TextureRequest::func(asset, true, texture, false);
			auto* source = texture ? netimmerse_cast<RE::NiSourceTexture*>(texture.get()) : nullptr;
			if (!source || !source->name.c_str() || Util::NormalizeTexturePath(source->name.c_str()) != asset ||
				!source->rendererTexture || !source->rendererTexture->resourceView)
				return {};
			auto* srv = Util::AsReal(source->rendererTexture->resourceView);
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			srv->GetDesc(&view);
			winrt::com_ptr<ID3D11Resource> resource;
			winrt::com_ptr<ID3D11Texture2D> texture2D;
			srv->GetResource(resource.put());
			if (view.ViewDimension != (cube ? D3D11_SRV_DIMENSION_TEXTURECUBE : D3D11_SRV_DIMENSION_TEXTURE2D) ||
				(view.Format != DXGI_FORMAT_R8G8B8A8_UNORM && view.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
				!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture2D.put()))))
				return {};
			D3D11_TEXTURE2D_DESC desc{};
			texture2D->GetDesc(&desc);
			if (desc.Width != 1 || desc.Height != 1 || desc.ArraySize != (cube ? 6u : 1u) || desc.MipLevels != 1 ||
				(cube && !(desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)))
				return {};
			std::scoped_lock lock(pool->mutex);
			if (!pool->textures[index]) {
				pool->textures[index] = Pointer(source);
				dummyCount.fetch_add(1, std::memory_order_release);
				dummyBytes.fetch_add(cube ? 24u : 4u, std::memory_order_release);
			}
			return pool->textures[index];
		}

		uint32_t AuthoredRoles(RE::BSTextureSet* set, std::string_view path)
		{
			if (!set)
				return 0;
			uint32_t roles = 0;
			for (uint32_t slot = 0; slot < kAuthoredSlots; ++slot) {
				const auto* authored = set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
				if (authored && Util::NormalizeTexturePath(authored) == path)
					roles |= 1u << slot;
			}
			return roles;
		}

		Pointer TrySource(const std::string& path, uint32_t slot, bool direct = false)
		{
			auto* catalog = globals::features::dx12Control.GetNativeTextures();
			if (!catalog || loadingDummy || protectedLoad || slot >= kAuthoredSlots ||
				// Loading-screen models can reference ordinary world texture paths. Preserve
				// these requests even without a recognisable menu model path.
				(State::IsNativePreviewOpen() && !landscapeLoad) ||
				!Util::IsValidTexturePath(path) || !MaterialCandidate(path, 1u << slot, true) ||
				PreserveSkinSource(path, slot) || (slot <= kNormalSlot && loadContext.material &&
					(loadContext.material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint ||
						loadContext.material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGen)))
				return {};
			Pointer dummy;
			// Inspect the original DDS before choosing the correct resource dimension.
			// A cubemap must never bind a 2D SRV to an engine cube sampler.
			if (!catalog->RecordSubstitution(path, 1u << slot, direct, [&](bool cube) {
					dummy = GetDummy(cube ? DummyKind::Cube : DummyForSlot(slot));
					return bool(dummy);
				}))
				return {};
			return dummy;
		}

		void TextureRequest::thunk(const char* path, bool demand, RE::NiPointer<RE::NiTexture>& out, bool isHeightMap)
		{
			try {
				if (path && !protectedLoad && !loadingDummy && globals::features::dx12Control.GetNativeTextures()) {
					const auto normalized = Util::NormalizeTexturePath(path);
					const auto roles = AuthoredRoles(loadContext.set, normalized);
					const auto* material = loadContext.material;
					uint32_t slot = DirectSlot(normalized, isHeightMap);
					bool authored = roles != 0;
					const bool boundDiffuse = material && static_cast<const void*>(&out) == static_cast<const void*>(&material->diffuseTexture);
					const bool boundNormal = material && static_cast<const void*>(&out) == static_cast<const void*>(&material->normalTexture);
					if (boundDiffuse)
						slot = kDiffuseSlot;
					else if (boundNormal)
						slot = kNormalSlot;
					else if (authored && !(roles & (1u << slot))) {
						for (slot = 0; slot < kAuthoredSlots && !(roles & (1u << slot)); ++slot) {}
					}
					// Height-map requests and specialized material requests are no longer
					// limited to the two base material fields.
					const bool menuDirect = State::IsNativePreviewOpen() && !material && !landscapeLoad;
					if (!menuDirect && (authored || DirectWorldCandidate(normalized, landscapeLoad) ||
						(isHeightMap && material && WorldDDS(normalized)))) {
						if (auto dummy = TrySource(normalized, slot, !authored)) {
							// A direct height request can differ from TXST; do not lose its original identity.
							const bool legacyHeight = isHeightMap && material &&
								(material->GetFeature() == RE::BSShaderMaterial::Feature::kParallax ||
									material->GetFeature() == RE::BSShaderMaterial::Feature::kParallaxOcc);
							const bool needsHeightAlias = legacyHeight && !(roles & (1u << RE::BSTextureSet::Textures::kHeight));
							const bool needsBaseAlias = (boundDiffuse || boundNormal) &&
								(!(roles & (1u << slot)) || (material && loadContext.set != material->textureSet.get()));
							if ((!needsHeightAlias && !needsBaseAlias) ||
								RememberSourceAlias(normalized, dummy, needsHeightAlias ? uint32_t(RE::BSTextureSet::Textures::kHeight) : slot)) {
								out = dummy;
								return;
							}
						}
					}
				}
			} catch (...) {
				// Engine loading remains authoritative on failed admission.
			}
			func(path, demand, out, isHeightMap);
		}

		template <class T>
		struct LoadMaterial
		{
			static void thunk(Material* material, uint64_t argument, RE::BSTextureSet* set)
			{
				const auto previous = loadContext;
				struct Restore { LoadContext previous; ~Restore() { loadContext = previous; } } restore{ previous };
				loadContext = {};
				try {
					if (!protectedLoad && !loadingDummy && material && globals::features::dx12Control.GetNativeTextures()) {
						auto* source = ValidSet(set) ? set : material->textureSet.get();
						if (ValidSet(source)) {
							if (previous.material != material)
								ForgetSourceAliases(material);
							loadContext = { material, source };
						}
					}
				} catch (...) {
					loadContext = {};
				}
				func(material, argument, set);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <class T>
		struct SetTexture
		{
			static void thunk(RE::BSTextureSet* set, RE::BSTextureSet::Texture slot, Pointer& out)
			{
				try {
					// A typed texture-set call provides its own authored identity, including
					// derived material and landscape loaders that bypass the base vfunc.
					if (!protectedLoad && !loadingDummy && globals::features::dx12Control.GetNativeTextures() &&
						set && uint32_t(slot) < kAuthoredSlots) {
						const auto* authored = set->GetTexturePath(slot);
						if (authored) {
							if (auto dummy = TrySource(Util::NormalizeTexturePath(authored), uint32_t(slot))) {
								// An override set may not be the material's durable TXST.
								const bool overrideSet = loadContext.material && set != loadContext.material->textureSet.get() &&
									uint32_t(slot) <= kNormalSlot;
								if (!overrideSet || RememberSourceAlias(Util::NormalizeTexturePath(authored), dummy, uint32_t(slot))) {
									out = std::move(dummy);
									return;
								}
							}
						}
					}
				} catch (...) {
					// Unsupported or failed admission always preserves engine loading.
				}
				func(set, slot, out);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The engine's property-level texture-set load wraps derived material overrides,
		// including parallax, environment, skin and multilayer materials.
		struct PropertyLoad
		{
			static void thunk(RE::BSLightingShaderProperty* property, void* argument)
			{
				struct Restore { LoadContext previous; ~Restore() { loadContext = previous; } } restore{ loadContext };
				try {
					if (!protectedLoad && !loadingDummy && property && property->material &&
						property->material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
						auto* material = static_cast<Material*>(property->material);
						auto* set = material->textureSet.get();
						if (loadContext.material != material)
							ForgetSourceAliases(material);
						loadContext = { material, ValidSet(set) ? set : nullptr };
					}
				} catch (...) {
					loadContext = {};
				}
				func(property, argument);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct LandscapeRecord
		{
			const RE::BSShaderMaterial* material = nullptr;
			std::shared_ptr<const LandscapeSource> source;
		};
		std::mutex landscapeMutex;
		std::unordered_map<const RE::BSGeometry*, LandscapeRecord> landscapeSources;

		// Copy authored texture paths before the shared 1x1 engine pointers can
		// erase which of the six layers supplied a particular texture.
		void RememberLandscape(RE::TESObjectLAND* land)
		{
			if (!land || !land->loadedData)
				return;
			for (uint32_t quad = 0; quad < 4; ++quad) {
				auto mesh = land->loadedData->mesh[quad];
				auto* geometry = mesh && !mesh->GetChildren().empty() && mesh->GetChildren()[0] ?
					mesh->GetChildren()[0]->AsGeometry() : nullptr;
				if (!geometry && land->loadedData->geom[quad])
					geometry = land->loadedData->geom[quad]->AsGeometry();
				if (!geometry)
					continue;
				const auto& property = geometry->GetGeometryRuntimeData().shaderProperty;
				if (!property || !property->material)
					continue;
				auto source = std::make_shared<LandscapeSource>();
				for (uint32_t layer = 0; layer < 6; ++layer) {
					auto* landTexture = layer == 0 ? land->loadedData->defQuadTextures[quad] : land->loadedData->quadTextures[quad][layer - 1];
					if (!landTexture && layer == 0)
						landTexture = RE::TESLandTexture::GetDefaultLandTexture();
					if (!landTexture)
						continue;
					auto set = Util::GetSeasonalSwap(landTexture->textureSet);
					if (!set)
						continue;
					const auto get = [&](uint32_t slot) {
						const auto* path = set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
						auto normalized = path ? Util::NormalizeTexturePath(path) : std::string{};
						return Util::IsValidTexturePath(normalized) && !normalized.starts_with(kDummyPrefix) ? normalized : std::string{};
					};
					source->diffuse[layer] = get(0);
					source->normal[layer] = get(1);
					const auto pbr = GetAuthoredPbr(set);
					const auto properties = get(NativeMaterials::kPbrPropertiesSlot);
					if (pbr || NativeMaterials::PackedPbr(properties)) {
						source->properties[layer] = properties;
						source->height[layer] = get(NativeMaterials::kPbrHeightSlot);
						if (pbr)
							source->pbr[layer] = pbr->parameters;
					}
				}
				std::scoped_lock lock(landscapeMutex);
				// Bounded by streamed terrain geometry, old material-pointer matches
				// are overwritten on every engine landscape setup.
				if (landscapeSources.size() >= 8192 && !landscapeSources.contains(geometry))
					landscapeSources.erase(landscapeSources.begin());
				landscapeSources.insert_or_assign(geometry, LandscapeRecord{ property->material, std::move(source) });
			}
		}

		struct LandscapeLoad
		{
			static bool thunk(RE::TESObjectLAND* land)
			{
				struct Restore { bool previous; ~Restore() { landscapeLoad = previous; } } restore{ landscapeLoad };
				landscapeLoad = true;
				const bool result = func(land);
				if (globals::features::dx12Control.GetExecutionPolicy().fullNative) {
					try { RememberLandscape(land); } catch (...) { /* Preserve engine loading. */ }
				}
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <class Property, uint32_t Slot>
		struct NifLoad
		{
			static void thunk(Property* property, RE::NiStream& stream)
			{
				struct Restore { bool previous; ~Restore() { protectedLoad = previous; } } restore{ protectedLoad };
				try {
					protectedLoad = protectedLoad || ProtectedModel(stream.inputFilePath);
				} catch (...) {
					protectedLoad = true;
				}
				func(property, stream);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	std::string OriginalMaterialSource(const RE::BSLightingShaderMaterialBase& material, const RE::NiSourceTexture* texture, uint32_t slot)
	{
		if (!texture || slot >= kAuthoredSlots)
			return {};
		auto& registry = SourceRegistry();
		std::scoped_lock lock(registry.mutex);
		const auto found = registry.entries.find(&material);
		if (found == registry.entries.end())
			return {};
		const auto& alias = found->second[slot];
		return alias.set == material.textureSet.get() && alias.dummy == texture ? alias.path : std::string{};
	}

	std::optional<AuthoredPbr> GetAuthoredPbr(RE::BSTextureSet* set)
	{
		auto* form = set ? skyrim_cast<RE::BGSTextureSet*>(set) : nullptr;
		const auto* config = form ? globals::features::truePBR.GetPBRTextureSetData(form) : nullptr;
		if (!config)
			return std::nullopt;
		AuthoredPbr result;
		const auto sane = [](float x, float fallback, float low, float high) {
			return std::isfinite(x) ? std::clamp(x, low, high) : fallback;
		};
		result.parameters.scales = { sane(config->roughnessScale, 1.f, 0.f, 8.f), sane(config->specularLevel, 0.04f, 0.f, 1.f),
			sane(config->displacementScale, 1.f, 0.f, 8.f), sane(config->coatSpecularLevel, 0.04f, 0.f, 1.f) };
		const auto color = [&](const RE::NiColor& c, float weight) {
			return std::array<float, 4>{ sane(c.red, 1.f, 0.f, 1.f), sane(c.green, 1.f, 0.f, 1.f), sane(c.blue, 1.f, 0.f, 1.f), weight };
		};
		result.parameters.subsurface = color(config->subsurfaceColor, sane(config->subsurfaceOpacity, 0.f, 0.f, 1.f));
		result.parameters.coat = color(config->coatColor, sane(config->coatStrength, 1.f, 0.f, 1.f));
		result.parameters.fuzz = color(config->fuzzColor, sane(config->fuzzWeight, 0.f, 0.f, 1.f));
		result.parameters.extra = { sane(config->coatRoughness, 1.f, 0.045f, 1.f), sane(config->fuzzRoughness, -1.f, -1.f, 1.f),
			sane(config->subsurfaceBalance, 0.75f, 0.f, 1.f), sane(config->innerLayerDisplacementOffset, 0.f, -1.f, 1.f) };
		const auto& glint = config->glintParameters;
		if (glint.enabled)
			result.parameters.glint = { sane(glint.screenSpaceScale, 1.5f, 1.f, 3.f), sane(glint.logMicrofacetDensity, 1.f, 1.f, 40.f),
				sane(glint.microfacetRoughness, 0.015f, 0.005f, 0.3f), sane(glint.densityRandomization, 2.f, 0.f, 5.f) };
		result.parameters.thin = { sane(config->thinSurfaceSpecularWeight, 0.5f, 0.f, 1.f),
			sane(config->thinSurfaceBackSpecularWeight, 0.5f, 0.f, 1.f),
			sane(config->thinSurfaceBackRoughnessScale, 1.f, 0.f, 3.f), 1.f };
		if (config->thinSurface || config->foliage)
			result.features |= NativeMaterials::kThin;
		if (config->foliage)
			result.features |= NativeMaterials::kPbrFoliage;
		if (config->fuzzRoughnessTexture)
			result.features |= NativeMaterials::kFuzzRoughnessMap;
		return result;
	}

	std::shared_ptr<const LandscapeSource> GetLandscapeSource(const RE::BSGeometry* geometry, const RE::BSShaderMaterial* material)
	{
		std::scoped_lock lock(landscapeMutex);
		const auto found = landscapeSources.find(geometry);
		return found != landscapeSources.end() && found->second.material == material ? found->second.source : nullptr;
	}

	unsigned DummyCount()
	{
		return dummyCount.load(std::memory_order_acquire);
	}

	unsigned DummyLogicalBytes()
	{
		return dummyBytes.load(std::memory_order_acquire);
	}

	void InstallMaterialSubstitution()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			// Full Native skips the raster TruePBR feature. Populate the read-only
			// TXST and material object tables before installing any consumers.
			globals::features::truePBR.SetupTextureSetData();
			globals::features::truePBR.SetupMaterialObjectData();
			stl::detour_thunk<TextureRequest>(REL::RelocationID(98986, 105640));
			// These are the same engine boundaries used by the existing TruePBR feature,
			// which is suppressed in Full Native sessions.
			stl::detour_thunk<PropertyLoad>(REL::RelocationID(99865, 106510));
			stl::detour_thunk<LandscapeLoad>(REL::RelocationID(18368, 18791));
			stl::write_vfunc<0x26, SetTexture<RE::BSShaderTextureSet>>(RE::BSShaderTextureSet::VTABLE[0]);
			stl::write_vfunc<0x26, SetTexture<RE::BGSTextureSet>>(RE::BGSTextureSet::VTABLE[1]);
			stl::write_vfunc<0x08, LoadMaterial<RE::BSLightingShaderMaterialBase>>(RE::BSLightingShaderMaterialBase::VTABLE[0]);
			stl::write_vfunc<0x08, LoadMaterial<RE::BSLightingShaderMaterial>>(RE::BSLightingShaderMaterial::VTABLE[0]);
			stl::write_vfunc<0x18, NifLoad<RE::BSLightingShaderProperty, 0x18>>(RE::BSLightingShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x19, NifLoad<RE::BSLightingShaderProperty, 0x19>>(RE::BSLightingShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x18, NifLoad<RE::BSGrassShaderProperty, 0x18>>(RE::BSGrassShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x19, NifLoad<RE::BSGrassShaderProperty, 0x19>>(RE::BSGrassShaderProperty::VTABLE[0]);
			logger::info("[NativeTextures] Material-local 1x1 substitution hooks installed");
		});
	}
}
