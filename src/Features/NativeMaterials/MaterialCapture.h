#pragma once

#include "../NativeGeometry/NativeGeometryData.h"
#include "CharacterMaterialCapture.h"
#include "Utils/ExternalEmittance.h"
#include "Terrain.h"
#include "../SnowCover.h"
#include "../Skylighting.h"
#include "../ExtendedTranslucency.h"
#include "../LODBlending.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSEffectShaderProperty.h"
#include "RE/B/BSEffectShaderMaterial.h"
#include "TruePBR.h"
#include "RE/N/NiFloatsExtraData.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiIntegerExtraData.h"
#include "../NativeTextures/TextureSourcePolicy.h"
#include "../NativeTextures/NativeTextures.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialParallax.h"
#include "RE/B/BSLightingShaderMaterialParallaxOcc.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderMaterialEye.h"
#include "RE/B/BSLightingShaderMaterialMultiLayerParallax.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialFacegen.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSEffectShaderData.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/B/BSWaterShaderMaterial.h"
#include "RE/B/BSWaterShaderProperty.h"
#include "RE/B/BSTextureSet.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/N/NiRTTI.h"
#include "Utils/StringUtils.h"

#include <bit>
#include <cmath>

namespace NativeMaterials
{
	std::shared_ptr<const NativeGeometry::MaterialSource::Fur> FindNativeFur(const std::string& diffuse, bool skin);

	// Water uses a separate shader property, not BSLightingShaderMaterialBase.
	// Keep the RTTI check explicit instead of casting an unrelated material layout.
	inline bool IsWaterProperty(const RE::BSShaderProperty* property)
	{
		const auto* rtti = property ? property->GetRTTI() : nullptr;
		return rtti && rtti->GetName() && std::string_view(rtti->GetName()) == "BSWaterShaderProperty";
	}

	inline bool IsEffectProperty(const RE::BSShaderProperty* property)
	{
		return property && property->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get();
	}

	// Zero denotes no hardware blend. Pack both NiAlphaProperty factors
	// independently of the directional opacity model and alpha test.
	inline uint32_t BlendCode(const RE::NiAlphaProperty* alpha)
	{
		if (!alpha || !alpha->GetAlphaBlending())
			return 0u;
		return 1u + (uint32_t(alpha->GetSrcBlendMode()) | (uint32_t(alpha->GetDestBlendMode()) << 4u));
	}

	template <class Mode>
	inline uint32_t EffectAddressMode(Mode mode)
	{
		if constexpr (requires { mode.underlying(); })
			return uint32_t(mode.underlying()) & 3u;
		else
			return uint32_t(mode) & 3u;
	}

	template <class Property>
	inline std::shared_ptr<const NativeGeometry::MaterialSource::Membrane> CaptureActorMembrane(const Property& property)
	{
		// Copy the actual animated effect constants while geometry is owned by the
		// engine. Different CommonLib versions expose different effect fields.
		if constexpr (requires { property.effectData->fillColor; property.effectData->rimColor;
				property.effectData->edgeExponent; property.effectData->baseTexture; property.effectData->paletteTexture;
				property.effectData->blockOutTexture; property.effectData->textureClampMode; property.effectData->baseFillAlpha;
				property.effectData->baseFillScale; property.effectData->baseRimAlpha; property.effectData->grayscaleToColor;
				property.effectData->grayscaleToAlpha; property.effectData->ignoreTextureAlpha;
				property.effectData->baseTextureProjectedUVs; property.effectData->uOffset; property.effectData->vOffset;
				property.effectData->uScale; property.effectData->vScale; }) {
			const auto& data = property.effectData;
			if (!data) return {};
			const auto path = [](const auto& texture) {
				if (!texture || !texture->name.c_str()) return std::string{};
				auto source = Util::NormalizeTexturePath(texture->name.c_str());
				return Util::IsValidTexturePath(source) && !source.starts_with(NativeTextures::kDummyPrefix) ? source : std::string{};
			};
			const auto scalar = [](float x) { return std::isfinite(x) ? std::max(x, 0.f) : 0.f; };
			auto layer = std::make_shared<NativeGeometry::MaterialSource::Membrane>();
			const auto& fill = data->fillColor;
			const auto& rim = data->rimColor;
			const float scale = scalar(data->baseFillScale);
			layer->fill = { scalar(fill.red) * scale, scalar(fill.green) * scale, scalar(fill.blue) * scale,
				scalar(fill.alpha) * scalar(data->baseFillAlpha) };
			layer->rim = { scalar(rim.red), scalar(rim.green), scalar(rim.blue), scalar(rim.alpha) * scalar(data->baseRimAlpha) };
			layer->exponent = std::clamp(scalar(data->edgeExponent), 0.001f, 128.f);
			layer->uv = { data->uScale, data->vScale, data->uOffset, data->vOffset };
			if (!std::ranges::all_of(layer->uv, [](float x) { return std::isfinite(x); })) return {};
			layer->base = path(data->baseTexture);
			layer->palette = path(data->paletteTexture);
			layer->mask = path(data->blockOutTexture);
			layer->flags = (data->grayscaleToColor ? 1u : 0u) | (data->grayscaleToAlpha ? 2u : 0u) |
				(data->ignoreTextureAlpha ? 4u : 0u) | (data->baseTextureProjectedUVs ? 8u : 0u);
			layer->clampMode = EffectAddressMode(data->textureClampMode);
			return layer;
		}
		return {};
	}

	// Capture the original effect asset and authored tint, rather than a DX11 render target.
	inline NativeGeometry::MaterialSource CaptureEffectMaterial(const RE::BSShaderProperty* property, const RE::BSGeometry* geometry)
	{
		NativeGeometry::MaterialSource result;
		result.kind = Kind::Effect;
		const auto* effect = static_cast<const RE::BSEffectShaderProperty*>(property);
		auto material = const_cast<RE::BSEffectShaderProperty*>(effect)->GetMaterial();
		if (!material)
			return result;
		result.diffusePath = Util::NormalizeTexturePath(material->sourceTexturePath.c_str());
		if (!Util::IsValidTexturePath(result.diffusePath))
			result.diffusePath.clear();
		using EffectFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(EffectFlag::kGrayscaleToPaletteColor)) result.features |= 1u;
		if (property->flags.any(EffectFlag::kGrayscaleToPaletteAlpha)) result.features |= 2u;
		if (result.features) {
			auto palette = material->greyscaleTexturePath.empty() ? std::string{} : Util::NormalizeTexturePath(material->greyscaleTexturePath.c_str());
			if (!Util::IsValidTexturePath(palette) && material->greyscaleTexture && material->greyscaleTexture->name.c_str())
				palette = Util::NormalizeTexturePath(material->greyscaleTexture->name.c_str());
			if (Util::IsValidTexturePath(palette) && !palette.starts_with(NativeTextures::kDummyPrefix))
				result.featurePath = std::move(palette);
			else if (material->greyscaleTexturePath.empty() && !material->greyscaleTexture)
				result.features = 0u;  // No palette was authored. The source is ordinary color.
		}
		// The palette bits remain isolated in features so ordinary effects retain
		// their color sampling mode. The effect-only PBR lanes carry falloff,
		// projection and vertex-selection data without adding any GPU buffers.
		result.clampMode = EffectAddressMode(material->effectClampMode);
		const bool projected = property->flags.any(EffectFlag::kProjectedUV);
		const bool falloff = property->flags.any(EffectFlag::kFalloff);
		result.pbr.subsurface = { material->falloffStartAngle, material->falloffStopAngle,
			material->falloffStartOpacity, material->falloffStopOpacity };
		const bool validFalloff = falloff && std::ranges::all_of(result.pbr.subsurface, [](float x) { return std::isfinite(x); });
		if (!validFalloff) result.pbr.subsurface = { 0.f, 1.f, 1.f, 1.f };
		result.pbr.extra = { validFalloff ? 1.f : 0.f, 0.f,
			!projected && property->flags.any(EffectFlag::kVertexColors) ? 1.f : 0.f,
			!projected && property->flags.any(EffectFlag::kVertexColors, EffectFlag::kVertexAlpha) ? 1.f : 0.f };
		// Effect.hlsl uses the distance from the card to opaque scene depth.
		// Effects do not use the third PBR scale, so keep the surface ABI intact.
		result.pbr.scales[2] = property->flags.any(EffectFlag::kSoftEffect) &&
			std::isfinite(material->softFalloffDepth) && material->softFalloffDepth > 0.f ?
			std::min(material->softFalloffDepth, 65504.f) : 0.f;
		if (projected && geometry) {
			const auto& bound = geometry->worldBound;
			if (std::isfinite(bound.radius) && bound.radius > 0.f && std::isfinite(bound.center.x) &&
				std::isfinite(bound.center.y) && std::isfinite(bound.center.z)) {
				result.pbr.coat = { bound.center.x, bound.center.y, bound.center.z, 0.5f / bound.radius };
				result.pbr.extra[1] = 1.f;
			}
		}
		// Preserve the distinction between an untextured effect and a missing asset.
		result.pbr.scales[1] = material->sourceTexturePath.empty() && !material->sourceTexture ? 1.f : 0.f;
		if (result.diffusePath.empty() && material->sourceTexture && material->sourceTexture->name.c_str()) {
			auto path = Util::NormalizeTexturePath(material->sourceTexture->name.c_str());
			if (Util::IsValidTexturePath(path) && !path.starts_with(NativeTextures::kDummyPrefix))
				result.diffusePath = std::move(path);
		}
		result.uvTransform = { material->texCoordScale[0].x, material->texCoordScale[0].y,
			material->texCoordOffset[0].x, material->texCoordOffset[0].y };
		if (!std::ranges::all_of(result.uvTransform, [](float x) { return std::isfinite(x); }))
			result.uvTransform = { 1.f, 1.f, 0.f, 0.f };
		result.tint = { material->baseColor.red, material->baseColor.green, material->baseColor.blue };
		// Mirror the raster pass rule while the placement is still available.
		// An explicit ExtraEmittanceSource keeps its own color.
		const bool suppressWeather = geometry && ExternalEmittance::ShouldSuppress(property, geometry);
		const bool sceneLit = property->flags.any(EffectFlag::kEffectLighting) &&
			(!property->flags.any(EffectFlag::kExternalEmittance) || suppressWeather);
		// Same lighting influence byte as NativeParticleImport. Effects have
		// no fuzz lobe, so these lanes remain local to the effect material.
		result.pbr.fuzz = { float(material->unk81) / 255.f, sceneLit ? 1.f : 0.f, suppressWeather ? 1.f : 0.f, 0.f };
		if (auto emittance = effect->emittanceColor; emittance && !suppressWeather) {
			result.tint[0] *= emittance->red;
			result.tint[1] *= emittance->green;
			result.tint[2] *= emittance->blue;
		}
		// The material ABI stores tint as UNORM; keep HDR emittance in the
		// floating-point scale instead of clipping the hue or intensity.
		for (auto& channel : result.tint)
			channel = std::isfinite(channel) ? std::max(channel, 0.f) : 0.f;
		const float tintScale = std::max({ 1.f, result.tint[0], result.tint[1], result.tint[2] });
		for (auto& channel : result.tint)
			channel /= tintScale;
		result.pbr.scales[0] = tintScale * (std::isfinite(material->baseColorScale) ? std::max(material->baseColorScale, 0.f) : 1.f);
		result.translucencyAlpha = uint32_t(std::clamp(std::isfinite(material->baseColor.alpha) ? material->baseColor.alpha : 1.f, 0.f, 1.f) * 255.f + 0.5f);
		// Effect.hlsl applies PropertyColor.w after the soft discard and before
		// the alpha palette. Keep it separate from BaseColor.a in the effect ABI.
		result.pbr.scales[3] = std::isfinite(property->alpha) ? std::clamp(property->alpha, 0.f, 1.f) : 1.f;
		result.translucency = 4u;
		if (geometry) {
			const auto& runtime = geometry->GetGeometryRuntimeData();
			auto* alphaProperty = runtime.alphaProperty && runtime.alphaProperty->GetRTTI() == globals::rtti::NiAlphaPropertyRTTI.get() ?
				static_cast<RE::NiAlphaProperty*>(runtime.alphaProperty.get()) : nullptr;
			result.blendCode = BlendCode(alphaProperty);
			if (alphaProperty && alphaProperty->GetAlphaBlending() &&
				alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne)
				result.translucency = 5u;
		}
		uint64_t hash = 14695981039346656037ull;
		const auto add = [&](uint32_t value) { hash = (hash ^ value) * 1099511628211ull; };
		for (unsigned char ch : result.diffusePath) add(ch);
		for (unsigned char ch : result.featurePath) add(ch);
		for (float uv : result.uvTransform) add(std::bit_cast<uint32_t>(uv));
		add(result.features);
		for (float tint : result.tint) add(std::bit_cast<uint32_t>(tint));
		add(result.clampMode);
		for (const auto* values : { &result.pbr.scales, &result.pbr.subsurface, &result.pbr.coat, &result.pbr.fuzz, &result.pbr.extra })
			for (float value : *values) add(std::bit_cast<uint32_t>(value));
		add(result.translucency);
		add(result.translucencyAlpha);
		add(result.blendCode);
		result.identity = hash;
		return result;
	}

	// Reuse the material parameter block for water (disjoint from lighting PBR).
	// Each surface owns its optical profile, including overlapping river and lake meshes.
	template <class Water>
	inline void CaptureWaterProfile(NativeGeometry::MaterialSource& result, const Water& water)
	{
		const auto nonnegative = [](float x, float fallback) {
			return std::isfinite(x) ? std::max(x, 0.f) : fallback;
		};
		if constexpr (requires { water.shallowWaterColor.red; water.deepWaterColor.red;
				water.reflectionAmount; water.specularPower; water.refractionMagnitude; }) {
			const auto& shallow = water.shallowWaterColor;
			const auto& deep = water.deepWaterColor;
			result.pbr.subsurface = { nonnegative(shallow.red, 0.f), nonnegative(shallow.green, 0.f),
				nonnegative(shallow.blue, 0.f), 1024.f };
			if constexpr (requires { water.aboveWaterFogDistFar; })
				result.pbr.subsurface[3] = nonnegative(water.aboveWaterFogDistFar, 1024.f);
			result.pbr.coat = { nonnegative(deep.red, 0.f), nonnegative(deep.green, 0.f),
				nonnegative(deep.blue, 0.f), nonnegative(water.reflectionAmount, 1.f) };
			result.pbr.scales = { nonnegative(water.specularPower, 256.f), nonnegative(water.refractionMagnitude, 1.f), 0.f, 1.f };
			result.features |= kWaterProfile;
		}
		if constexpr (requires { water.normalTexture1; water.normalTexture2; water.normalTexture3; }) {
			const auto source = [](const auto& texture) {
				if (!texture || !texture->name.c_str()) return std::string{};
				auto path = Util::NormalizeTexturePath(texture->name.c_str());
				return Util::IsValidTexturePath(path) && !path.starts_with(NativeTextures::kDummyPrefix) ? path : std::string{};
			};
			result.normalPath = source(water.normalTexture1);
			result.propertiesPath = source(water.normalTexture2);
			result.featurePath = source(water.normalTexture3);
			if (result.features & kWaterFlow) {
				if constexpr (requires { water.normalTexture4; })
					result.feature2Path = source(water.normalTexture4);
				if constexpr (requires { water.flowmapScale; })
					result.pbr.scales[2] = nonnegative(water.flowmapScale, 1.f);
			}
			for (size_t i = 0; i < 3; ++i) {
				if constexpr (requires { water.uvScaleA[i]; water.amplitudeA[i]; }) {
					result.pbr.fuzz[i] = nonnegative(water.uvScaleA[i], 1.f);
					result.pbr.extra[i] = nonnegative(water.amplitudeA[i], 0.1f);
				} else {
					result.pbr.fuzz[i] = float(1u << i);
					result.pbr.extra[i] = 0.1f;
				}
			}
		}
		for (const auto* path : { &result.normalPath, &result.propertiesPath, &result.featurePath, &result.feature2Path })
			for (unsigned char ch : *path)
				result.identity = (result.identity ^ ch) * 1099511628211ull;
		for (const auto* values : { &result.pbr.scales, &result.pbr.subsurface, &result.pbr.coat, &result.pbr.fuzz, &result.pbr.extra })
			for (float value : *values)
				result.identity = (result.identity ^ std::bit_cast<uint32_t>(value)) * 1099511628211ull;
	}

	// Full Native reads the packed NIF parameters directly, without installing
	// the TruePBR material subclass or changing the engine shader property.
	inline void CapturePbrOverrides(NativeGeometry::MaterialSource& result, const RE::BSLightingShaderMaterialBase& lighting,
		const RE::BSShaderProperty* property, bool hasDefinition)
	{
		auto& p = result.pbr;
		using Feature = RE::BSShaderMaterial::Feature;
		const auto finite = [](float v, float fallback, float high = 1.f) {
			return std::isfinite(v) ? std::clamp(v, 0.f, high) : fallback;
		};
		if (!hasDefinition && property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen)) {
			p.scales[0] = finite(lighting.specularColorScale, 1.f, 8.f);
			p.scales[1] = finite(lighting.specularPower, 0.04f);
			p.scales[2] = finite(lighting.rimLightPower, 1.f, 8.f);
			const auto& c = lighting.specularColor;
			const std::array<float, 4> layer{ finite(c.red, 1.f), finite(c.green, 1.f),
				finite(c.blue, 1.f), finite(lighting.subSurfaceLightRolloff, 0.f) };
			if (result.features & kSubsurface)
				p.subsurface = layer;
			if (result.features & kCoat)
				p.coat = layer;
			if (lighting.GetFeature() == Feature::kMultilayerParallax) {
				const auto& multi = static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax&>(lighting);
				if (result.features & kCoat) {
					p.extra[0] = finite(multi.parallaxLayerThickness, 1.f);
					p.scales[3] = finite(multi.parallaxRefractionScale, 0.04f);
				} else if (result.features & kFuzz) {
					p.fuzz = { finite(multi.parallaxLayerThickness, 1.f), finite(multi.parallaxRefractionScale, 1.f),
						finite(multi.parallaxInnerLayerUScale, 1.f), finite(multi.parallaxInnerLayerVScale, 0.f) };
					p.extra[1] = multi.envmapScale < 1.f ? finite(multi.envmapScale, 0.f) : -1.f;
				} else if (property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kFitSlope)) {
					p.glint = { std::max(1.f, finite(multi.parallaxLayerThickness, 1.5f, 3.f)),
						finite(multi.parallaxRefractionScale, 1.f, 40.f), std::max(0.005f, finite(multi.parallaxInnerLayerUScale, 0.015f, 0.3f)),
						finite(multi.parallaxInnerLayerVScale, 2.f, 5.f) };
				}
			}
		}
		p.thin[3] = finite(globals::features::truePBR.settings.VertexAOStrength, 1.f);
		if (!property || (result.features & (kCoat | kHair)) || lighting.GetFeature() != Feature::kDefault)
			return;
		const auto parameters = [&](const char* name, uint32_t count) -> const float* {
			const auto* extra = const_cast<RE::BSShaderProperty*>(property)->GetExtraData(name);
			const auto* data = extra ? netimmerse_cast<const RE::NiFloatsExtraData*>(extra) : nullptr;
			if (!data || data->size != count || !data->value)
				return nullptr;
			for (uint32_t i = 0; i < count; ++i)
				if (!std::isfinite(data->value[i])) return nullptr;
			return data->value;
		};
		if (const auto* v = parameters("PBRThinSurface", 4)) {
			p.extra[2] = finite(v[0], 0.75f);
			p.thin[0] = finite(v[1], 0.5f);
			p.thin[1] = finite(v[2], 0.5f);
			p.thin[2] = finite(v[3], 1.f, 3.f);
		}
		if (const auto* v = parameters("PBRFuzz", 2); v && (v[1] == 0.f || v[1] == 1.f)) {
			p.extra[1] = v[0] < 0.f ? -1.f : std::min(v[0], 1.f);
			result.features = (result.features & ~kFuzzRoughnessMap) | (v[1] == 1.f ? kFuzzRoughnessMap : 0u);
		}
	}

	// Capture authored material inputs while the engine owns the shader property.
	inline NativeGeometry::MaterialSource CaptureMaterial(const RE::BSShaderMaterial* material, std::string_view alphaDiffusePath = {},
		const RE::BSShaderProperty* property = nullptr, RE::BSTextureSet* skinTextures = nullptr, bool actorMaterial = false, const RE::BSGeometry* geometry = nullptr)
	{
		NativeGeometry::MaterialSource result;
		if (IsEffectProperty(property))
			return CaptureEffectMaterial(property, geometry);
		if (IsWaterProperty(property)) {
			result.kind = Kind::Water;
			// Optical defaults are independent of texture residency. The water property
			// is not layout-compatible with a lighting material or texture set.
			using WaterFlag = RE::BSWaterShaderProperty::WaterFlag;
			const auto& flags = static_cast<const RE::BSWaterShaderProperty*>(property)->waterFlags;
			if (flags.any(WaterFlag::kEnableFlowmap)) result.features |= kWaterFlow;
			if (flags.any(WaterFlag::kBlendNormals)) result.features |= kWaterBlendNormals;
			if (flags.any(WaterFlag::kVertexUV)) result.features |= kWaterVertexUV;
			result.identity = 0x5741544552ull ^ result.features;
			if (material)
				CaptureWaterProfile(result, *static_cast<const RE::BSWaterShaderMaterial*>(material));
			return result;
		}
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kLighting)
			return result;
		const auto& lighting = *static_cast<const RE::BSLightingShaderMaterialBase*>(material);
		uint64_t hash = 14695981039346656037ull;
		const auto add = [&](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ull; };
		std::array<std::string, NativeTextures::kAuthoredSlots> authoredPaths;
		if (const auto textures = lighting.GetTextureSet(); textures) {
			for (uint32_t slot = 0; slot < NativeTextures::kAuthoredSlots; ++slot) {
				std::string path;
				if (const auto* authored = textures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot)))
					path = Util::NormalizeTexturePath(authored);
				authoredPaths[slot] = path;
				add(uint8_t(slot));
				for (const unsigned char byte : path)
					add(byte);
				add(0);
				if (slot == 0)
					result.diffusePath = path;
				else if (slot == NativeTextures::kNormalSlot && Util::IsValidTexturePath(path))
					result.normalPath = path;
			}
		}
		const auto validSource = [](std::string_view path) {
			return Util::IsValidTexturePath(path) && !path.starts_with(NativeTextures::kDummyPrefix);
		};
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto feature = material->GetFeature();
		using Feature = RE::BSShaderMaterial::Feature;
		const bool terrain = IsTerrain(property);
		// A prepared NIF can be captured before the scene graph has world bounds.
		const bool unplaced = geometry && geometry->worldBound.radius == 0.f && !const_cast<RE::BSGeometry*>(geometry)->GetUserData();
		result.weatherOccluder = !actorMaterial && property && (!geometry || unplaced || geometry->worldBound.radius > 32.f) &&
			Skylighting::IsWeatherOccluder(*property, const_cast<RE::BSGeometry*>(geometry));
		add(uint8_t(result.weatherOccluder));
		const bool useVertexColor = IsLayeredTerrain(feature) || feature == Feature::kTreeAnim ||
			(property && property->flags.any(Flag::kVertexColors));
		if (useVertexColor && !(terrain && globals::features::lodBlending.settings.DisableTerrainVertexColors))
			result.features |= kVertexColor;
		if (property && property->flags.any(Flag::kSpecular))
			result.features |= kHasSpecular;
		const bool skinMaterial = feature == Feature::kFaceGen || feature == Feature::kFaceGenRGBTint;
		const auto boundPath = [&](const auto& texture) {
			return texture && texture->name.c_str() ? Util::NormalizeTexturePath(texture->name.c_str()) : std::string{};
		};
		const auto selectSource = [&](std::string& path, const auto& texture, uint32_t slot) {
			const auto live = boundPath(texture);
			if (texture && !validSource(live)) {
				auto original = NativeTextures::OriginalMaterialSource(lighting, texture.get(), slot);
				if (validSource(original)) {
					path = std::move(original);
					return;
				}
			}
			if (validSource(live)) {
				path = live;
				return;
			}
			if (skinTextures && skinMaterial && !validSource(path)) {
				if (const auto* authored = skinTextures->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot))) {
					auto skin = Util::NormalizeTexturePath(authored);
					if (validSource(skin)) {
						path = std::move(skin);
						return;
					}
				}
			}
			if (!validSource(path))
				path.clear();
		};
		selectSource(result.diffusePath, lighting.diffuseTexture, NativeTextures::kDiffuseSlot);
		selectSource(result.normalPath, lighting.normalTexture, NativeTextures::kNormalSlot);
		const auto alphaSource = Util::NormalizeTexturePath(alphaDiffusePath);
		if (validSource(alphaSource) && result.diffusePath.empty())
			result.diffusePath = alphaSource;
		// Start with the NIF technique. Only that technique can assign specialized slots.
		if (feature == Feature::kTreeAnim) {
			result.kind = Kind::Foliage;
			result.features |= kTreeAnimation;
		}
		// Full Native leaves TruePBR's material replacement inactive, so this is
		// the original six-layer landscape layout (base plus five additional tiles).
		if (IsLayeredTerrain(feature)) {
			const auto* landscape = feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend ?
				static_cast<const RE::BSLightingShaderMaterialLandscape*>(material) : nullptr;
			result.kind = Kind::Landscape;
			auto layers = std::make_shared<NativeGeometry::MaterialSource::LandscapeLayers>();
			for (size_t layer = 0; layer < layers->diffuse.size(); ++layer) {
				const auto path = [&](const auto& texture) {
					const auto name = texture ? Util::NormalizeTexturePath(texture->name.c_str()) : std::string{};
					return validSource(name) ? name : std::string{};
				};
				if (landscape) {
					layers->diffuse[layer] = path(landscape->landscapeDiffuseTexture[layer]);
					layers->normal[layer] = path(landscape->landscapeNormalTexture[layer]);
				}
			}
			if (const auto authored = NativeTextures::GetLandscapeSource(geometry, material)) {
				if (!authored->diffuse[0].empty()) result.diffusePath = authored->diffuse[0];
				if (!authored->normal[0].empty()) result.normalPath = authored->normal[0];
				result.propertiesPath = authored->properties[0];
				result.heightPath = authored->height[0];
				result.pbr = authored->pbr[0];
				for (size_t layer = 0; layer < layers->diffuse.size(); ++layer) {
					if (!authored->diffuse[layer + 1].empty()) layers->diffuse[layer] = authored->diffuse[layer + 1];
					if (!authored->normal[layer + 1].empty()) layers->normal[layer] = authored->normal[layer + 1];
					layers->properties[layer] = authored->properties[layer + 1];
					layers->height[layer] = authored->height[layer + 1];
					layers->pbr[layer] = authored->pbr[layer + 1];
				}
			}
			// The first tile is the base pair. The other five use the extra texture slots.
			// This lane is unused by landscape and survives the common PBR scale packing.
			uint32_t snowMask = 0;
			if (landscape && landscape->numLandscapeTextures <= 6u) {
				for (uint32_t layer = 0; layer < 6u; ++layer) {
					const float snow = landscape->textureIsSnow[layer];
					if (std::isfinite(snow) && snow > 0.f)
						snowMask |= 1u << layer;
				}
			}
			result.pbr.extra[0] = float(snowMask);
			const bool pbrTerrain = !result.propertiesPath.empty() ||
				std::ranges::any_of(layers->properties, [](const auto& path) { return !path.empty(); });
			result.pbr.extra[1] = pbrTerrain ? std::clamp(globals::features::truePBR.settings.VertexAOStrength, 0.f, 1.f) : -1.f;
			result.landscape = std::move(layers);
		} else if (IsTerrain(property)) {
			result.kind = Kind::Distant;
		}
		// TruePBR uses the original NIF MenuScreen marker before converting the material.
		// Terrain has an independent per-tile TXST contract.
		const auto authoredPbr = !terrain ? NativeTextures::GetAuthoredPbr(lighting.textureSet.get()) : std::nullopt;
		const bool packedSlot = validSource(authoredPaths[kPbrPropertiesSlot]);
		if (!terrain && UsePbrLayout(bool(authoredPbr), property && property->flags.any(Flag::kMenuScreen), packedSlot)) {
			result.kind = Kind::PBR;
			if (packedSlot) result.propertiesPath = authoredPaths[kPbrPropertiesSlot];
			if (validSource(authoredPaths[kPbrHeightSlot])) result.heightPath = authoredPaths[kPbrHeightSlot];
			if (validSource(authoredPaths[kPbrEmissionSlot])) result.emissionPath = authoredPaths[kPbrEmissionSlot];
			if (validSource(authoredPaths[kPbrFeature0Slot])) result.featurePath = authoredPaths[kPbrFeature0Slot];
			if (validSource(authoredPaths[kPbrFeature1Slot])) result.feature2Path = authoredPaths[kPbrFeature1Slot];
			if (property) {
				if (property->flags.any(Flag::kMultiLayerParallax)) {
					result.features |= kCoat;
					if (property->flags.any(Flag::kBackLighting)) result.features |= kCoatNormal;
					if (property->flags.any(Flag::kEffectLighting)) result.features |= kColoredCoat;
					if (property->flags.any(Flag::kSoftLighting)) result.features |= kInterlayer;
				}
				else if (property->flags.any(Flag::kBackLighting)) result.features |= kHair;
				else {
					if (property->flags.any(Flag::kRimLighting)) result.features |= kSubsurface;
					if (property->flags.any(Flag::kSoftLighting)) result.features |= kFuzz;
					if (property->flags.any(Flag::kAnisotropicLighting, Flag::kEffectLighting)) result.features |= kThin;
					if (property->flags.any(Flag::kEffectLighting)) result.features |= kPbrFoliage;
				}
			}
			if (authoredPbr) {
				result.pbr = authoredPbr->parameters;
				if ((result.features & (kCoat | kHair)) == 0)
					result.features |= authoredPbr->features;
			}
			CapturePbrOverrides(result, lighting, property, bool(authoredPbr));
			result.acceptsProjection = !actorMaterial && property &&
				!property->flags.any(Flag::kMultiLayerParallax);
		}
		const auto authoredOrLive = [&](uint32_t slot, const auto& texture) {
			auto live = boundPath(texture);
			if (validSource(live))
				return live;
			if (texture) {
				auto original = NativeTextures::OriginalMaterialSource(lighting, texture.get(), slot);
				if (validSource(original))
					return original;
			}
			return validSource(authoredPaths[slot]) ? authoredPaths[slot] : std::string{};
		};
		if (result.kind != Kind::PBR && result.kind != Kind::Landscape) {
			// Explicit legacy displacement is TXST height (4), not the PS t3 binding.
			if (feature == Feature::kParallax)
				result.heightPath = authoredOrLive(kLegacyHeightSlot, static_cast<const RE::BSLightingShaderMaterialParallax*>(material)->heightTexture);
			else if (feature == Feature::kParallaxOcc)
				result.heightPath = authoredOrLive(kLegacyHeightSlot, static_cast<const RE::BSLightingShaderMaterialParallaxOcc*>(material)->heightTexture);
			if ((feature == Feature::kParallax || feature == Feature::kParallaxOcc) && !result.heightPath.empty())
				result.kind = Kind::Parallax;
			// Complex material maps are environment masks, regardless of filename.
			std::string environmentMask;
			if (feature == Feature::kEnvironmentMap)
				environmentMask = authoredOrLive(kLegacyEnvironmentMaskSlot, static_cast<const RE::BSLightingShaderMaterialEnvmap*>(material)->envMaskTexture);
			else if (feature == Feature::kMultilayerParallax)
				environmentMask = authoredOrLive(kLegacyEnvironmentMaskSlot, static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax*>(material)->envMaskTexture);
			if (feature == Feature::kMultilayerParallax) {
				const auto& multi = *static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax*>(material);
				result.innerLayerPath = authoredOrLive(6u, multi.layerTexture);
				if (std::isfinite(multi.envmapScale)) result.pbr.extra[0] = std::max(multi.envmapScale, 0.f);
				if (!result.innerLayerPath.empty() && std::isfinite(multi.parallaxLayerThickness) &&
					std::isfinite(multi.parallaxRefractionScale) && std::isfinite(multi.parallaxInnerLayerUScale) &&
					std::isfinite(multi.parallaxInnerLayerVScale)) {
					result.features |= kLegacyInnerLayer;
					result.pbr.coat = { multi.parallaxLayerThickness, multi.parallaxRefractionScale,
						multi.parallaxInnerLayerUScale, multi.parallaxInnerLayerVScale };
				}
			}
			if (property && property->flags.any(Flag::kGlowMap) && validSource(authoredPaths[kLegacyGlowSlot]))
				result.emissionPath = authoredPaths[kLegacyGlowSlot];
			if (feature == Feature::kEnvironmentMap || feature == Feature::kMultilayerParallax) {
				result.propertiesPath = std::move(environmentMask);
				result.kind = Kind::Complex;
				if (feature == Feature::kEnvironmentMap) {
					const auto scale = static_cast<const RE::BSLightingShaderMaterialEnvmap*>(material)->envMapScale;
					result.pbr.extra[0] = std::isfinite(scale) ? std::max(scale, 0.f) : 1.f;
				}
			}
			if (result.kind == Kind::Complex && result.heightPath.empty() && validSource(result.propertiesPath)) {
				result.heightPath = result.propertiesPath;
				result.features |= kHeightAlpha;
			}
		}
		if (result.kind != Kind::PBR) {
			if (skinMaterial)
				result.kind = Kind::Skin;
			else if (feature == Feature::kHairTint)
				result.kind = Kind::Hair;
			else if (feature == Feature::kEye) {
				result.kind = Kind::Eye;
				const auto& eye = *static_cast<const RE::BSLightingShaderMaterialEye*>(material);
				result.propertiesPath = authoredOrLive(kLegacyEnvironmentMaskSlot, eye.envMaskTexture);
				const auto& left = eye.eyeCenter[0];
				const auto& right = eye.eyeCenter[1];
				result.pbr.subsurface = { left.x, left.y, left.z, 1.f };
				result.pbr.coat = { right.x, right.y, right.z, 1.f };
				result.pbr.scales[0] = std::isfinite(eye.envMapScale) ? std::max(eye.envMapScale, 0.f) : 1.f;
			}
		}
		if (feature == Feature::kFaceGen && result.kind == Kind::Skin) {
			const auto& face = *static_cast<const RE::BSLightingShaderMaterialFacegen*>(material);
			result.tintPath = authoredOrLive(kLegacyEnvironmentMaskSlot, face.tintTexture);
			result.detailPath = authoredOrLive(kLegacyGlowSlot, face.detailTexture);
			if (!result.tintPath.empty() || !result.detailPath.empty())
				result.features |= kFaceMaps;
		}
		if (feature == Feature::kFaceGenRGBTint && result.kind == Kind::Skin) {
			const auto& color = static_cast<const RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor;
			result.tint = { color.red, color.green, color.blue };
			result.features |= kFaceTint;
		} else if (feature == Feature::kHairTint && result.kind == Kind::Hair) {
			const auto& color = static_cast<const RE::BSLightingShaderMaterialHairTint*>(material)->tintColor;
			result.tint = { color.red, color.green, color.blue };
			result.features |= kHairTint;
		}
		for (auto& value : result.tint)
			value = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 1.0f;
		if (property && property->flags.any(Flag::kModelSpaceNormals))
			result.features |= kModelSpaceNormal;
		if ((result.features & kModelSpaceNormal) && result.kind != Kind::PBR && result.kind != Kind::Landscape &&
			result.kind != Kind::Distant)
			result.glossPath = authoredOrLive(7u, lighting.specularBackLightingTexture);
		if (std::isfinite(lighting.specularPower) && lighting.specularPower >= 0.0f)
			result.roughness = std::clamp(std::pow(2.0f / (lighting.specularPower + 2.0f), 0.25f), 0.045f, 1.0f);
		if (std::isfinite(lighting.specularColorScale) && lighting.specularColorScale >= 0.0f) {
			const auto& color = lighting.specularColor;
			const float level = std::max({ color.red, color.green, color.blue });
			if (std::isfinite(level) && level > 0.f && std::isfinite(color.red) && std::isfinite(color.green) && std::isfinite(color.blue))
				result.specularTint = { std::max(color.red, 0.f) / level, std::max(color.green, 0.f) / level, std::max(color.blue, 0.f) / level, std::min(level * lighting.specularColorScale, 65504.f) };
			if (std::isfinite(level))
				result.specular = std::clamp(0.04f * level * lighting.specularColorScale, 0.0f, 0.95f);
		}
		if (!terrain && property && property->flags.any(Flag::kOwnEmit) && property->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
			const auto* shader = static_cast<const RE::BSLightingShaderProperty*>(property);
			if (const auto* c = shader->emissiveColor; c && std::isfinite(shader->emissiveMult)) {
				const auto channel = [&](float value) {
					const float radiance = value * shader->emissiveMult;
					return std::isfinite(radiance) ? std::clamp(radiance, 0.f, 65504.f) : 0.f;
				};
				result.emissive = { channel(c->red), channel(c->green), channel(c->blue), 1.f };
			}
		}
		if (result.kind == Kind::Skin)
			CaptureSkin(result, lighting.textureSet ? lighting.textureSet.get() : skinTextures,
				property, actorMaterial ? const_cast<RE::BSGeometry*>(geometry) : nullptr);
		else if (result.kind == Kind::Hair && globals::features::hairSpecular.settings.Enabled) {
			CaptureHair(result);
			if (property && property->flags.any(Flag::kBackLighting))
				result.feature2Path = authoredOrLive(7u, lighting.specularBackLightingTexture);
		}
		if (actorMaterial && !result.diffusePath.empty() && result.kind != Kind::Eye &&
			result.kind != Kind::Landscape && result.kind != Kind::Water && result.kind != Kind::Effect)
			result.fur = FindNativeFur(result.diffusePath, skinMaterial);
		if (property && !terrain)
			result.features |= WinterMaterialFeatures(uint64_t(property->flags.underlying()), property->flags.any(Flag::kProjectedUV), actorMaterial);
		if (geometry && !actorMaterial && !terrain &&
			SnowCover::IsNativeRooftop(const_cast<RE::BSGeometry*>(geometry)->GetUserData()))
			result.features |= kRooftop;
		// Keep an explicit optical response separate from alpha coverage. Only
		// world lighting materials can supply this byte. Skin, worn gear and
		// animated effects must never gain refraction from their alpha channel.
		const bool refractive = property && !actorMaterial && !skinMaterial && !(result.features & kAuthoredSnow) &&
			property->flags.any(Flag::kRefraction, Flag::kTempRefraction) &&
			(result.kind == Kind::Legacy || result.kind == Kind::Complex || result.kind == Kind::Parallax || result.kind == Kind::PBR) &&
			!(result.features & (kHair | kPbrFoliage | kSkinProfile | kHairProfile));
		if (refractive && std::isfinite(lighting.refractionPower))
			result.features |= uint32_t(std::clamp(std::abs(lighting.refractionPower), 0.f, 1.f) * 255.f + 0.5f) << 24u;
		// Include the effective path even when it came from a live texture binding.
		add(0xff);
		for (const auto* path : { &result.diffusePath, &result.normalPath, &result.propertiesPath, &result.heightPath, &result.emissionPath, &result.featurePath, &result.feature2Path,
			&result.glossPath, &result.tintPath, &result.detailPath, &result.innerLayerPath }) {
			for (const unsigned char byte : *path)
				add(byte);
			add(0);
		}
		if (result.landscape)
			for (size_t layer = 0; layer < result.landscape->diffuse.size(); ++layer)
				for (const auto* path : { &result.landscape->diffuse[layer], &result.landscape->normal[layer], &result.landscape->properties[layer], &result.landscape->height[layer] }) {
					for (const unsigned char byte : *path)
						add(byte);
					add(0);
				}
		add(uint8_t(result.kind));
		for (uint32_t shift = 0; shift < 32; shift += 8)
			add(uint8_t(result.features >> shift));
		// Match the baseline admission rule: alpha blended geometry with an explicit
		// model override or the configured default. Do not treat cutout hair as glass.
		if (geometry && property && !terrain && !(result.features & kAuthoredSnow) && property->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
			const auto& runtime = geometry->GetGeometryRuntimeData();
			auto* alphaProperty = runtime.alphaProperty && runtime.alphaProperty->GetRTTI() == globals::rtti::NiAlphaPropertyRTTI.get() ?
				static_cast<RE::NiAlphaProperty*>(runtime.alphaProperty.get()) : nullptr;
			const float propertyAlpha = static_cast<const RE::BSLightingShaderProperty*>(property)->alpha;
			const float alpha = std::isfinite(propertyAlpha) ? std::clamp(propertyAlpha, 0.f, 1.f) : 1.f;
			const auto& settings = globals::features::extendedTranslucency.settings;
			result.blendCode = BlendCode(alphaProperty);
			const bool decal = property->flags.any(Flag::kDecal, Flag::kDynamicDecal) ||
				(!actorMaterial && property->flags.any(Flag::kSoftEffect));
			const bool uniformFade = !decal && !result.blendCode &&
				((actorMaterial && (alpha < 0.999f || property->flags.any(Flag::kTempRefraction))) ||
					property->flags.any(Flag::kScreendoorAlphaFade));
			if (refractive && !result.blendCode && !uniformFade) {
				// A refraction pass without hardware blending displaces the
				// background. Albedo alpha can be a gloss or cutout mask.
				result.translucency = 6u;
				result.translucencyAlpha = 0u;
			} else if (uniformFade) {
				// Alpha-tested coverage is already resolved by any-hit. A uniform
				// actor fade must not reinterpret skin or armor masks as opacity.
				result.translucency = 6u;
				result.translucencyAlpha = uint32_t(std::clamp(std::isfinite(lighting.materialAlpha) ? alpha * lighting.materialAlpha : alpha, 0.f, 1.f) * 255.f + 0.5f);
			} else if (decal || alpha < 0.999f || result.blendCode) {
				uint32_t model = (!settings.SkinnedOnly || runtime.skinInstance) ? settings.AlphaMode : 0u;
				if (const auto* data = const_cast<RE::BSGeometry*>(geometry)->GetExtraData(ExtendedTranslucency::NiExtraDataName_AnisotropicAlphaMaterial))
					model = data->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get() ?
						uint32_t(static_cast<const RE::NiIntegerExtraData*>(data)->value) & 7u : 0u;
				const auto pack = [](float v) { return uint32_t(std::clamp(std::isfinite(v) ? v : 0.f, 0.f, 1.f) * 255.f + 0.5f); };
				if (alphaProperty && alphaProperty->GetAlphaBlending() &&
					alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne) {
					result.translucency = 5u;
					result.translucencyAlpha = pack(alpha * lighting.materialAlpha);
				} else if (model >= 1u && model <= 3u) {
					result.translucency = model | (pack(settings.AlphaReduction) << 8u) |
						(pack(settings.AlphaSoftness) << 16u) | (pack(settings.AlphaStrength) << 24u);
					result.translucencyAlpha = pack(alpha * lighting.materialAlpha);
				} else if (decal || (alphaProperty && alphaProperty->GetAlphaBlending())) {
					// Standard source-over coverage is separate from the optional anisotropic model.
					result.translucency = 4u;
					result.translucencyAlpha = pack(alpha * lighting.materialAlpha);
				}
			}
			if (result.translucency && (feature == Feature::kTreeAnim || !property->flags.any(Flag::kVertexAlpha, Flag::kVertexColors)))
				result.ignoreVertexOpacity = true;
		}
		add(uint8_t(result.ignoreVertexOpacity));
		for (uint32_t shift = 0; shift < 32; shift += 8)
			add(uint8_t(result.translucency >> shift));
		add(uint8_t(result.translucencyAlpha));
		add(uint8_t(result.blendCode));
		const auto hashFloat = [&](float value) {
			const auto bits = std::bit_cast<uint32_t>(value);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(bits >> shift));
		};
		if (const auto& fur = result.fur) {
			for (const unsigned char byte : fur->path) add(byte);
			for (const auto* values : { &fur->shape, &fur->color, &fur->fade })
				for (float value : *values) hashFloat(value);
		}
		for (float value : result.tint)
			hashFloat(value);
		for (float value : result.emissive) hashFloat(value);
		for (float value : result.specularTint) hashFloat(value);
		hashFloat(result.roughness);
		hashFloat(result.specular);
		for (const auto* values : { &result.pbr.scales, &result.pbr.subsurface, &result.pbr.coat, &result.pbr.fuzz, &result.pbr.extra, &result.pbr.glint })
			for (float value : *values) hashFloat(value);
		// Animated sweat and water levels are shading inputs, not a change of surface.
		if (!(result.features & kSkinProfile))
			for (float value : result.pbr.thin) hashFloat(value);
		if (result.landscape)
			for (const auto& layer : result.landscape->pbr) {
				for (float value : layer.scales) hashFloat(value);
				for (float value : layer.glint) hashFloat(value);
			}
		if (material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault) {
			const auto featureValue = uint32_t(feature);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(featureValue >> shift));
		}
		result.uvTransform = { lighting.texCoordScale[0].x, lighting.texCoordScale[0].y,
			lighting.texCoordOffset[0].x, lighting.texCoordOffset[0].y };
		for (float value : result.uvTransform)
			if (!std::isfinite(value))
				result.diffusePath.clear();
		result.clampMode = uint32_t(lighting.textureClampMode) & 3u;
		add(uint8_t(result.clampMode));
		for (const auto value : result.uvTransform) {
			const auto bits = std::bit_cast<uint32_t>(value);
			for (uint32_t shift = 0; shift < 32; shift += 8)
				add(uint8_t(bits >> shift));
		}
		// The overlay is current-frame emission. Preserve the underlying receiver's
		// stable lighting identity across animated UV and color changes.
		if (actorMaterial && property && result.kind != Kind::Landscape)
			result.membrane = CaptureActorMembrane(*property);
		if (terrain || !result.diffusePath.empty() || !result.normalPath.empty())
			result.identity = hash ? hash : 1;
		return result;
	}
}
