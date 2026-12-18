cbuffer PrimaryInputs : register(b0)
{
    row_major float4x4 InverseProjection;
    row_major float4x4 InverseView;
    float4 PositionAdjust;
    uint2 Size;
    uint ProjectionMode;
    uint DiagnosticMode;
    row_major float4x4 ViewProjection;
    uint SceneDomains;
    uint SurfaceCount;
    uint DiffuseCount;
    uint GeometryBufferCount;
    uint DynamicPartCount;
    uint3 Padding;
    row_major float4x4 UnjitteredViewProjection;
    row_major float4x4 PreviousViewProjection;
    float4 PreviousPositionAdjust;
    uint GuideFlags;
    uint3 GuidePadding;
    float4 SunDirection, SunColor, Ambient, AmbientX, AmbientY, AmbientZ, SkySunColor;
    float4 SkyUpper, SkyLower, SkyHorizon, FogNearColor, FogFarColor, FogParameters, SurfaceEnvironment;
    float4 WinterAngles, WinterClimate, WinterMap, WinterMainTint, WinterAltTint, WinterOptions;
    uint4 WinterMainIndices, WinterAltIndices;
    float4 AmdCacheOrigin;
    float4 RayTuning, CacheTuning;
    float4 ExposureSettings, ExposureTemporal;
    float4 TransportTuning, SpatialTuning, AmdTuning;
};
