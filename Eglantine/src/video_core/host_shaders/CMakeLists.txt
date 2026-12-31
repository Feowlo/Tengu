# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

set(FIDELITYFX_INCLUDE_DIR ${CMAKE_SOURCE_DIR}/externals/FidelityFX-FSR/ffx-fsr)

set(FIDELITYFX_FILES
    ${FIDELITYFX_INCLUDE_DIR}/ffx_a.h
    ${FIDELITYFX_INCLUDE_DIR}/ffx_fsr1.h
)

set(GLSL_INCLUDES
    fidelityfx_fsr.frag
    ${FIDELITYFX_FILES}
)

set(SHADER_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_vertex_repack.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder_texel.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/bc_encoder.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/bc7_encoder.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_color_float.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_color_srgb_to_linear.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/block_linear_unswizzle_2d.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_color_msaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_depth.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_depth_msaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/blit_depth_stencil_msaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/block_linear_unswizzle_3d.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/block_linear_unswizzle_3d_bcn.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_abgr8_to_d24s8.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_abgr8_to_x8d24.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_x8d24_to_abgr8.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_abgr8_to_d32f.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_d32f_to_abgr8.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_d24s8_to_abgr8.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_depth_to_float.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_float_to_depth.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_msaa_to_non_msaa.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_msaa_to_non_msaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_msaa_to_non_msaa_depth.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_msaa_to_non_msaa_depth_stencil.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_non_msaa_to_msaa.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_non_msaa_to_msaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_non_msaa_to_msaa_depth.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_non_msaa_to_msaa_depth_stencil.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/convert_s8d24_to_abgr8.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/full_screen_triangle.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/fxaa.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/fxaa.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_convert_s8d24.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_copy_bc4.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_fidelityfx_fsr.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_fidelityfx_fsr_easu.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_fidelityfx_fsr_rcas.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_lmem_warmup.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_present.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_present.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_present_scaleforce.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/opengl_smaa.glsl
    ${CMAKE_CURRENT_SOURCE_DIR}/pitch_unswizzle.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/present_area.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_bicubic.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_zero_tangent.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_bspline.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_mitchell.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_gaussian.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_lanczos.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_spline1.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/present_mmpx.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/queries_prefix_scan_sum.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/queries_prefix_scan_sum_nosubgroups.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/resolve_conditional_render.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_edge_detection.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_edge_detection.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_blending_weight_calculation.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_blending_weight_calculation.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_neighborhood_blending.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/smaa_neighborhood_blending.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/temporal_sharpen.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/temporal_upscale.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_blit_depth_stencil.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_color_clear.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_color_clear.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_depthstencil_clear.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_fidelityfx_fsr.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_fidelityfx_fsr_easu_fp16.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_fidelityfx_fsr_easu_fp32.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_fidelityfx_fsr_rcas_fp16.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_fidelityfx_fsr_rcas_fp32.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_hdr_convert.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_present.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_present.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_present_scaleforce_fp16.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_present_scaleforce_fp32.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_quad_indexed.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_turbo_mode.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_uint8.comp

    # Snapdragon Game Super Resolution
    ${CMAKE_CURRENT_SOURCE_DIR}/sgsr1_shader.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/sgsr1_shader_mobile.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/sgsr1_shader_mobile_edge_direction.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/frame_gen_luma_downsample.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/frame_gen_flow_search.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/frame_gen_interpolation.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/dlss_network_probe.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_camera_motion.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_actor_motion.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_actor_motion.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_color.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_output.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_4k_composite.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_4k_reference.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_effects.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_effects_base.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/ocarina_dlss_bias.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_nvn_direct_interp.comp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_nvn_direct_shading_rate.comp
)

if (HAIKUOS)
    # glslangValidator WILL crash, glslang will not
    set(GLSLANGVALIDATOR "glslang")
else()
    # Normal sane platform who doesn't have a CRASHING glslangValidator
    find_program(GLSLANGVALIDATOR "glslangValidator")
endif()

if ("${GLSLANGVALIDATOR}" STREQUAL "GLSLANGVALIDATOR-NOTFOUND")
    message(FATAL_ERROR "Required program `glslangValidator` not found.")
endif()

set(GLSL_FLAGS "-DUseUniformBlock=1")
set(SPIR_V_VERSION "spirv1.3")
set(QUIET_FLAG "--quiet")

set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(HOST_SHADERS_INCLUDE ${SHADER_INCLUDE} PARENT_SCOPE)

set(INPUT_FILE ${CMAKE_CURRENT_SOURCE_DIR}/source_shader.h.in)
set(HEADER_GENERATOR ${CMAKE_CURRENT_SOURCE_DIR}/StringShaderHeader.cmake)

# Check if `--quiet` is available on host's glslangValidator version
# glslangValidator prints to STDERR iff an unrecognized flag is passed to it
execute_process(
    COMMAND
        ${GLSLANGVALIDATOR} ${QUIET_FLAG}
    ERROR_VARIABLE
        GLSLANG_ERROR
    # STDOUT variable defined to silence unnecessary output during CMake configuration
    OUTPUT_VARIABLE
        GLSLANG_OUTPUT
)

if (NOT GLSLANG_ERROR STREQUAL "")
    message(WARNING "Refusing to use unavailable flag `${QUIET_FLAG}` on `${GLSLANGVALIDATOR}`")
    set(QUIET_FLAG "")
endif()

foreach(SOURCE_FILE IN ITEMS ${SHADER_FILES})
    get_filename_component(FILENAME ${SOURCE_FILE} NAME)
    string(REPLACE "." "_" SHADER_NAME ${FILENAME})
    # Skip generating source headers on Vulkan exclusive files
    if (NOT ${FILENAME} MATCHES "vulkan.*")
        set(SOURCE_HEADER_FILE ${SHADER_DIR}/${SHADER_NAME}.h)
        add_custom_command(
            OUTPUT
                ${SOURCE_HEADER_FILE}
            COMMAND
                ${CMAKE_COMMAND} -P ${HEADER_GENERATOR} ${SOURCE_FILE} ${SOURCE_HEADER_FILE} ${INPUT_FILE}
            MAIN_DEPENDENCY
                ${SOURCE_FILE}
            DEPENDS
                ${INPUT_FILE}
                # HEADER_GENERATOR should be included here but msbuild seems to assume it's always modified
        )
        set(SHADER_HEADERS ${SHADER_HEADERS} ${SOURCE_HEADER_FILE})
    endif()
    # Skip compiling to SPIR-V OpenGL exclusive files
    if (NOT ${FILENAME} MATCHES "opengl.*")
        set(SPIRV_DEPENDENCIES)
        if (FILENAME MATCHES "^smaa_")
            list(APPEND SPIRV_DEPENDENCIES ${CMAKE_CURRENT_SOURCE_DIR}/opengl_smaa.glsl)
        elseif (FILENAME STREQUAL "convert_abgr8_to_x8d24.frag" OR
            FILENAME STREQUAL "convert_x8d24_to_abgr8.frag")
            list(APPEND SPIRV_DEPENDENCIES ${CMAKE_CURRENT_SOURCE_DIR}/x8d24_conversion.glsl)
        elseif (FILENAME STREQUAL "bc7_encoder.comp")
            list(APPEND SPIRV_DEPENDENCIES ${CMAKE_CURRENT_SOURCE_DIR}/bc7_encode.glsl)
        endif()
        string(TOUPPER ${SHADER_NAME}_SPV SPIRV_VARIABLE_NAME)
        set(SPIRV_HEADER_FILE ${SHADER_DIR}/${SHADER_NAME}_spv.h)
        add_custom_command(
            OUTPUT
                ${SPIRV_HEADER_FILE}
            COMMAND
                ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} -I"${FIDELITYFX_INCLUDE_DIR}" ${GLSL_FLAGS} --variable-name ${SPIRV_VARIABLE_NAME} -o ${SPIRV_HEADER_FILE} ${SOURCE_FILE} --target-env ${SPIR_V_VERSION}
            MAIN_DEPENDENCY
                ${SOURCE_FILE}
            DEPENDS
                ${SPIRV_DEPENDENCIES}
        )
        set(SHADER_HEADERS ${SHADER_HEADERS} ${SPIRV_HEADER_FILE})
    endif()
endforeach()

# EglantinePS5: astc_decoder_texel.comp a second time with ASTC_TRANSCODE: ASTC blocks of 4x4 or 8x8 texels
# straight to BC7 blocks, a thread an ASTC block (vk_nvn_direct_astc.cpp, DM_VK_ASTC_TRANSCODE). A define, not a file that includes the decoder: a
# #version line cannot be included, and the decoder's own SPIR-V stays what it is.
set(ASTC_TRANSCODE_HEADER_FILE ${SHADER_DIR}/astc_bc7_transcode_comp_spv.h)
add_custom_command(
    OUTPUT
        ${ASTC_TRANSCODE_HEADER_FILE}
    COMMAND
        ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
    COMMAND
        ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} ${GLSL_FLAGS} -DASTC_TRANSCODE=1
        --variable-name ASTC_BC7_TRANSCODE_COMP_SPV -o ${ASTC_TRANSCODE_HEADER_FILE}
        ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder_texel.comp --target-env ${SPIR_V_VERSION}
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder_texel.comp
        ${CMAKE_CURRENT_SOURCE_DIR}/bc7_encode.glsl
)
set(SHADER_HEADERS ${SHADER_HEADERS} ${ASTC_TRANSCODE_HEADER_FILE})

# EglantinePS5: and a third time with ASTC_SHARED: the decoder with a block's weights and endpoints read once a block
# into the workgroup's shared memory (vk_nvn_direct_astc.cpp, EDEN_NX2_ASTC_DECODER=2). The same way.
set(ASTC_SHARED_HEADER_FILE ${SHADER_DIR}/astc_decoder_shared_comp_spv.h)
add_custom_command(
    OUTPUT
        ${ASTC_SHARED_HEADER_FILE}
    COMMAND
        ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
    COMMAND
        ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} ${GLSL_FLAGS} -DASTC_SHARED=1
        --variable-name ASTC_DECODER_SHARED_COMP_SPV -o ${ASTC_SHARED_HEADER_FILE}
        ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder_texel.comp --target-env ${SPIR_V_VERSION}
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/astc_decoder_texel.comp
)
set(SHADER_HEADERS ${SHADER_HEADERS} ${ASTC_SHARED_HEADER_FILE})

# EglantinePS5: the texel decoder (with and without ASTC_SHARED) and the two BC encoders once more with ASTC_BATCH: a
# dispatch over all the levels of a batch that take the same program, each level's values in a table
# (astc_batch.glsl; vk_nvn_direct_astc.cpp, DM_VK_ASTC_BATCH). The same way: the files' own SPIR-V stays what it was.
# The encoders a third time with ASTC_DIRECT too (DM_VK_ASTC_DIRECT_WRITE): the blocks straight into the images.
foreach(ASTC_BATCH_VARIANT IN ITEMS
        "astc_decoder_batch_comp_spv.h|ASTC_DECODER_BATCH_COMP_SPV|astc_decoder_texel.comp|-DASTC_BATCH=1"
        "astc_decoder_shared_batch_comp_spv.h|ASTC_DECODER_SHARED_BATCH_COMP_SPV|astc_decoder_texel.comp|-DASTC_SHARED=1 -DASTC_BATCH=1"
        "bc_encoder_batch_comp_spv.h|BC_ENCODER_BATCH_COMP_SPV|bc_encoder.comp|-DASTC_BATCH=1"
        "bc7_encoder_batch_comp_spv.h|BC7_ENCODER_BATCH_COMP_SPV|bc7_encoder.comp|-DASTC_BATCH=1"
        "bc_encoder_direct_comp_spv.h|BC_ENCODER_DIRECT_COMP_SPV|bc_encoder.comp|-DASTC_BATCH=1 -DASTC_DIRECT=1"
        "bc7_encoder_direct_comp_spv.h|BC7_ENCODER_DIRECT_COMP_SPV|bc7_encoder.comp|-DASTC_BATCH=1 -DASTC_DIRECT=1")
    string(REPLACE "|" ";" ASTC_BATCH_PARTS "${ASTC_BATCH_VARIANT}")
    list(GET ASTC_BATCH_PARTS 0 ASTC_BATCH_HEADER)
    list(GET ASTC_BATCH_PARTS 1 ASTC_BATCH_NAME)
    list(GET ASTC_BATCH_PARTS 2 ASTC_BATCH_SOURCE)
    list(GET ASTC_BATCH_PARTS 3 ASTC_BATCH_DEFINES)
    separate_arguments(ASTC_BATCH_DEFINES)
    add_custom_command(
        OUTPUT
            ${SHADER_DIR}/${ASTC_BATCH_HEADER}
        COMMAND
            ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND
            ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} ${GLSL_FLAGS} ${ASTC_BATCH_DEFINES}
            --variable-name ${ASTC_BATCH_NAME} -o ${SHADER_DIR}/${ASTC_BATCH_HEADER}
            ${CMAKE_CURRENT_SOURCE_DIR}/${ASTC_BATCH_SOURCE} --target-env ${SPIR_V_VERSION}
        DEPENDS
            ${CMAKE_CURRENT_SOURCE_DIR}/${ASTC_BATCH_SOURCE}
            ${CMAKE_CURRENT_SOURCE_DIR}/astc_batch.glsl
            ${CMAKE_CURRENT_SOURCE_DIR}/bc7_encode.glsl
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${SHADER_DIR}/${ASTC_BATCH_HEADER})
endforeach()

# Integer variants of the MSAA conversion shaders. They only differ from the float
# source in the sampler and output types, so they are generated from it via defines.
set(SHADER_TYPE_VARIANTS
    "convert_msaa_to_non_msaa.frag|sint|isampler2DMS|ivec4"
    "convert_msaa_to_non_msaa.frag|uint|usampler2DMS|uvec4"
    "convert_non_msaa_to_msaa.frag|sint|isampler2D|ivec4"
    "convert_non_msaa_to_msaa.frag|uint|usampler2D|uvec4"
)

foreach(VARIANT IN ITEMS ${SHADER_TYPE_VARIANTS})
    string(REPLACE "|" ";" VARIANT_PARTS ${VARIANT})
    list(GET VARIANT_PARTS 0 VARIANT_FILENAME)
    list(GET VARIANT_PARTS 1 VARIANT_SUFFIX)
    list(GET VARIANT_PARTS 2 VARIANT_SAMPLER)
    list(GET VARIANT_PARTS 3 VARIANT_TEXEL)

    set(VARIANT_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/${VARIANT_FILENAME})
    get_filename_component(VARIANT_STEM ${VARIANT_FILENAME} NAME_WE)
    get_filename_component(VARIANT_EXT ${VARIANT_FILENAME} EXT)
    string(REPLACE "." "" VARIANT_EXT ${VARIANT_EXT})
    set(VARIANT_NAME ${VARIANT_STEM}_${VARIANT_SUFFIX}_${VARIANT_EXT})

    string(TOUPPER ${VARIANT_NAME}_SPV VARIANT_VARIABLE_NAME)
    set(VARIANT_HEADER_FILE ${SHADER_DIR}/${VARIANT_NAME}_spv.h)
    add_custom_command(
        OUTPUT
            ${VARIANT_HEADER_FILE}
        COMMAND
            ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} -I"${FIDELITYFX_INCLUDE_DIR}" ${GLSL_FLAGS}
            -DSAMPLER_TYPE=${VARIANT_SAMPLER} -DTEXEL_TYPE=${VARIANT_TEXEL}
            --variable-name ${VARIANT_VARIABLE_NAME} -o ${VARIANT_HEADER_FILE} ${VARIANT_SOURCE}
            --target-env ${SPIR_V_VERSION}
        MAIN_DEPENDENCY
            ${VARIANT_SOURCE}
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${VARIANT_HEADER_FILE})
endforeach()

# AMD FidelityFX Super Resolution 3.1 upscaler (externals/FidelityFX-SDK, unmodified): the SDK's
# Vulkan pass files: HDR/reversed depth and an adventure game's LDR/standard depth profiles, plus sharpening
# and no-wave-operation SPD variants. Both use render-size motion and reference Lanczos.
# The GPU code is SDK v2.4.0's; the GLSL glue (passes, callbacks, ffx_core_glsl.h) is v1.1.4's.
set(FSR3_SDK_DIR ${CMAKE_SOURCE_DIR}/externals/FidelityFX-SDK)
set(FSR3_GLSL_DIR ${FSR3_SDK_DIR}/include/FidelityFX/gpu)
set(FSR3_GPU_DIR ${FSR3_SDK_DIR}/Kits/FidelityFX/upscalers/fsr3/include/gpu)
set(FSR3_CORE_DIR ${FSR3_SDK_DIR}/Kits/FidelityFX/api/internal/gpu)
set(FSR3_PASS_DIR ${FSR3_SDK_DIR}/shaders/fsr3upscaler)
file(GLOB FSR3_GPU_FILES ${FSR3_GLSL_DIR}/*.h ${FSR3_GLSL_DIR}/fsr3upscaler/*.h ${FSR3_CORE_DIR}/*.h
     ${FSR3_GPU_DIR}/fsr1/*.h ${FSR3_GPU_DIR}/spd/*.h ${FSR3_GPU_DIR}/fsr3upscaler/*.h)
set(FSR3_FLAGS
    -DFFX_GPU=1
    -DFFX_GLSL=1
    -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
    -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
    -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
    -DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0
    -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1
    -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0
)
set(FSR3_VARIANTS
    "prepare_inputs|prepare_inputs|none"
    "luma_pyramid|luma_pyramid|none"
    "luma_pyramid_nowave|luma_pyramid|-DFFX_SPD_NO_WAVE_OPERATIONS=1"
    "shading_change_pyramid|shading_change_pyramid|none"
    "shading_change_pyramid_nowave|shading_change_pyramid|-DFFX_SPD_NO_WAVE_OPERATIONS=1"
    "shading_change|shading_change|none"
    "prepare_reactivity|prepare_reactivity|none"
    "luma_instability|luma_instability|none"
    "accumulate|accumulate|none"
    "accumulate_sharpen|accumulate|-DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=1"
    "rcas|rcas|none"
)

foreach(FSR3_PROFILE IN ITEMS hdr ldr std)
foreach(VARIANT IN ITEMS ${FSR3_VARIANTS})
    string(REPLACE "|" ";" VARIANT_PARTS "${VARIANT}")
    list(GET VARIANT_PARTS 0 FSR3_NAME)
    list(GET VARIANT_PARTS 1 FSR3_PASS)
    list(GET VARIANT_PARTS 2 FSR3_DEFINE)
    if (FSR3_DEFINE STREQUAL "none")
        set(FSR3_DEFINE "")
    endif()
    if (NOT FSR3_DEFINE MATCHES "APPLY_SHARPENING")
        list(APPEND FSR3_DEFINE -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=0)
    endif()
    set(FSR3_SOURCE ${FSR3_PASS_DIR}/ffx_fsr3upscaler_${FSR3_PASS}_pass.glsl)
    if (FSR3_PROFILE STREQUAL "ldr")
        set(FSR3_PROFILE_FLAGS -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=0
                               -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0)
        string(APPEND FSR3_NAME "_ldr")
    elseif (FSR3_PROFILE STREQUAL "std")
        # HDR colour with standard (not reversed) depth: a racing game.
        set(FSR3_PROFILE_FLAGS -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=1
                               -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0)
        string(APPEND FSR3_NAME "_std")
    else()
        set(FSR3_PROFILE_FLAGS -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=1
                               -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=1)
    endif()
    string(TOUPPER fsr3_upscaler_${FSR3_NAME}_comp_spv FSR3_VARIABLE_NAME)
    set(FSR3_HEADER_FILE ${SHADER_DIR}/fsr3_upscaler_${FSR3_NAME}_comp_spv.h)
    add_custom_command(
        OUTPUT
            ${FSR3_HEADER_FILE}
        COMMAND
            ${GLSLANGVALIDATOR} -V ${QUIET_FLAG} -S comp -I"${FSR3_GLSL_DIR}"
            -I"${FSR3_GPU_DIR}" -I"${FSR3_GPU_DIR}/fsr3upscaler" -I"${FSR3_CORE_DIR}"
            ${FSR3_FLAGS} ${FSR3_PROFILE_FLAGS} ${FSR3_DEFINE}
            --variable-name ${FSR3_VARIABLE_NAME} -o ${FSR3_HEADER_FILE} ${FSR3_SOURCE}
            --target-env ${SPIR_V_VERSION}
        MAIN_DEPENDENCY
            ${FSR3_SOURCE}
        DEPENDS
            ${FSR3_GPU_FILES}
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${FSR3_HEADER_FILE})
endforeach()
endforeach()

foreach(FILEPATH IN ITEMS ${FIDELITYFX_FILES})
    get_filename_component(FILENAME ${FILEPATH} NAME)
    string(REPLACE "." "_" HEADER_NAME ${FILENAME})
    set(SOURCE_FILE ${FILEPATH})
    set(SOURCE_HEADER_FILE ${SHADER_DIR}/${HEADER_NAME}.h)
    add_custom_command(
        OUTPUT
            ${SOURCE_HEADER_FILE}
        COMMAND
            ${CMAKE_COMMAND} -P ${HEADER_GENERATOR} ${SOURCE_FILE} ${SOURCE_HEADER_FILE} ${INPUT_FILE}
        MAIN_DEPENDENCY
            ${SOURCE_FILE}
        DEPENDS
            ${INPUT_FILE}
            # HEADER_GENERATOR should be included here but msbuild seems to assume it's always modified
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${SOURCE_HEADER_FILE})
endforeach()

set(SHADER_SOURCES ${SHADER_FILES})
list(APPEND SHADER_SOURCES ${GLSL_INCLUDES})

add_custom_target(host_shaders
    DEPENDS
        ${SHADER_HEADERS}
    SOURCES
        ${SHADER_SOURCES}
)
