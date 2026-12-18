#pragma once

#include <array>
#include <string>
#include <vector>
#include <cstdint>
#include <memory>
#include "SamplingPolicy.h"
#include "RadianceCachePolicy.h"

namespace NativeLLF { struct Frame; }

namespace NativeRays
{
	struct WinterInputs
	{
		std::array<float, 4> angles{ 0.3f, 0.9f, 0.45f, 0.9f };
		std::array<float, 4> climate{ 0, 5000, 75000, 0.5f };
		std::array<float, 4> mapTransform{};
		std::array<float, 4> mainTint{ 1, 1, 1, 1 }, altTint{ 1, 1, 1, 1 };
		std::array<float, 4> options{ 0.02f, 0.02f, 0, 1 }; // F0 scales, seasonal enable, weather enable.
		std::array<float, 4> fade{ 60000, 150000, 6144, 9192 };
		std::array<float, 4> glint{ 1.2f, 33.f, 0.15f, 2.f };
		float objectFade = 0.f;
		std::array<std::string, 7> textures; // Main and alternate snow maps, then elevation.
		float summerHeight = 20000, winterHeight = -20000, snowSpeed = 1, meltSpeed = 1;
		unsigned summerMonth = 6, winterMonth = 0;
	};

	struct Particle
	{
		std::array<float, 4> positionRadius{}, color{};
		float angle = 0.f;
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
	};
	// Render-thread snapshots. No Ni pointers survive particle capture.
	struct ParticleStripPoint
	{
		std::array<float, 4> positionRadius{}, color{};
		float along = 0.f;
		std::array<float, 3> halfEdge{}; // Validated world-space cross-section, zero when unavailable.
	};
	struct ParticleStrip
	{
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		std::vector<ParticleStripPoint> points;
	};
	struct ParticleEmitter
	{
		std::string texture, palette;
		std::array<float, 4> uvTransform{ 1, 1, 0, 0 };
		float aspect = 1.f, softDepth = 0.f;
		uint32_t alphaTest = 0;
		uint32_t paletteFlags = 0, clampMode = 0;
		bool textureless = false, distortion = false;
		uint32_t blendCode = 0;
		std::vector<Particle> particles;
		std::vector<ParticleStrip> strips;
	};
	struct ParticleFrame
	{
		static constexpr uint32_t MaxParticles = 8192;
		uint32_t frame = UINT32_MAX, scope = 0, count = 0;
		std::vector<ParticleEmitter> emitters;
	};

	struct SkyDome
	{
		using Mesh = std::shared_ptr<const std::vector<uint32_t>>;
		Mesh mesh;
		std::array<std::array<float, 3>, 3> axes{};
		float scale = 1.f;
	};

	// Immutable assets and values from the render thread. No sky scene objects
	// are retained by the asynchronous DXR worker.
	struct WaterFlowGrid
	{
		static constexpr int32_t Side = 5;
		uint32_t world = 0;
		int32_t left = 0, bottom = 0;
		std::array<std::string, Side * Side> paths;
	};

	struct EnvironmentInputs
	{
		struct Cloud
		{
			std::array<float, 4> color{}, uv{};
			std::string texture, previous;
			float blend = 1.f;
			SkyDome projection;
		};
		std::vector<Cloud> clouds;
		SkyDome stars;
		std::array<std::string, 4> textures; // Sun, Masser, Secunda, stars
		std::array<uint32_t, 4> discModes{}; // NiAlpha factors and test packed by CaptureCelestialLayers
		std::array<std::array<float, 4>, 3> disc{}, tint{};
		std::array<float, 4> sky{}; // Star visibility, aerosol load, weather blend, cloud count
		std::array<std::array<float, 4>, 3> starBasis{}; // World-to-star axes and RGB tint
		std::array<float, 4> sunGlare{}, moonGlare{}, skyTuning{};
		std::array<float, 4> waterMultiplier{ 1, 1, 1, 0 };
		std::array<float, 4> submergedColor{}, submergedRange{};
		std::array<std::string, 3> waterNormals;
		std::array<std::array<float, 4>, 3> waterMotion{};
		std::shared_ptr<const WaterFlowGrid> flow;
		std::string flowNormal;
		float waterTime = 0.f;
	};

	// Copied with the light inventory. All positions, including water levels,
	// are absolute in the same game units as the TLAS.
	struct WeatherInputs
	{
		std::array<float, 4> waterGrid{};  // minimum cell xy, grid width, reserved
		std::array<float, 28> waterHeights{};
		std::array<float, 4> fade{}, glint{}, roof{}, melt{};
		std::array<std::array<float, 4>, 8> fires{};
		// WetnessEffects::PerFrame. Keep D3D11 headers out of the ray input contract.
		std::array<uint32_t, 76> wetness{};
	};
	static_assert(sizeof(WeatherInputs) == (20 + 19) * 16);

	struct WeatherFieldConfig
	{
		uint32_t side = 0, slices = 0, captureInterval = 1, updateInterval = 1;
		float width = 0, maxZenith = 0;
	};

	struct LightingInputs
	{
		std::shared_ptr<const NativeLLF::Frame> inventory;
		std::shared_ptr<const ParticleFrame> particles;
		std::array<float, 4> sunDirection{ 0, 0, 1, 0 };
		std::array<float, 4> sunColor{};
		std::array<float, 4> ambient{ 0.035f, 0.035f, 0.035f, 0 };
		// Rows of the engine directional ambient transform, captured on the render thread.
		std::array<float, 4> ambientX{}, ambientY{}, ambientZ{};
		std::array<float, 4> skySunColor{};
		std::array<float, 4> skyUpper{}, skyLower{}, skyHorizon{};
		std::array<float, 4> fogNearColor{}, fogFarColor{}, fogParameters{};
		WinterInputs winter;
		WeatherInputs weather;
		WeatherFieldConfig weatherField;
		EnvironmentInputs environment;
		RadianceCacheMode radianceCache = RadianceCacheMode::NativeSpatial;
		uint32_t cacheLogSize = 16, cacheReset = 0, amdCacheMode = 0;
		bool measureCache = false, cacheOverlay = false;
		bool UsesSpatialCache() const { return radianceCache == RadianceCacheMode::NativeSpatial; }
		std::array<float, 3> shadowPolicy{ 0.01f, 0.5f, 1.f };
		SamplingPolicy sampling;
		bool amdRayRegeneration = false;
		std::array<float, 12> transportTuning{};
		bool nativeReconstruction = true, eyeAdaptation = false;
		std::array<float, 6> exposureTuning{ 0.f, 0.125f, 8.f, 1.5f, 3.f, 0.05f };
		std::array<float, 4> rayTuning{ 8192.f, 0.025f, 0.05f, 8.f };
		std::array<float, 6> cacheTuning{ 16.f, 7.f, 8.f, 32.f, 16.f, 32768.f };
		std::array<float, 4> surfaceEnvironment{}; // Wave phase, weather snow, snow density, exterior.
	};
}
