float3 SafeNormal(float3 v, float3 fallback)
{
    const float len = dot(v, v);
    return all(isfinite(v)) && len > 1e-12f ? v * rsqrt(len) : fallback;
}

// One pixel on the camera image maps to two world-space derivatives.
// Keep this state local to ray generation, outside the traversal payload.
struct NativeRayDifferential
{
    float3 originX, originY, directionX, directionY;
    bool secondary;
};

struct NativeFootprint
{
    float3 dx, dy;
    float2 bx, by;
    float3 normalX, normalY;
    bool valid;
};

struct NativeUvTriangle
{
    float2 uv1, uv2;
    float3 e1, e2;
};

float2 NativeChartDelta(float4 chart, float2 delta)
{
    return chart.xy * delta.x + chart.zw * delta.y;
}

float2 NativeChartUV(float2 e1, float2 e2, float2 delta)
{
    return e1 * delta.x + e2 * delta.y;
}

void NativeUvFootprint(NativeUvTriangle tri, NativeFootprint f, out float2 dx, out float2 dy)
{
    dx = NativeChartUV(tri.uv1, tri.uv2, f.bx);
    dy = NativeChartUV(tri.uv1, tri.uv2, f.by);
}

NativeFootprint NativeHitFootprint(float3 position, float3 direction, float distance, float3 e1, float3 e2,
    NativeRayDifferential path)
{
    NativeFootprint f = (NativeFootprint)0;
    if (!path.secondary)
    {
        const float4 clip = mul(UnjitteredViewProjection, float4(position - PositionAdjust.xyz, 1));
        if (!all(isfinite(clip)) || clip.w <= 1e-6f) return f;
        const float2 ndc = clip.xy / clip.w;
        const float4 a = mul(UnjitteredViewProjection, float4(e1, 0));
        const float4 b = mul(UnjitteredViewProjection, float4(e2, 0));
        const float2 scale = float2(Size) * float2(0.5f, -0.5f) / clip.w;
        const float2 x = (a.xy - ndc * a.w) * scale;
        const float2 y = (b.xy - ndc * b.w) * scale;
        const float det = x.x * y.y - x.y * y.x;
        if (!isfinite(det) || abs(det) <= 1e-8f) return f;
        f.bx = float2(y.y, -x.y) / det;
        f.by = float2(-y.x, x.x) / det;
        f.dx = e1 * f.bx.x + e2 * f.bx.y;
        f.dy = e1 * f.by.x + e2 * f.by.y;
    }
    else
    {
        // Differentiate O + tD on the current hit plane. Layers along a
        // continuation all use t from the original ray, even after TMin moves.
        const float3 area = cross(e1, e2);
        const float a2 = dot(area, area);
        if (!isfinite(a2) || a2 <= 1e-16f) return f;
        const float3 n = area * rsqrt(a2);
        const float facing = dot(n, direction);
        if (abs(facing) < 1e-6f) return f;
        const float3 x = path.originX + distance * path.directionX;
        const float3 y = path.originY + distance * path.directionY;
        f.dx = x - direction * (dot(x, n) / facing);
        f.dy = y - direction * (dot(y, n) / facing);
        const float3 dual1 = cross(e2, area) / a2;
        const float3 dual2 = cross(area, e1) / a2;
        f.bx = float2(dot(f.dx, dual1), dot(f.dx, dual2));
        f.by = float2(dot(f.dy, dual1), dot(f.dy, dual2));
    }
    if (!all(isfinite(float4(f.bx, f.by))) || !all(isfinite(f.dx)) || !all(isfinite(f.dy)))
        return (NativeFootprint)0;
    f.valid = dot(f.dx, f.dx) + dot(f.dy, f.dy) > 0.0f;
    return f;
}

// Carry vertex curvature through a lobe while holding the sampled texel and
// random variates fixed. In particular a rough lobe must not differentiate noise.
float3 NativeNeighborNormal(NativeGeometrySurface s, uint4 a, uint4 b, uint4 c, float3 w, float2 delta,
    float3 original, float3 oriented)
{
    float3 n;
    if (!InterpolatedNormal(s, a, b, c, w + float3(-delta.x - delta.y, delta), n)) return 0;
    return (n - original) * (dot(original, oriented) < 0.0f ? -1.0f : 1.0f);
}

float3 NativeLobeDelta(float3 I, float3 dP, float invRange, float3 N, float3 dN,
    float3 outgoing, bool mirror, float eta, float3 randomDirection, float spread)
{
    const float3 neighbor = SafeNormal(I + dP * invRange, I);
    if (eta == 0.0f && !mirror) return neighbor - I;
    const float3 normal = SafeNormal(N + dN, N);
    const float3 ideal = mirror ? reflect(neighbor, normal) : refract(neighbor, normal, eta);
    if (dot(ideal, ideal) < 1e-8f) return 0;
    const float3 other = SafeNormal(randomDirection + cross(cross(N, dN), randomDirection), randomDirection);
    return SafeNormal(lerp(ideal, other, spread), outgoing) - outgoing;
}

float NativeCameraInvRange(float3 p)
{
    const float3 eye = mul(InverseView, float4(0, 0, 0, 1)).xyz;
    return abs(InverseProjection[3][2]) > 1e-8f ?
        rcp(max(length(p - PositionAdjust.xyz - eye), 1e-5f)) : 0.0f;
}

NativeRayDifferential NativeLobePath(NativeFootprint f, float3 p, float3 incident, float3 outgoing,
    float3 n, bool mirror, float eta, float3 randomDirection, float spread)
{
    NativeRayDifferential path = (NativeRayDifferential)0;
    path.secondary = true;
    if (!f.valid) return path;
    path.originX = f.dx;
    path.originY = f.dy;
    const float invRange = NativeCameraInvRange(p);
    path.directionX = NativeLobeDelta(incident, f.dx, invRange, n, f.normalX, outgoing, mirror, eta, randomDirection, spread);
    path.directionY = NativeLobeDelta(incident, f.dy, invRange, n, f.normalY, outgoing, mirror, eta, randomDirection, spread);
    return path;
}

NativeRayDifferential NativeDiffusePath(NativeFootprint f, float3 n, float3 bounce)
{
    NativeRayDifferential path = (NativeRayDifferential)0;
    path.secondary = true;
    path.originX = f.dx;
    path.originY = f.dy;
    path.directionX = cross(cross(n, f.normalX), bounce);
    path.directionY = cross(cross(n, f.normalY), bounce);
    return path;
}
