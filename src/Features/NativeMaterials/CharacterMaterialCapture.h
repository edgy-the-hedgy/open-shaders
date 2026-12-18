#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../Skin.h"
#include "../HairSpecular.h"
#include "Globals.h"
#include "RE/B/BGSTextureSet.h"
#include "Utils/StringUtils.h"
#include <mutex>
#include <unordered_map>

namespace NativeMaterials
{
	// Resolve authored texture-level profiles without running baseline raster hooks.
	// Cache sidecars (including misses) by texture identity, rather than by actor.
	inline SkinMaterials::Material SkinProfile(std::string_view normal, std::string_view diffuse)
	{
		static std::mutex mutex;
		static std::unordered_map<std::string, SkinLibrary::Entry> profiles;
		const auto read = [&](std::string_view path) -> SkinLibrary::Entry {
			const auto key = SkinMaterials::TextureKey(path);
			if (key.empty())
				return {};
			{
				std::scoped_lock lock(mutex);
				if (const auto found = profiles.find(key); found != profiles.end())
					return found->second;
			}
			auto entry = SkinLibrary::Read(key);
			std::scoped_lock lock(mutex);
			if (profiles.size() >= 4096)
				profiles.erase(profiles.begin());
			return profiles.try_emplace(key, std::move(entry)).first->second;
		};
		auto entry = read(normal);
		if (entry.definition.status != SkinMaterials::Status::Valid || !entry.definition.material.enabled)
			entry = read(diffuse);
		return SkinMaterials::Resolve(entry.definition.material, globals::features::skin.settings.DefaultProfile);
	}

	inline void CaptureSkin(NativeGeometry::MaterialSource& m, RE::BSTextureSet* set, bool head)
	{
		const auto profile = SkinProfile(m.normalPath, m.diffusePath);
		using P = SkinMaterials::Parameter;
		const auto v = [&](P p) { return profile.parameters[p]; };
		m.features |= kSkinProfile;
		// Shared material parameter block: interpreted according to material kind.
		m.pbr.scales = { v(P::Roughness), v(P::SecondaryRoughness), v(P::Reflectance), v(P::SecondarySpecularStrength) };
		m.pbr.subsurface = { v(P::TransmissionEnabled) * v(P::Transmission), v(P::TransmissionDepth), v(P::ExtraEdgeRoughness), v(P::BaseColorMultiplier) };
		m.pbr.coat = { v(P::PhysicalMainRoughnessMultiplier), v(P::PhysicalSecondRoughnessMultiplier), v(P::PhysicalSpecularStrength), v(P::SpecularTextureMultiplier) };
		m.pbr.fuzz = { v(P::Fuzz), v(P::FuzzRoughness), v(P::FuzzF0), v(P::SSSAmount) };
		m.pbr.extra = { v(P::DetailEnabled) * v(P::DetailStrength), v(P::DetailTiling) * (head ? 1.f : v(P::BodyTilingMultiplier)),
			v(P::WetResponse), std::clamp(globals::features::skin.settings.ExtraSkinWetness, 0.f, 1.f) };
		m.propertiesPath = profile.textures[0];
		m.featurePath = profile.textures[1];
		m.feature2Path = profile.textures[2];
		// The package default uses the same detail normal as baseline.
		if (m.pbr.extra[0] == 0.f)
			m.feature2Path.clear();
		else if (m.feature2Path.empty())
			m.feature2Path = "shaders\\skin\\skin_detail_n.dds";
		m.heightPath.clear();
		if (set) {
			const char* path = nullptr;
			if (auto* form = skyrim_cast<RE::BGSTextureSet*>(set))
				path = form->textures[3].textureName.c_str();
			else
				path = set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(2));
			if (path)
				m.heightPath = Util::NormalizeTexturePath(path);
		}
		if (!Util::IsValidTexturePath(m.heightPath))
			m.heightPath.clear();
	}

	inline void CaptureHair(NativeGeometry::MaterialSource& m)
	{
		const auto& h = globals::features::hairSpecular.settings;
		m.features |= kHairProfile;
		m.pbr.scales = { std::clamp(h.HairGlossiness, 1.f, 256.f), std::max(h.SpecularMult, 0.f),
			std::max(h.DiffuseMult, 0.f), float(h.HairMode != 0) };
		m.pbr.extra = { h.PrimaryTangentShift, h.SecondaryTangentShift, std::max(h.HairSaturation, 0.f), std::max(h.Transmission, 0.f) };
		m.pbr.coat = { std::max(h.BaseColorMult, 0.f), std::max(h.SpecularIndirectMult, 0.f), std::max(h.DiffuseIndirectMult, 0.f), 0.f };
		if (h.EnableTangentShift)
			m.featurePath = "shaders\\hair\\tangentshift.dds";
	}
}
