#ifndef ILLUMINATION_WINTER_HLSLI
#define ILLUMINATION_WINTER_HLSLI

#include "Common/IlluminationMaterialFlags.hlsli"
#include "DX12NativeScene/NativeSnowMaterial.hlsli"

namespace IlluminationWinter
{
	float3 ReflectanceToWorking(float3 albedo)
	{
		return Color::LinearToPBRMaterial(Color::DiffuseToWorking(albedo, true));
	}

	void ApplyIce(inout MaterialProperties material, inout float3 normal, float3 position, float distanceToCamera, float coverage)
	{
		const float noiseFrequency = 0.018f;
		const float3 grainFrequency = float3(0.21f, 0.19f, 0.17f);
		const float2 grainRange = float2(1200.0f, 6000.0f);
		const float grainStrength = 0.035f;
		const float3 clearIce = float3(0.38f, 0.56f, 0.68f);
		const float3 frostedIce = float3(0.74f, 0.83f, 0.89f);
		const float2 roughness = float2(0.055f, 0.23f);
		const float tintStrength = 0.35f;
		const float iceF0 = 0.035f;
		const float noise = NativeMaterialNoise(position * noiseFrequency);
		const float3 phase = position * grainFrequency;
		const float3 gradient = float3(cos(phase.x + noise), cos(phase.y - noise), sin(phase.z));
		const float detail = 1.0f - smoothstep(grainRange.x, grainRange.y, distanceToCamera);
		normal = NativeProceduralNormal(normal, gradient, grainStrength * coverage * detail);
		material.BaseColor = lerp(material.BaseColor, ReflectanceToWorking(lerp(clearIce, frostedIce, noise)), coverage * tintStrength);
		material.Roughness = lerp(material.Roughness, lerp(roughness.x, roughness.y, noise), coverage);
		material.F0 = lerp(material.F0, iceF0, coverage);
	}

	void Apply(inout MaterialProperties material, inout float3 normal, float3 relativePosition, uint eyeIndex, float painted, float weather)
	{
		const float3 position = relativePosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		const float footprint = NativeProceduralFootprint(ddx(relativePosition), ddy(relativePosition));
		const float coverage = saturate(painted + (1.0f - painted) * weather);
		[branch] if ((Permutation::ExtraFeatureDescriptor & kIlluminationIce) && coverage < 1.0f)
			ApplyIce(material, normal, position, length(relativePosition), 1.0f - coverage);
		[branch] if (coverage > 0.0f)
		{
			NativeSnowSurface snow;
			if (NativeEvaluateSnowSurface(coverage, position, normal, footprint, true, snow)) {
				normal = normalize(lerp(normal, snow.normal, coverage));
				material.BaseColor = lerp(material.BaseColor, ReflectanceToWorking(snow.diffuseReflectance), painted * (1.0f - weather));
				material.Roughness = lerp(material.Roughness, snow.roughness, coverage);
				material.F0 = lerp(material.F0, snow.dielectricF0, coverage);
			}
		}
	}
}
#endif
