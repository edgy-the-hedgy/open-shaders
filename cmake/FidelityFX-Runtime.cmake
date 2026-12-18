set(FFX_RUNTIME_SDK_COMMIT "7539ae8b6568ad29ed78a753404351daf3b5cca7")
set(FFX_RUNTIME_BASE_URL
    "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${FFX_RUNTIME_SDK_COMMIT}/Kits/FidelityFX/signedbin"
)
set(FFX_RUNTIME_FEATURE_ROOT "${CMAKE_CURRENT_BINARY_DIR}/ffx-runtime")
set(FFX_RUNTIME_SHADER_ROOT "${FFX_RUNTIME_FEATURE_ROOT}/Shaders")
set(FFX_RUNTIME_RELATIVE_DIRECTORY "Shaders/Upscaling/FidelityFX")
set(FFX_RUNTIME_DIRECTORY
    "${FFX_RUNTIME_FEATURE_ROOT}/${FFX_RUNTIME_RELATIVE_DIRECTORY}"
)
file(MAKE_DIRECTORY "${FFX_RUNTIME_DIRECTORY}")

function(download_ffx_runtime _filename _sha256)
    set(_destination "${FFX_RUNTIME_DIRECTORY}/${_filename}")
    if(SKIP_RUNTIME_DOWNLOADS)
        # Registering the expected path makes a package install fail on the
        # absent DLL instead of shipping without it.
        set(FFX_RUNTIME_PAYLOAD_FILES
            ${FFX_RUNTIME_PAYLOAD_FILES}
            "${_destination}"
            PARENT_SCOPE
        )
        return()
    endif()
    set(_hash_args "")
    if(NOT "${_sha256}" STREQUAL "")
        list(APPEND _hash_args EXPECTED_HASH "SHA256=${_sha256}")
    endif()
    file(
        DOWNLOAD "${FFX_RUNTIME_BASE_URL}/${_filename}"
        "${_destination}"
        ${_hash_args}
        STATUS _download_status
        TLS_VERIFY ON
        TIMEOUT 120
        INACTIVITY_TIMEOUT 20
    )
    list(GET _download_status 0 _status_code)
    list(GET _download_status 1 _status_message)
    if(NOT _status_code EQUAL 0)
        file(REMOVE "${_destination}")
        message(
            FATAL_ERROR
            "Failed to download ${_filename}: ${_status_message}"
        )
    endif()
    if(ARGC GREATER 2)
        find_package(Git REQUIRED)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" hash-object --no-filters "${_destination}"
            RESULT_VARIABLE _git_status OUTPUT_VARIABLE _blob_hash OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(NOT _git_status EQUAL 0 OR NOT "${_blob_hash}" STREQUAL "${ARGV2}")
            file(REMOVE "${_destination}")
            message(FATAL_ERROR "FidelityFX Git blob verification failed for ${_filename}")
        endif()
    elseif("${_sha256}" STREQUAL "")
        message(FATAL_ERROR "FidelityFX runtime requires an integrity pin")
    endif()
    set(FFX_RUNTIME_PAYLOAD_FILES
        ${FFX_RUNTIME_PAYLOAD_FILES}
        "${_destination}"
        PARENT_SCOPE
    )
endfunction()

set(FFX_RUNTIME_PAYLOAD_FILES "")
download_ffx_runtime(
    amd_fidelityfx_framegeneration_dx12.dll
    E6843252F58B0341A0D80F6A20BC0D840643EE95BC48C22CAC08745344577BB6
)
download_ffx_runtime(
    amd_fidelityfx_loader_dx12.dll
    E2191D3C0828BE45EB8AFFD4E3EC0378F2293ADC345B772A7170EDCF3B021ECB
)
download_ffx_runtime(
    amd_fidelityfx_upscaler_dx12.dll
    AAD4FCCCCB29084A655F9A4F9F613BD22C8C03FB4A0F8840148CC6543B4CCACE
)

download_ffx_runtime(
    amd_fidelityfx_radiancecache_dx12.dll
    C87394EBF928E681CD66BEA3A3A90E9CE43D0B8682FC8A404BA4512B38D88F50
)

# The official pinned SDK tree identifies this signed provider by its Git blob hash.
download_ffx_runtime(amd_fidelityfx_denoiser_dx12.dll "" 44b7655a740017a087c745966d98a6a834e59f12)

split_runtime_payload(FFX_RUNTIME)

register_feature_payload(
    Upscaling
    FILES ${FFX_RUNTIME_PAYLOAD_FILES}
    DESTINATION "${FFX_RUNTIME_RELATIVE_DIRECTORY}"
)
