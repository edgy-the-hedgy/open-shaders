#ifndef WETNESS_EFFECTS_SETTINGS_HLSLI
#define WETNESS_EFFECTS_SETTINGS_HLSLI

// Shared with WetnessEffects::PerFrame. The raster and DXR constant
// buffers own different bindings but consume the same weather snapshot.
namespace SharedData
{
	struct WetnessEffectsSettings
	{
		row_major float4x4 OcclusionViewProj;

		float Time;
		float Raining;
		float Wetness;
		float PuddleWetness;

		bool EnableWetnessEffects;
		float MaxRainWetness;
		float MaxPuddleWetness;
		float MaxShoreWetness;
		float GrassWetnessRoughness;

		uint ShoreRange;
		float PuddleRadius;
		float PuddleMaxAngle;
		float PuddleMinWetness;

		float MinRainWetness;
		float HairWetness;
		float WeatherTransitionSpeed;
		bool EnableRaindropFx;

		bool EnableSplashes;
		bool EnableRipples;
		uint EnableVanillaRipples;
		float RaindropFxRange;

		float RaindropGridSizeRcp;
		float RaindropIntervalRcp;
		float RaindropChance;
		float SplashesLifetime;

		float SplashesStrength;
		float SplashesMinRadius;
		float SplashesMaxRadius;
		float RippleStrength;

		float RippleRadius;
		float RippleBreadth;
		float RippleLifetimeRcp;

		uint EnableCharacterRainSpots;
		float CharacterSpotDensity;
		float CharacterSpotRadius;
		float CharacterSpotStrength;
		float CharacterSpotRoughness;
		float CharacterSpotNormalStrength;
		uint CharacterSpotDebug;
		float CharacterCoatIntensity;
		float CharacterWetSheen;
		float CharacterRainActivityMultiplier;
		float CharacterDryTime;
		uint EnableWeaponRainDrops;

		float WallRainDensity;

		float WallRainDropSize;
		float WallRainSpeed;
		float WallRainLayering;
		float WallRainNormalStrength;

		float WallRainWetness;
		float WallRainDarkening;
		bool EnableWallRain;
		float WallRainTrailLength;

		float CharacterImpactIntensity;
		float CharacterRetainedWetness;
		float2 CharacterStatePadding;
	};
}
#endif
