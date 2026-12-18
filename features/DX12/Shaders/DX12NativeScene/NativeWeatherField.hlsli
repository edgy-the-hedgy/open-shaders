// The material shaders only need Unproject(SH, +Z). Accumulate that linear
// projection directly so a probe, sample count and roof bit fit in one word.
RWByteAddressBuffer NativeWeatherField : register(u37);

int3 WeatherDims()
{
    const int n = int(WeatherShape.x);
    return int3(n, n, n / 2);
}

float3 WeatherOrigin()
{
    return float3(WeatherCenter.xyz) * WeatherDirection.w;
}

uint WeatherProbeAddress(int3 cell)
{
    const int3 dims = WeatherDims();
    // Absolute cell identity survives camera movement, including negative cells
    // and the non-power-of-two medium quality grid.
    const uint3 base = (WeatherShape.yyy >> uint3(0, 8, 16)) & 255u;
    const int3 index = cell + int3(base);
    const uint3 q = uint3(index - int3(index >= dims) * dims);
    const uint n = WeatherShape.x;
    return 4u * (8u * n * n + q.x + n * (q.y + n * q.z));
}

float3 WeatherRight(float3 dir)
{
    return dot(dir.xy, dir.xy) > 1e-10f ? normalize(float3(dir.y, -dir.x, 0)) : float3(1, 0, 0);
}

float WeatherHeight(int2 pixel, bool zenith)
{
    const int side = int(WeatherShape.x * 2u);
    pixel = clamp(pixel, 0, side - 1);
    return asfloat(NativeWeatherField.Load(4u * uint(pixel.x + side * (pixel.y + (zenith ? side : 0)))));
}

bool WeatherZenithGap(float3 relative, out float gap)
{
    // Zenith is a separate, higher-resolution near-field capture. A missing
    // texel outside its extent conveys no information about overhead cover.
    const float3 offset = (WeatherOrigin() - WeatherOverhead.xyz) + relative;
    gap = 0.0f;
    if (any(abs(offset.xy) >= 0.5f * WeatherOverhead.w) || abs(offset.z) >= WeatherOverhead.w)
        return false;
    const float2 texel = (offset.xy / WeatherOverhead.w + 0.5f) * float(2u * WeatherShape.x);
    gap = WeatherHeight(int2(floor(texel)), true) - offset.z;
    return true;
}

#ifdef NATIVE_LIGHTING_COMPUTE
float WeatherSkySample(float3 relative)
{
    const float3 dir = WeatherDirection.xyz;
    const float3 u = WeatherRight(dir);
    const float3 v = cross(dir, u);
    const float z = dot(relative, dir);
    const float2 texel = float2(dot(relative, u), dot(relative, v)) * (2.0f / (1.5f * WeatherDirection.w)) +
        float(WeatherShape.x) - 0.5f;
    const int2 q = int2(floor(texel));
    const float2 f = frac(texel);
    const float4 heights = float4(WeatherHeight(q, false), WeatherHeight(q + int2(1, 0), false),
        WeatherHeight(q + int2(0, 1), false), WeatherHeight(q + 1, false));
    const float4 openSky = step(heights, z.xxxx);
    return lerp(lerp(openSky.x, openSky.y, f.x), lerp(openSky.z, openSky.w, f.x), f.y);
}

[numthreads(8, 8, 1)]
void UpdateNativeWeather(uint3 tid : SV_DispatchThreadID)
{
    const uint n = WeatherShape.x;
    if (tid.x >= n || tid.y >= n * WeatherShape.w) return;
    const int3 dims = WeatherDims();
    const int3 cell = int3(tid.x, tid.y % n, (tid.y / n + WeatherShape.z) % (n / 2u));
    const float3 relative = (float3(cell) + 0.5f - float3(dims) * 0.5f) * WeatherDirection.w;
    const uint address = WeatherProbeAddress(cell);
    const int3 prior = cell + WeatherShift.xyz;
    uint old = 0u;
    if (WeatherShift.w == 0 && all(prior >= 0) && all(prior < dims))
        old = NativeWeatherField.Load(address);
    const uint age = ((old >> 16u) & 255u) + 1u;
    // 4 pi * dot(Y00,Y00) + 4 pi * dot(Y1(direction),Y1(up)).
    const float projected = WeatherSkySample(relative) * (1.0f + 3.0f * WeatherDirection.z);
    const float mean = lerp(f16tof32(old & 65535u), projected, rcp(float(age)));
    float gap;
    const bool known = WeatherZenithGap(relative, gap);
    const uint openRoof = known && gap <= 0.0f ? 1u : 0u;
    NativeWeatherField.Store(address, f32tof16(mean) | (min(age, 255u) << 16u) | (openRoof << 24u));
}
#elif !defined(NATIVE_AMD_APPLY)
[shader("raygeneration")]
void WeatherDepthRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    const uint side = WeatherShape.x * 2u;
    const bool zenith = pixel.y >= side;
    const float3 dir = zenith ? float3(0, 0, 1) : WeatherDirection.xyz;
    const float3 u = WeatherRight(dir);
    const float3 v = cross(dir, u);
    const float3 center = zenith ? WeatherOverhead.xyz : WeatherOrigin();
    const float width = zenith ? WeatherOverhead.w : WeatherDirection.w * float(WeatherShape.x);
    // The full diagonal of the N x N x N/2 volume is 1.5 times its width.
    const float2 uv = (float2(pixel.x, pixel.y % side) + 0.5f) / float(side) - 0.5f;
    RayDesc ray;
    ray.Origin = center + (u * uv.x + v * uv.y) * width * (zenith ? 1.0f : 1.5f) + dir * width;
    ray.Direction = -dir;
    ray.TMin = 0.0f;
    ray.TMax = 2.0f * width;
    PrimaryPayload hit = { kPrimaryMissSurface, 0u, 0u, -1.0f };
    TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE, kStaticWeatherOccluder, 0u, 0u, 0u, ray, hit);
    NativeWeatherField.Store(4u * (pixel.x + side * pixel.y), asuint(hit.distance < 0.0f ? -width : width - hit.distance));
}
#endif

float NativeWinterExposure(float3 p, float3 normal)
{
    if (!WeatherShape.x) return 1.0f;
    const int3 dims = WeatherDims();
    const float cellSize = WeatherDirection.w;
    const float3 relative = p - WeatherOrigin() + normal * (cellSize * 0.5f);
    const float3 coord = relative / cellSize + 0.5f * float3(dims);
    if (any(coord < 0) || any(coord > float3(dims))) return 1.0f;
    const int3 lower = int3(floor(coord - 0.5f));
    const float3 f = frac(coord - 0.5f);
    const float halfDiagonal = 0.35355339f * WeatherOverhead.w / float(WeatherShape.x);
    const float bias = min(0.5f * cellSize, halfDiagonal * length(normal.xy) / max(abs(normal.z), 1e-5f));
    float gap;
    const bool known = WeatherZenithGap(relative, gap);
    const bool roof = known && gap > bias && gap < (1.0f - f.z) * cellSize;
    float sum = 0, weights = 0;
    [unroll] for (int i = 0; i < 8; ++i) {
        const int3 corner = int3(i & 1, (i >> 1) & 1, i >> 2);
        const int3 cell = lower + corner;
        if (any(cell < 0) || any(cell >= dims)) continue;
        const uint probe = NativeWeatherField.Load(WeatherProbeAddress(cell));
        const float3 offset = float3(corner) - f;
        const float3 tri = 1.0f - abs(offset);
        const float tangent = saturate(dot(offset, normal) * rsqrt(max(dot(offset, offset), 1e-8f)));
        const bool leak = roof && corner.z == 1 && (probe & 0x01000000u) != 0u;
        const float weight = tri.x * tri.y * tri.z * (0.001f + (leak ? 0.0f : tangent));
        const float confidence = saturate(float((probe >> 16u) & 255u) / 15.0f);
        sum += weight * lerp(1.0f, f16tof32(probe & 65535u), confidence);
        weights += weight;
    }
    return saturate(sum / max(weights, 1e-8f));
}
