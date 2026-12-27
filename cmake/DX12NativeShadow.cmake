if(NOT DEFINED NATIVE_SHADER_SOURCE_ROOT)
    set(NATIVE_SHADER_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
find_program(
    NATIVE_SHADOW_DXC
    NAMES dxc.exe dxc
    HINTS
        "$ENV{WindowsSdkVerBinPath}/x64"
        "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
)
if(NATIVE_SHADOW_DXC)
    set(_shadow_dir "${CMAKE_CURRENT_BINARY_DIR}/DX12NativeScene")
    set(_shadow_contracts
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeLightCone.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeRayVisibility.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeGeometryMasks.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowRT.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeShadowVisibilityABI.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeClusterLayout.hlsli"
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12/Shaders/DX12NativeScene/NativePrimaryRay.hlsli"
    )
    include("${CMAKE_CURRENT_LIST_DIR}/NativeDXILManifest.cmake")
    set(_native_source_dir
        "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12/Shaders/DX12NativeScene"
    )
    set(_native_common_dir
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common"
    )
    set(_shadow_outputs)
    foreach(_name IN LISTS NATIVE_DXIL_OUTPUT_NAMES)
        set(_source_name "${_name}")
        set(_contracts)
        set(_profile cs_6_5)
        set(_entry -E main)
        set(_defines)
        if(_name STREQUAL "ShadowRTRawSlices")
            set(_source_name "ShadowRT")
            set(_contracts ${_shadow_contracts})
        elseif(_name STREQUAL "ShadowRTSoftSlices")
            set(_contracts
                ${_shadow_contracts}
                "${_native_source_dir}/ShadowRT.hlsl6"
            )
        elseif(_name MATCHES "^(RaytracedIllumination|IlluminationPipeline)$")
            set(_contracts
                "${_native_common_dir}/NativeWaterWaves.hlsli"
                "${_native_common_dir}/RaytracedIllumination.hlsli"
                "${_native_common_dir}/IlluminationHit.hlsli"
                "${_native_common_dir}/IlluminationMaterialFlags.hlsli"
                "${_native_common_dir}/NativeClusterLayout.hlsli"
                "${_native_source_dir}/IlluminationShading.hlsli"
                "${_native_source_dir}/NativeIce.hlsli"
                "${_native_source_dir}/NativeSnowMaterial.hlsli"
                "${_native_source_dir}/NativeLightFalloff.hlsli"
                "${_native_common_dir}/NativeRayVisibility.hlsli"
                "${_native_common_dir}/NativeGeometryMasks.hlsli"
                "${_native_common_dir}/Random.hlsli"
                "${_native_common_dir}/Math.hlsli"
            )
            if(_name STREQUAL "IlluminationPipeline")
                set(_profile lib_6_5)
                set(_entry)
                list(APPEND _contracts
                    "${_native_source_dir}/RaytracedIllumination.hlsl6"
                    "${_native_source_dir}/IlluminationTraceRay.hlsli"
                )
            endif()
        elseif(_name MATCHES "^(IlluminationRegeneration|IlluminationDenoise)$")
            set(_contracts
                "${_native_common_dir}/NativeWaterWaves.hlsli"
                "${_native_common_dir}/NativeRayRegeneration.hlsli"
                "${_native_common_dir}/Math.hlsli"
                "${_native_common_dir}/Random.hlsli"
                "${_native_common_dir}/IlluminationHit.hlsli"
                "${_native_common_dir}/RaytracedIllumination.hlsli"
            )
        elseif(_name STREQUAL "CharacterSkinningNative")
            set(_source_name "CharacterSkinning")
            set(_defines -D NATIVE_POSED_ATTRIBUTES=1)
        elseif(_name STREQUAL "BuildStaticLightGuide")
            set(_contracts
                "${_native_common_dir}/NativeRayVisibility.hlsli"
                "${_native_common_dir}/NativeGeometryMasks.hlsli"
            )
        elseif(_name MATCHES "^(NativePrimaryVisibility|NativeStaticVisibility|NativeAmdCacheApply|ReconstructNativeLighting|PackNativeRayRegeneration|ClearNativeCaches|UpdateNativeWeather)$")
            set(_source_name "NativePrimaryVisibility")
            if(_name MATCHES "^(NativePrimaryVisibility|NativeStaticVisibility|NativeAmdCacheApply)$")
                set(_profile lib_6_5)
                set(_entry)
                if(_name STREQUAL "NativeStaticVisibility")
                    set(_defines -D NATIVE_STATIC_ONLY=1)
                elseif(_name STREQUAL "NativeAmdCacheApply")
                    set(_defines -D NATIVE_AMD_APPLY=1)
                endif()
            else()
                set(_entry -E ${_name})
                set(_defines -D NATIVE_LIGHTING_COMPUTE=1)
            endif()
            set(_contracts
                "${_native_source_dir}/NativePrimaryRay.hlsli"
                "${_native_common_dir}/NativeRayRegeneration.hlsli"
                "${_native_source_dir}/NativeFrameInputs.hlsli"
                "${_native_source_dir}/NativeWeatherField.hlsli"
                "${_native_common_dir}/WetnessEffectsSettings.hlsli"
                "${_native_source_dir}/NativeCompositionShared.hlsli"
                "${_native_source_dir}/NativeMaterialEvaluation.hlsli"
                "${_native_source_dir}/NativeFootprints.hlsli"
                "${_native_source_dir}/NativeLighting.hlsli"
                "${_native_source_dir}/NativeLightFalloff.hlsli"
                "${_native_source_dir}/NativeSpatialRadianceCache.hlsli"
                "${_native_source_dir}/NativeProceduralMaterials.hlsli"
                "${_native_source_dir}/NativeWetSurfaces.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders/WetnessEffects/WetnessEffects.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders/WetnessEffects/CharacterRainSpots.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders/WetnessEffects/CharacterRainLighting.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders/WetnessEffects/PuddleFill.hlsli"
                "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders/WetnessEffects/optimized-ggx.hlsli"
                "${_native_common_dir}/Game.hlsli"
                "${_native_source_dir}/NativeSnowMaterial.hlsli"
                "${_native_common_dir}/NativeWaterWaves.hlsli"
                "${_native_source_dir}/NativeSkin.hlsli"
                "${_native_common_dir}/SkinWetness.hlsli"
                "${_native_common_dir}/Random.hlsli"
                "${_native_common_dir}/Math.hlsli"
                "${_native_common_dir}/BRDF.hlsli"
                "${_native_common_dir}/Glints/Glints2023.hlsli"
                "${_native_common_dir}/Glints/GlintNoise.hlsli"
                "${_native_common_dir}/PBRMath.hlsli"
                "${_native_common_dir}/Shading.hlsli"
                "${_native_source_dir}/NativeRadianceReconstruction.hlsli"
                "${_native_common_dir}/NativeGeometryMasks.hlsli"
                "${_native_common_dir}/NativePrimaryVisibilityABI.hlsli"
                "${_native_common_dir}/NativeGeometryABI.hlsli"
                "${_native_common_dir}/NativeMeshParallaxMarch.hlsli"
                "${_native_common_dir}/NativeParallaxStability.hlsli"
            )
        elseif(_name MATCHES "^(DiffuseNativeSkinHorizontal|CompositeNativeLighting|CompositeBaselineEffects|MeterNativeExposure|ApplyNativeExposure)$")
            set(_source_name "NativeComposite")
            set(_entry -E ${_name})
            set(_contracts
                "${_native_source_dir}/NativeFrameInputs.hlsli"
                "${_native_common_dir}/WetnessEffectsSettings.hlsli"
                "${_native_source_dir}/NativeCompositionShared.hlsli"
                "${_native_source_dir}/NativeCompositeExposure.hlsli"
                "${_native_source_dir}/NativeSkinDiffusion.hlsli"
                "${_native_common_dir}/Random.hlsli"
                "${_native_common_dir}/Game.hlsli"
                "${_native_common_dir}/Math.hlsli"
                "${_native_common_dir}/NativePrimaryVisibilityABI.hlsli"
                "${_native_common_dir}/NativeGeometryABI.hlsli"
            )
        elseif(_name STREQUAL "NativeUIVS")
            set(_source_name "NativeUI")
            set(_profile vs_6_0)
            set(_entry -E VSMain)
        elseif(_name STREQUAL "NativeUIPS")
            set(_source_name "NativeUI")
            set(_profile ps_6_0)
            set(_entry -E PSMain)
        elseif(_name STREQUAL "NativeMenuPS")
            set(_source_name "NativeUI")
            set(_profile ps_6_0)
            set(_entry -E MenuPS)
        elseif(_name STREQUAL "NativeHDRPS")
            set(_source_name "NativeUI")
            set(_profile ps_6_0)
            set(_entry -E HDRPS)
        elseif(_name STREQUAL "NativeFrameGenerationUI")
            set(_source_name "NativeUI")
            set(_entry -E FrameGenerationUI)
            set(_defines -D NATIVE_FG_UI=1)
        elseif(_name STREQUAL "NativeScenePS")
            set(_source_name "NativeUI")
            set(_profile ps_6_0)
            set(_entry -E ScenePS)
        elseif(_name STREQUAL "BuildLightClusters")
            set(_contracts "${_native_common_dir}/NativeClusterLayout.hlsli")
        endif()
        set(_source "${_native_source_dir}/${_source_name}.hlsl6")
        set(_dxil "${_shadow_dir}/${_name}.dxil")
        add_custom_command(
            OUTPUT "${_dxil}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_shadow_dir}"
            COMMAND
                "${NATIVE_SHADOW_DXC}" -T ${_profile} ${_entry} -HV 2021 -O3
                ${NATIVE_SHADER_VALIDATION_FLAGS} ${_defines} -I
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -I "${NATIVE_SHADER_SOURCE_ROOT}/features/DX12/Shaders"
                -I "${NATIVE_SHADER_SOURCE_ROOT}/features/Wetness Effects/Shaders" -Fo "${_dxil}"
                "${_source}"
            DEPENDS "${_source}" ${_contracts}
            VERBATIM
        )
        list(APPEND _shadow_outputs "${_dxil}")
    endforeach()
    string(JOIN "\n" _native_manifest ${NATIVE_DXIL_RELATIVE_PATHS})
    file(
        GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/native-dxil-manifest.txt"
        CONTENT "${_native_manifest}\n"
    )
    add_custom_target(DX12NativeShadowDXIL DEPENDS ${_shadow_outputs})
    add_dependencies(${PROJECT_NAME} DX12NativeShadowDXIL)
    if(DEFINED AIO_DIR)
        set(_shadow_aio_outputs)
        foreach(_dxil IN LISTS _shadow_outputs)
            get_filename_component(_name "${_dxil}" NAME)
            set(_aio_dxil "${AIO_DIR}/Shaders/DX12NativeScene/${_name}")
            add_custom_command(
                OUTPUT "${_aio_dxil}"
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${AIO_DIR}/Shaders/DX12NativeScene"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different "${_dxil}"
                    "${_aio_dxil}"
                DEPENDS "${_dxil}"
                VERBATIM
            )
            list(APPEND _shadow_aio_outputs "${_aio_dxil}")
        endforeach()
        add_custom_target(DX12NativeShadowAIO DEPENDS ${_shadow_aio_outputs})
        add_dependencies(DX12NativeShadowAIO DX12NativeShadowDXIL)
        if(TARGET prepare_shaders)
            add_dependencies(DX12NativeShadowAIO prepare_shaders)
        endif()
        if(TARGET PREPARE_AIO)
            add_dependencies(DX12NativeShadowAIO PREPARE_AIO)
        endif()
    endif()
    install(
        FILES ${_shadow_outputs}
        DESTINATION "Shaders/DX12NativeScene"
        COMPONENT Shaders
    )
else()
    message(
        WARNING
        "DXC not found; Native Scene raw shadowmask bytecode unavailable"
    )
endif()
