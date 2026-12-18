#include "Common/Glints/GlintNoise.hlsli"

RWTexture2D<float4> tex_noise : register(u0);

[numthreads(32, 32, 1)] void main(const uint2 tid : SV_DispatchThreadID) {
	uint2 size;
	tex_noise.GetDimensions(size.x, size.y);
	tex_noise[tid.xy] = GlintNoise::GeneratePackedNoise(tid.xy, size);
}
