#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../Skin.h"
#include "../SubsurfaceScattering.h"
#include "../HairSpecular.h"
#include "Globals.h"
#include "RE/B/BGSTextureSet.h"
#include "Utils/StringUtils.h"

namespace NativeMaterials
{
	inline std::string NativeSkinPath(std::string_view source)
	{
		if (source.empty())
			return {};
		auto path = Util::ToGameAssetPath(source);
		if (path.starts_with("data\\"))
			path.erase(0, 5);
		if (path.starts_with("shaders\\skin\\"))
			return Util::IsValidGameAssetPath(path, "shaders", ".dds") ? path : std::string{};
		path = Util::NormalizeTexturePath(path);
		return Util::IsValidTexturePath(path) ? path : std::string{};
	}

	inline void CaptureSkin(NativeGeometry::MaterialSource& m, RE::BSTextureSet* set,
		const RE::BSShaderProperty* property, RE::BSGeometry* geometry)
	{
		// Match the FaceGen mask. Unresolved owners use the base profile.
		if (auto* keyword = globals::features::subsurfaceScattering.isBeastRaceKeyword; geometry && keyword) {
			if (auto* owner = geometry->GetUserData())
				if (auto* actor = owner->As<RE::Actor>())
					if (auto* race = actor->GetRace(); race && !race->HasKeyword(keyword))
						m.features |= kHumanDiffusion;
		}
		const auto profile = globals::features::skin.ResolveNativeProfile(geometry, property, m.diffusePath, m.normalPath);
		if (!profile)
			return;
		const auto& d = profile->data;
		m.features |= kSkinProfile;
		m.pbr.scales = { d.skinParams.x, d.skinParams.y, d.skinParams2.z, d.skinParams2.x };
		m.pbr.subsurface = { d.sssParams.x * d.sssParams.w, d.sssParams.y, d.fuzzParams.w, d.skinParams2.w };
		m.pbr.coat = { d.physicalParams.x, d.physicalParams.y, d.physicalParams.z, d.skinParams.z };
		m.pbr.fuzz = { d.fuzzParams.x, d.fuzzParams.y, d.fuzzParams.z, d.sssParams.z };
		m.pbr.extra = { d.skinDetailParams.z * d.skinDetailParams.w, d.skinDetailParams.x, d.physicalParams.w, d.skinParams2.y };
		m.specularTint[3] = d.skinDetailParams.y;
		m.pbr.glint = { d.wetParams.x, d.wetParams.y, d.wetParams.z, d.wetParams.w };
		m.pbr.thin = { profile->wetness.x, profile->wetness.y, profile->wetness.z, profile->wetness.w };
		m.propertiesPath = NativeSkinPath(profile->textures[0]);
		m.featurePath = NativeSkinPath(profile->textures[1]);
		m.feature2Path = m.pbr.extra[0] != 0.f ? NativeSkinPath(profile->textures[2]) : std::string{};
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
		m.pbr.extra = { h.EnableTangentShift ? h.PrimaryTangentShift : 0.f, h.EnableTangentShift ? h.SecondaryTangentShift : 0.f, std::max(h.HairSaturation, 0.f), std::max(h.Transmission, 0.f) };
		m.pbr.coat = { std::max(h.BaseColorMult, 0.f), std::max(h.SpecularIndirectMult, 0.f), std::max(h.DiffuseIndirectMult, 0.f), 0.f };
		if (h.EnableTangentShift)
			m.featurePath = "shaders\\hair\\tangentshift.dds";
	}
}
