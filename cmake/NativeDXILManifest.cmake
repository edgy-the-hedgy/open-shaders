set(NATIVE_DXIL_OUTPUT_NAMES
    ShadowRTRawSlices
    ShadowRTSoftSlices
    CharacterSkinning
    CharacterSkinningNative
    BuildLightClusters
    BuildStaticLightGuide
    NativePrimaryVisibility
    CompositeNativeLighting
    CompositeNativeParticles
    MeterNativeExposure
    ApplyNativeExposure
    NativeUIVS
    NativeUIPS
    NativeScenePS
    NativeMenuPS
    NativeHDRPS
    NativeFrameGenerationUI
)
set(NATIVE_DXIL_RELATIVE_PATHS)
foreach(_native_name IN LISTS NATIVE_DXIL_OUTPUT_NAMES)
    list(
        APPEND NATIVE_DXIL_RELATIVE_PATHS
        "DX12NativeScene/${_native_name}.dxil"
    )
endforeach()
