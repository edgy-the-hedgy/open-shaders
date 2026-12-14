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
			Pointer normal;
		};

		Pointer NormalDummy()
		{
			// A single engine-owned intrusive pointer must not be released after
			// Skyrim's memory manager shuts down. No material ownership is retained.
			static auto* pool = new DummyPool;
			{
				std::scoped_lock lock(pool->mutex);
				if (pool->normal)
					return pool->normal;
			}
			using Request = void(const char*, bool, RE::NiPointer<RE::NiTexture>&, bool);
			static REL::Relocation<Request> request{ REL::RelocationID(98986, 105640) };
			RE::NiPointer<RE::NiTexture> texture;
			request(kNormalDummyAsset, true, texture, false);
			auto* source = texture ? netimmerse_cast<RE::NiSourceTexture*>(texture.get()) : nullptr;
			if (!source || !source->name.c_str() || Util::NormalizeTexturePath(source->name.c_str()) != kNormalDummyAsset ||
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
			if (!pool->normal)
				pool->normal = Pointer(source);
			return pool->normal;
		}

		template <class T>
		struct LoadMaterial
		{
			static void thunk(Material* material, uint64_t argument, RE::BSTextureSet* set)
			{
				const auto previous = loadContext;
				struct Restore { LoadContext previous; ~Restore() { loadContext = previous; } } restore{ previous };
				loadContext = {};
				if (!protectedLoad && material && globals::features::dx12Control.GetNativeTextures() &&
					material->GetFeature() == RE::BSShaderMaterial::Feature::kDefault) {
					const auto* expected = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
					if (set && expected && set->GetRTTI() && set->GetRTTI()->IsKindOf(expected))
						loadContext = { material, set };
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
					auto* catalog = globals::features::dx12Control.GetNativeTextures();
					if (catalog && !protectedLoad && loadContext.material && set == loadContext.set &&
						uint32_t(slot) == kNormalSlot && &out == &loadContext.material->normalTexture) {
						const auto* authored = set->GetTexturePath(slot);
						const auto path = authored ? Util::NormalizeTexturePath(authored) : std::string{};
						uint32_t roles = 0;
						for (uint32_t index = 0; index < kAuthoredSlots; ++index) {
							const auto* other = set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(index));
							if (other && Util::NormalizeTexturePath(other) == path)
								roles |= 1u << index;
						}
						if (Util::IsValidTexturePath(path) && NormalCandidate(path, roles, true)) {
							auto dummy = NormalDummy();
							if (dummy && catalog->RecordNormalSubstitution(path)) {
								// TXST and its original path remain untouched. Only this
								// destination field receives the shared neutral resource.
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
				protectedLoad = protectedLoad || ProtectedModel(stream.inputFilePath);
				func(property, stream);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallNormalSubstitution()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			stl::write_vfunc<0x26, SetTexture<RE::BSShaderTextureSet>>(RE::BSShaderTextureSet::VTABLE[0]);
			stl::write_vfunc<0x26, SetTexture<RE::BGSTextureSet>>(RE::BGSTextureSet::VTABLE[1]);
			stl::write_vfunc<0x08, LoadMaterial<RE::BSLightingShaderMaterialBase>>(RE::BSLightingShaderMaterialBase::VTABLE[0]);
			stl::write_vfunc<0x08, LoadMaterial<RE::BSLightingShaderMaterial>>(RE::BSLightingShaderMaterial::VTABLE[0]);
			stl::write_vfunc<0x18, NifLoad<RE::BSLightingShaderProperty, 0x18>>(RE::BSLightingShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x19, NifLoad<RE::BSLightingShaderProperty, 0x19>>(RE::BSLightingShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x18, NifLoad<RE::BSGrassShaderProperty, 0x18>>(RE::BSGrassShaderProperty::VTABLE[0]);
			stl::write_vfunc<0x19, NifLoad<RE::BSGrassShaderProperty, 0x19>>(RE::BSGrassShaderProperty::VTABLE[0]);
			logger::info("[NativeTextures] Material-local normal substitution hooks installed");
		});
	}
}
