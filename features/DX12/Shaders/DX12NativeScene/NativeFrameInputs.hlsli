#include "Common/WetnessEffectsSettings.hlsli"

struct NativeCloudLayer
{
    float4 color, uv; // xy shared scroll, z NiAlpha state, w two DDS alpha modes
    uint4 textures;
};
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
    NativeCloudLayer CloudLayers[32];
    uint4 CelestialMaps;
    uint4 DiscModes; // NiAlpha factors, alpha reference and comparison, DDS alpha mode
    float4 DiscDirections[3], DiscColors[3];
    float4 StarBasis[3];
    float4 SunGlare, MoonGlare, SkyTuning;
    float4 SkyLayers, WaterMultiplier, SubmergedColor, SubmergedRange;
    uint4 WaterNormalMaps;
    float4 WaterMotion[3];
    float4 FlowGrid; // minimum cell xy, grid width (zero disables), simulation seconds
    uint4 FlowCells[7];
    float4 FresnelBase; // enabled, minimum F0, base multiplier, specular roughness blend
    float4 FresnelEnvironment; // roughness, cubemap and complex multipliers, eye response
    uint4 MaterialOptions; // complex, mesh relief, legacy terrain relief, height blend/shadows/warp fix
    float4 MaterialLighting; // PBR microshadow strength, tree scatter, ambient boost, ambient flip
    // SubsurfaceScattering::BlurCB. Native uses the inverse projection for FOV.
    float4 SkinKernel[42];
    float4 SkinBaseProfile, SkinHumanProfile;
    float SkinUnusedFov;
    uint SkinSamples, SkinScatterMode, SkinDiffusionMode;
    float4 SkinBasePath, SkinHumanPath;
    uint4 SkinUnusedRect;
    float4 WeatherWaterGrid, WeatherWaterHeights[7];
    float4 WinterFade, WinterGlint, WinterRoof, WinterMelt;
    float4 WinterFires[8];
    SharedData::WetnessEffectsSettings NativeWetness;
    int4 WeatherCenter, WeatherShift;
    uint4 WeatherShape;
    float4 WeatherDirection, WeatherOverhead;
};
