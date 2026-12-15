#include "NativeTextures.h"
#include "TextureSourcePolicy.h"

#include "Features/DX12/DX12Control.h"
#include "Globals.h"
#include "Hooks.h"
#include "RE/B/BSLightingShaderMaterial.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSGrassShaderProperty.h"
#include "RE/B/BSShaderTextureSet.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/N/NiStream.h"
#include "Utils/D3D.h"
#include "Utils/StringUtils.h"

#include <array>
#include <atomic>
#include <mutex>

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
		std::atomic<unsigned> dummyCount{ 0 };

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
			for (const auto prefix : { "meshes\\effects\\", "meshes\\particles\\", "meshes\\magic\\",
				 "meshes\\decals\\", "meshes\\interface\\", "meshes\\menus\\", "meshes\\sky\\" })
				if (normalized.starts_with(prefix))
					return true;
			return normalized.find("worldmap") != std::string::npos || normalized.find("mapmenu") != std::string::npos;
		}

		struct DummyPool
		{
			std::mutex mutex;
			std::array<Pointer, static_cast<size_t>(DummyKind::Count)> textures;
		};

		Pointer GetDummy(DummyKind kind)
		{
			const auto index = static_cast<size_t>(kind);
			const char* asset = kind == DummyKind::White ? kWhiteDummyAsset : kind == DummyKind::Normal ? kNormalDummyAsset : kBlackDummyAsset;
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
			if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
				!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture2D.put()))))
				return {};
			D3D11_TEXTURE2D_DESC desc{};
			texture2D->GetDesc(&desc);
			if (desc.Width != 1 || desc.Height != 1 || desc.ArraySize != 1 || desc.MipLevels != 1)
				return {};
			std::scoped_lock lock(pool->mutex);
			if (!pool->textures[index]) {
				pool->textures[index] = Pointer(source);
				dummyCount.fetch_add(1, std::memory_order_release);
			}
			return pool->textures[index];
		}

		Pointer TryMaterial(std::string_view request, const void* destination, uint32_t slot, bool verifiedSlot)
		{
			auto* catalog = globals::features::dx12Control.GetNativeTextures();
			if (!catalog || loadingDummy || protectedLoad || !loadContext.material || !loadContext.set ||
				loadContext.material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault || slot >= kAuthoredSlots)
				return {};
			const auto& material = *loadContext.material;
			// The generic engine request is admitted only at a known material field.
			// The texture-set vfunc supplies an explicit authored slot, including temporary destinations.
			if (!verifiedSlot && !((slot == kDiffuseSlot && destination == static_cast<const void*>(&material.diffuseTexture)) ||
					(slot == kNormalSlot && destination == static_cast<const void*>(&material.normalTexture))))
				return {};
			if ((destination == static_cast<const void*>(&material.diffuseTexture) && slot != kDiffuseSlot) ||
				(destination == static_cast<const void*>(&material.normalTexture) && slot != kNormalSlot))
				return {};
			const auto path = Util::NormalizeTexturePath(request);
			if (!Util::IsValidTexturePath(path))
				return {};
			uint32_t roles = 0;
			for (uint32_t index = 0; index < kAuthoredSlots; ++index) {
				const auto* other = loadContext.set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(index));
				if (other && Util::NormalizeTexturePath(other) == path)
					roles |= 1u << index;
			}
			if (roles != (1u << slot) || !MaterialCandidate(path, roles, true))
				return {};
			auto dummy = GetDummy(DummyForSlot(slot));
			return dummy && catalog->RecordSubstitution(path, roles) ? dummy : Pointer{};
		}

		void TextureRequest::thunk(const char* path, bool demand, RE::NiPointer<RE::NiTexture>& out, bool isHeightMap)
		{
			try {
				if (path && !isHeightMap) {
					const uint32_t slot = loadContext.material && static_cast<const void*>(&out) == static_cast<const void*>(&loadContext.material->diffuseTexture) ? kDiffuseSlot : kNormalSlot;
					if (auto dummy = TryMaterial(path, &out, slot, false)) {
						out = dummy;
						return;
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
					if (!protectedLoad && !loadingDummy && material && globals::features::dx12Control.GetNativeTextures() &&
						material->GetFeature() == RE::BSShaderMaterial::Feature::kDefault) {
						auto* source = ValidSet(set) ? set : material->textureSet.get();
						if (ValidSet(source))
							loadContext = { material, source };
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
					if (set && set == loadContext.set && uint32_t(slot) < kAuthoredSlots) {
						const auto* authored = set->GetTexturePath(slot);
						if (authored) {
							if (auto dummy = TryMaterial(authored, &out, uint32_t(slot), true)) {
								// TXST and its original path remain untouched.
								out = std::move(dummy);
								return;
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

	unsigned DummyCount()
	{
		return dummyCount.load(std::memory_order_acquire);
	}

	void InstallMaterialSubstitution()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			stl::detour_thunk<TextureRequest>(REL::RelocationID(98986, 105640));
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
