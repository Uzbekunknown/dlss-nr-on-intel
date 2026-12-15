# SPIR-V compute shaders compiled into work/*.spv.
# `tests/checks/build_check.py` verifies every shader named by runtime/layer/release is built here.

set(NR_SPV)
set(NR_GLSL_INCLUDES
  publish specialize residual_epilogue cosine_tree qkv_epilogue history_sample image_mask)
list(TRANSFORM NR_GLSL_INCLUDES PREPEND "${PROJECT_SOURCE_DIR}/src/engine/shaders/")
list(TRANSFORM NR_GLSL_INCLUDES APPEND ".glsl")

function(nr_shader_env env output source)
  set(out "${NR_WORK_DIR}/${output}")
  add_custom_command(OUTPUT "${out}"
    COMMAND "${NR_GLSLANG}" --target-env ${env}
      "-I${PROJECT_SOURCE_DIR}/src/engine/shaders" ${ARGN} -o "${out}" "${PROJECT_SOURCE_DIR}/${source}"
    DEPENDS "${PROJECT_SOURCE_DIR}/${source}" ${NR_GLSL_INCLUDES}
    VERBATIM)
  set(NR_SPV ${NR_SPV} "${out}" PARENT_SCOPE)
endfunction()

macro(nr_shader output source)
  nr_shader_env(vulkan1.3 ${output} ${source} ${ARGN})
endmacro()

# Core GEMM & transformer compute passes
nr_shader(gemm_resident.spv src/engine/shaders/gemm_resident.comp)
nr_shader(gemm_tiled.spv src/engine/shaders/gemm_resident.comp -DRM=2 -DRN=2)
nr_shader(gemm_staged.spv src/engine/shaders/gemm_staged.comp)
nr_shader(gemm_staged32.spv src/engine/shaders/gemm_staged.comp -DSTAGED_BM=32)
nr_shader(gemm_staged32_deep.spv src/engine/shaders/gemm_staged.comp -DSTAGED_BM=32 -DSTAGED_BK=64)
nr_shader(gemm_staged_wide.spv src/engine/shaders/gemm_staged.comp -DSTAGED_BM=128 -DSTAGED_BN=64 -DSTAGED_BK=64 -DSTAGED_WARPS=8 -DSTAGED_WARPS_N=2)
nr_shader(attention_rows.spv src/engine/shaders/attention.comp -DROW_LANES=256)
nr_shader(resident.spv src/engine/shaders/resident.comp)
nr_shader(attention.spv src/engine/shaders/attention.comp)
nr_shader(history.spv src/engine/shaders/history.comp)
nr_shader(gemm_coopmat.spv src/engine/shaders/gemm_coopmat.comp)
nr_shader(gemm_batched.spv src/engine/shaders/gemm_coopmat_batched.comp)
nr_shader(gemm_f16acc.spv src/engine/shaders/gemm_coopmat_f16acc.comp)
nr_shader(window_attention.spv src/engine/shaders/window_attention.comp)
nr_shader(window_block.spv src/engine/shaders/window_block.comp)
nr_shader(window_block_b16.spv src/engine/shaders/window_block.comp -DBITS16=1)
nr_shader(window_block64.spv src/engine/shaders/window_block_wide.comp -DHEADS=2u)
nr_shader(window_block64_b16.spv src/engine/shaders/window_block_wide.comp -DHEADS=2u -DBITS16=1)
nr_shader(window_block128.spv src/engine/shaders/window_block_wide.comp -DHEADS=4u)
nr_shader(window_block128_b16.spv src/engine/shaders/window_block_wide.comp -DHEADS=4u -DBITS16=1)
nr_shader(window_layout_probe.spv src/engine/shaders/window_layout_probe.comp)
nr_shader(global_attention.spv src/engine/shaders/global_attention.comp)
nr_shader(ffn_fused.spv src/engine/shaders/ffn_fused.comp)

# GPU image pre/post/stats/history passes (+ fp64-division variants for Mesa exactness)
nr_shader(image_preprocess.spv src/engine/shaders/image_preprocess.comp)
nr_shader(image_compose.spv src/engine/shaders/image_compose.comp)
nr_shader(image_stats.spv src/engine/shaders/image_stats.comp)
nr_shader(image_history.spv src/engine/shaders/image_history.comp)
nr_shader(image_preprocess_f64.spv src/engine/shaders/image_preprocess.comp -DNR_DIVIDE_F64)
nr_shader(image_compose_f64.spv src/engine/shaders/image_compose.comp -DNR_DIVIDE_F64)
nr_shader(image_history_f64.spv src/engine/shaders/image_history.comp -DNR_DIVIDE_F64)

# Device startup probe & GPU hardware report shaders
nr_shader(half_probe.spv src/engine/shaders/half_probe.comp)
nr_shader(coopmat_bench8.spv src/engine/shaders/coopmat_bench.comp -DBN=8)
nr_shader(coopmat_bench16.spv src/engine/shaders/coopmat_bench.comp -DBN=16)

# Layer GPU decoupled async compute pass (vulkan1.0 for Vulkan 1.0-1.4 game compatibility)
nr_shader_env(vulkan1.0 layer_async.spv src/engine/shaders/layer_async.comp)

if(WIN32)
  # MUST target vulkan1.0 so Vulkan 1.0-1.2 games stay valid (VUID-VkShaderModuleCreateInfo-pCode-08737).
  nr_shader_env(vulkan1.0 menu.spv src/engine/shaders/menu.comp)
  nr_shader_env(vulkan1.0 menu_rgb10a2.spv src/engine/shaders/menu.comp -DNR_MENU_TARGET_RGB10A2)
endif()

if(NR_BUILD_TESTS)
  nr_shader(attention_ab.spv src/engine/shaders/attention.comp -DSOFTMAX_AB)
endif()

add_custom_target(shaders ALL DEPENDS ${NR_SPV})
