#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include <cmath>
#include "Globals.h"
#include "TruePBR.h"
#include "Utils/StringUtils.h"
#include "RE/B/BGSMaterialObject.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSTextureSet.h"
#include "RE/T/TESObjectSTAT.h"

namespace NativeMaterials
{
	using ProjectionSnapshot = std::shared_ptr<const NativeGeometry::MaterialSource::Projection>;

	// Called on the engine side. A worker processing a cached NIF receives
	// only immutable values and paths, never a reference or a shader pointer.
	inline ProjectionSnapshot CaptureProjection(const RE::TESForm* base)
	{
		if (!base || !base->Is(RE::FormType::Static))
			return {};
		const auto* object = static_cast<const RE::TESObjectSTAT*>(base)->data.materialObj;
		if (!object || !object->directionalData.singlePass)
			return {};
		const auto* profile = globals::features::truePBR.GetPBRMaterialObjectData(object);
		if (!profile)
			return {};
		const auto& d = object->directionalData;
		const auto& axis = d.ProjectionDir;
		const auto sane = [](float x, float fallback, float low, float high) {
			return std::isfinite(x) ? std::clamp(x, low, high) : fallback;
		};
		auto layer = std::make_shared<NativeGeometry::MaterialSource::Projection>();
		layer->form = object->GetFormID();
		layer->axisSpecular = { sane(axis.x, 0.f, -1.f, 1.f), sane(axis.y, 0.f, -1.f, 1.f),
			sane(axis.z, 1.f, -1.f, 1.f), sane(profile->specularLevel, 0.04f, 0.f, 1.f) };
		layer->falloff = { sane(d.falloffScale, 0.f, -16.f, 16.f), sane(d.falloffBias, 0.f, -1.f, 1.f),
			sane(d.noiseUVScale, 1.f, 0.f, 256.f), sane(d.materialUVScale, 1.f, 0.001f, 256.f) };
		const auto tint = [&](float value, size_t i) {
			return sane(value, 1.f, 0.f, 1.f) * sane(profile->baseColorScale[i], 1.f, 0.f, 10.f);
		};
		layer->tintRoughness = { tint(d.singlePassColor.red, 0), tint(d.singlePassColor.green, 1),
			tint(d.singlePassColor.blue, 2), sane(profile->roughness, 1.f, 0.045f, 1.f) };
		const auto& glint = profile->glintParameters;
		if (glint.enabled)
			layer->glint = { sane(glint.screenSpaceScale, 1.5f, 1.f, 3.f), sane(glint.logMicrofacetDensity, 1.f, 1.f, 40.f),
				sane(glint.microfacetRoughness, 0.015f, 0.005f, 0.3f), sane(glint.densityRandomization, 2.f, 0.f, 5.f) };
		// Read already-loaded properties. Do not force a new raster material load.
		for (const auto& entry : object->properties) {
			auto* property = entry ? skyrim_cast<RE::BSLightingShaderProperty*>(entry.get()) : nullptr;
			if (!property || !property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
				continue;
			const auto* lighting = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			const auto set = lighting->GetTextureSet();
			if (!set)
				continue;
			const auto original = [&](uint32_t slot) {
				const auto* path = set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
				if (!path || !*path) return std::string{};
				auto normalized = Util::NormalizeTexturePath(path);
				return Util::IsValidTexturePath(normalized) && !normalized.starts_with(NativeTextures::kDummyPrefix) ?
					normalized : std::string{};
			};
			layer->diffuse = original(0);
			layer->normal = original(NativeTextures::kNormalSlot);
			if (!layer->diffuse.empty())
				break;
		}
		return layer;
	}

	inline void BindProjection(NativeGeometry::MaterialSource& material, const ProjectionSnapshot& projection)
	{
		if (!projection || !material.acceptsProjection || material.kind != Kind::PBR)
			return;
		material.projection = projection;
		auto hash = material.identity ^ projection->form;
		for (const auto* path : { &projection->diffuse, &projection->normal })
			for (unsigned char ch : *path)
				hash = (hash ^ ch) * 1099511628211ull;
		material.identity = hash ? hash : 1;
	}
}
