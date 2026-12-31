# The recompiled game. Adapted from ps3recomp's templates/project (MIT).
#
# Input: the decrypted 02.51 EBOOT (`hdfury-setup eboot` writes data/elf/EBOOT.elf; README).
# It is lifted at configure time into the build tree; nothing generated is
# ever written to the source tree.

set(GAME_ELF "${CMAKE_SOURCE_DIR}/data/elf/EBOOT.elf" CACHE FILEPATH
    "Decrypted game executable to recompile")
# Shared by every preset: the lift does not depend on the target platform.
set(GAME_LIFT_DIR "${CMAKE_BINARY_DIR}/../lifted" CACHE PATH
    "Where the PPU lift is generated and cached")
get_filename_component(GAME_LIFT_DIR "${GAME_LIFT_DIR}" ABSOLUTE)

if(NOT EXISTS "${GAME_ELF}")
    message(STATUS "Game:            skipped (no ${GAME_ELF}; run hdfury-setup eboot; README, \"Getting started\")")
    return()
endif()

include("${CMAKE_SOURCE_DIR}/cmake/LiftGame.cmake")
hdfury_lift_ppu("${GAME_ELF}" "${GAME_LIFT_DIR}")
list(LENGTH PPU_RECOMP_SOURCES _n)
message(STATUS "Game:            ${_n} lifted PPU source(s) from ${PPU_RECOMP_DIR}")

# ---------------------------------------------------------------------------
# HLE NID -> handler table (every module the runtime implements)
# ---------------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(HLE_NID_TABLE "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
file(GLOB_RECURSE HLE_NID_SOURCES CONFIGURE_DEPENDS "${PS3RECOMP_DIR}/libs/*.c")
set(HLE_NID_SOURCE_LIST "${CMAKE_CURRENT_BINARY_DIR}/hle_nid_sources.txt")
file(GENERATE OUTPUT "${HLE_NID_SOURCE_LIST}" CONTENT "${HLE_NID_SOURCES}\n")
add_custom_command(
    OUTPUT "${HLE_NID_TABLE}"
    COMMAND "${Python3_EXECUTABLE}" "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
            --out "${HLE_NID_TABLE}" --all
    DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
            "${PS3RECOMP_DIR}/tools/nid_database.py"
            ${HLE_NID_SOURCES} "${HLE_NID_SOURCE_LIST}"
    COMMENT "Generating the HLE NID -> handler table")

# ---------------------------------------------------------------------------
# SPU programs embedded in the EBOOT, lifted at configure time
# ---------------------------------------------------------------------------
include("${PS3RECOMP_DIR}/cmake/PS3RecompSPU.cmake")
# The largest program (95 KB, the MultiStream-style audio mixer) keeps strings
# and float tables inside .text; those words decode to no instruction. Accept
# them as data: they trap and log if ever executed. Partial registration stays
# OFF on purpose -- an unregistered async SPU task is dropped at run time and
# whatever waits on it stalls, so a program that fails to lift must fail here.
set(PS3RECOMP_SPU_ALLOW_DATA_WORDS ON)

# Raw SPU blobs embedded in the EBOOT (not ELFs, so the image scan misses
# them), as vaddr:size:ls_base. Each is wrapped as an SPU ELF and lifted with
# the rest; the runtime matches it by the fingerprint of its raw bytes.
#   - the Wws_Job SPURS policy module, passed to cellSpursAddWorkload as
#     pm=0x006F7380 size=11648 for every Wws_Job workload; PMs load at LS 0xA00
set(HDFURY_SPU_BLOBS "0x6F7380:11648:0xA00" CACHE STRING
    "Raw SPU blobs in the EBOOT to lift, as vaddr:size:ls_base;...")
set(_spu_inputs "${GAME_ELF}")
# MultiStream DSP plugins (mstream_dsp_*.pic) the race's effect chain runs:
# the mixer copies each to the heap and DMAs its code into one slot at LS
# 0x37000, so they were interpreted. Lifted at that base and registered as
# signature overlays (audio_inventory.cpp), they run natively.
#   the three windows loaded in a race, 12288 bytes each as the mixer DMAs
#   them. A window spans several packed plugin files, so the ELF headers inside
#   it are scrubbed (":scrub") or the lift's scanner takes them for images.
# Off for now: lifted this way the mixer hangs the intro (see docs/PLAN.md).
#   "0x6B4F80:12288:0x37000:scrub;0x6B9180:12288:0x37000:scrub;0x6BBC80:12288:0x37000:scrub"
set(HDFURY_MS_DSP_BLOBS "")
set(HDFURY_SPU_ALL_BLOBS ${HDFURY_SPU_BLOBS} ${HDFURY_MS_DSP_BLOBS})

# The Wws_Job policy module resumes jobs at saved mid-function addresses (after
# a DMA-list stall interrupt, or a yield); lift every call's return address as
# an entry so those resumes stay in lifted code instead of the interpreter.
set(PS3RECOMP_SPU_RETURN_ENTRIES
    spu_57c32470defd573ccf1bed058cd0edd99a195a11300fc27cf108834c3dc01947)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/spu_blobs")
foreach(blob IN LISTS HDFURY_SPU_ALL_BLOBS)
    string(REPLACE ":" ";" _b "${blob}")
    list(GET _b 0 _vaddr)
    list(GET _b 1 _size)
    list(GET _b 2 _base)
    set(_flags "")
    list(LENGTH _b _nb)
    if(_nb GREATER 3)
        list(GET _b 3 _f)
        if(_f STREQUAL "scrub")
            set(_flags "--scrub-elf-magic")
        endif()
    endif()
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/spu_blobs/blob_${_vaddr}.elf")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/extract_spu_blob.py"
                --ps3recomp-tools "${PS3RECOMP_DIR}/tools" --elf "${GAME_ELF}"
                --vaddr ${_vaddr} --size ${_size} --base ${_base} --out "${_out}" ${_flags}
        RESULT_VARIABLE _rc OUTPUT_QUIET)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "extracting SPU blob ${blob} failed")
    endif()
    list(APPEND _spu_inputs "${_out}")
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/tools/extract_spu_blob.py")

ps3recomp_generate_spu("${CMAKE_CURRENT_BINARY_DIR}/generated_spu" ${_spu_inputs})

# The MultiStream plugins' lifted image ids, for their overlay registration:
# "<vaddr>:<image id>,..." from the lift's inventory.
set(HDFURY_MS_DSP_IDS "")
file(READ "${CMAKE_CURRENT_BINARY_DIR}/generated_spu/inventory.json" _inv)
string(JSON _np LENGTH "${_inv}" programs)
math(EXPR _last "${_np} - 1")
foreach(blob IN LISTS HDFURY_MS_DSP_BLOBS)
    string(REPLACE ":" ";" _b "${blob}")
    list(GET _b 0 _vaddr)
    foreach(i RANGE ${_last})
        string(JSON _occ GET "${_inv}" programs ${i} occurrences)
        if(_occ MATCHES "blob_${_vaddr}\\.elf")
            string(JSON _id GET "${_inv}" programs ${i} image_id)
            string(JSON _st GET "${_inv}" programs ${i} status)
            if(_st STREQUAL "registered")
                # The overlay's signature: its first 16 bytes (in this
                # segment, file offset = vaddr - 0x10000).
                math(EXPR _fo "${_vaddr} - 0x10000")
                file(READ "${GAME_ELF}" _sig OFFSET ${_fo} LIMIT 16 HEX)
                list(APPEND HDFURY_MS_DSP_IDS "${_vaddr}:${_id}:${_sig}")
            endif()
        endif()
    endforeach()
endforeach()
string(REPLACE ";" "," HDFURY_MS_DSP_IDS "${HDFURY_MS_DSP_IDS}")
message(STATUS "Game:            MultiStream DSP overlays: ${HDFURY_MS_DSP_IDS}")

# Port-owned replacements for lifted SPU routines, as image:func_addr:hook,
# or image:func_addr:hook:cont_addr. Each hook is called first thing in the
# lifted function; when it returns nonzero the lifted body never runs, and the
# function returns through the link register (SPU_RET) -- or, given cont_addr,
# goes on to the lifted code there (a replaced loop continues to its exit
# block). Inserted into the generated source at configure time.
#   - FIOS task (image spu_3f06...): its two-step CellSpursLFQueue pop,
#     begin at LS 0x94B0 and end at 0x9398, paired with our
#     _cellSpursLFQueuePushBody (spurs_lfqueue.cpp)
set(_fios spu_3f06153c7889669635cedcedfb0e8ee50758c16428856d2369da59647b35e72b)
#   - MultiStream's mixer task (image spu_e338...): its hot DSP routines,
#     done natively (ms_mixer_native.cpp)
set(_msmix spu_e33837bb55e56b6d6ae06bac574b8fa614976a6c4cf40b0b98348c868d490c53)
set(HDFURY_SPU_HOOKS
    "${_fios}:000094B0:hdfury_spu_lfq_pop_begin"
    "${_fios}:00009398:hdfury_spu_lfq_pop_end"
    "${_msmix}:000030D8:hdfury_msmix_vag"
    "${_msmix}:0000BFAC:hdfury_msmix_cubic:0000C3F8"
    "${_msmix}:0000C3F8:hdfury_msmix_cubic_exit"
    "${_msmix}:00008E2C:hdfury_msmix_fill_a:00008E3C"
    "${_msmix}:00008ED8:hdfury_msmix_fill_b:00008EE8"
    "${_msmix}:00005560:hdfury_msmix_fft"
    "${_msmix}:00004D70:hdfury_msmix_fft_done"
    "${_msmix}:00005B90:hdfury_msmix_rfft"
    "${_msmix}:00005DB0:hdfury_msmix_rfft_done"
    "${_msmix}:0000F728:hdfury_msmix_mix_r22"
    "${_msmix}:00010578:hdfury_msmix_mix_r23"
    "${_msmix}:00011FE0:hdfury_msmix_mix_r22"
    "${_msmix}:000122D0:hdfury_msmix_mix_r23"
    "${_msmix}:0000F7D0:hdfury_msmix_mix_done"
    "${_msmix}:0001048C:hdfury_msmix_mix_done"
    "${_msmix}:00011EE4:hdfury_msmix_mix_done"
    "${_msmix}:000119F8:hdfury_msmix_mix_done"
    "${_msmix}:00012378:hdfury_msmix_mix_done")
# Every generated source is first stripped of hooks from earlier configures, so
# the list given is the whole truth; a file is rewritten only if it changes.
# Sources are <dir>/<image>/spu_recomp.c; a hook names its image by <image>.
function(hdfury_apply_spu_hooks dir hooks)
    file(GLOB _srcs "${dir}/*/spu_recomp.c")
    set(_hook_re "\n    { extern int [A-Za-z0-9_]+\\(spu_context\\*\\); if \\([A-Za-z0-9_]+\\(ctx\\)\\) { [^\n]* } } /\\* hdfury hook \\*/")
    foreach(_src IN LISTS _srcs)
        file(READ "${_src}" _orig)
        string(REGEX REPLACE "${_hook_re}" "" _text "${_orig}")
        get_filename_component(_img "${_src}" DIRECTORY)
        get_filename_component(_img "${_img}" NAME)
        foreach(hook IN LISTS hooks)
            string(REPLACE ":" ";" _h "${hook}")
            list(GET _h 0 _himg)
            if(NOT _himg STREQUAL _img)
                continue()
            endif()
            list(GET _h 1 _addr)
            list(GET _h 2 _fn)
            set(_then "SPU_RET(ctx);")
            list(LENGTH _h _hn)
            if(_hn GREATER 3)
                list(GET _h 3 _cont)
                set(_then "SPU_DIRECT(ctx, 0x${_cont}, ${_img}_spu_func_${_cont});")
                string(FIND "${_text}" "void ${_img}_spu_func_${_cont}(spu_context* ctx) {" _at)
                if(_at EQUAL -1)
                    message(FATAL_ERROR "SPU hook ${hook}: continuation not found in ${_src}")
                endif()
            endif()
            set(_sig "void ${_img}_spu_func_${_addr}(spu_context* ctx) {")
            string(FIND "${_text}" "${_sig}" _at)
            if(_at EQUAL -1)
                message(FATAL_ERROR "SPU hook ${hook}: function not found in ${_src}")
            endif()
            string(REPLACE "${_sig}"
                "${_sig}\n    { extern int ${_fn}(spu_context*); if (${_fn}(ctx)) { ${_then} } } /* hdfury hook */"
                _text "${_text}")
            message(STATUS "Game:            SPU hook ${_fn} at ${_img}+0x${_addr}")
        endforeach()
        if(NOT _text STREQUAL _orig)
            file(WRITE "${_src}" "${_text}")
        endif()
    endforeach()
    foreach(hook IN LISTS hooks)
        string(REPLACE ":" ";" _h "${hook}")
        list(GET _h 0 _himg)
        if(NOT EXISTS "${dir}/${_himg}/spu_recomp.c")
            message(FATAL_ERROR "SPU hook ${hook}: image ${_himg} was not generated")
        endif()
    endforeach()
endfunction()
hdfury_apply_spu_hooks("${CMAKE_CURRENT_BINARY_DIR}/generated_spu" "${HDFURY_SPU_HOOKS}")
# ---------------------------------------------------------------------------
# SPURS job modules linked into the EBOOT (Wws_Job jobs: Edge geometry, the MP3
# decoder, ...). They are streamed into the job code buffer at LS 0x4000 by the
# Wws_Job policy module, so the image scan above never sees them;
# lift_jobmods --engine-elf finds them in the PPU ELF's segments and registers
# each as a verified streamed region keyed by its source EA (constructor in
# jobmods_register.c). Unlifted, they ran in the SPU interpreter.
# Cached like the PPU lift: re-run only when the ELF or the tools change.
# ---------------------------------------------------------------------------
set(_jobmods_dir "${CMAKE_CURRENT_BINARY_DIR}/jobmods")
# --return-entries: jobs stall on DMA lists and are resumed mid-function at the
# saved address; each call's return address must be a lifted entry for that.
# HDFURY_JOBMOD_LIFT_ARGS overrides the list, e.g. to A/B a lifting option.
set(HDFURY_JOBMOD_LIFT_ARGS "--return-entries;--pc-probe-entries;--linear-entries" CACHE STRING
    "lift_jobmods.py options for the job modules")
set(_jm_args ${HDFURY_JOBMOD_LIFT_ARGS})
# Edge geometry (job module f976d268e0cf) culls every triangle on the SPUs
# before the RSX sees it: half of all SPU time in a race. The host GPU culls
# in hardware for nothing, so pass Edge culling flavor 0 (none) instead of the
# game's (2 or 3): `shlqbyi $r4, $r97, 0` at LS 0x6834, the flavor argument of
# the call to the culling function at 0xCCC8, becomes `il $r4, 0`. Needs the
# raw vertex path (patch 0012), or the extra triangles cost the RSX thread
# more than the SPUs save. See docs/PLAN.md.
option(HDFURY_EDGE_GPU_CULL "Leave triangle culling to the GPU instead of Edge on the SPUs" ON)
if(HDFURY_EDGE_GPU_CULL)
    list(APPEND _jm_args "--patch-insn" "f976d268e0cf:6834:3FE03084:40800004")
endif()
file(SHA256 "${GAME_ELF}" _jm_stamp)
string(APPEND _jm_stamp " ${_jm_args}")
foreach(_tool IN ITEMS lift_jobmods.py spu_lifter.py wrap_spu_elf.py find_spu_functions.py spu_disasm.py)
    file(SHA256 "${PS3RECOMP_DIR}/tools/${_tool}" _h)
    string(APPEND _jm_stamp " ${_h}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PS3RECOMP_DIR}/tools/${_tool}")
endforeach()
set(_jm_old "")
if(EXISTS "${_jobmods_dir}/lift.stamp")
    file(READ "${_jobmods_dir}/lift.stamp" _jm_old)
endif()
if(NOT _jm_old STREQUAL _jm_stamp)
    message(STATUS "Game:            lifting SPURS job modules from the EBOOT")
    file(REMOVE_RECURSE "${_jobmods_dir}")
    file(MAKE_DIRECTORY "${_jobmods_dir}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${PS3RECOMP_DIR}/tools/lift_jobmods.py"
                --engine-elf "${GAME_ELF}" --out "${_jobmods_dir}" ${_jm_args}
        OUTPUT_FILE "${_jobmods_dir}/lift.log" ERROR_FILE "${_jobmods_dir}/lift.log"
        RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "lift_jobmods failed; see ${_jobmods_dir}/lift.log")
    endif()
    file(WRITE "${_jobmods_dir}/lift.stamp" "${_jm_stamp}")
endif()
# Hooks in job modules, as for the SPU images above (image = module name).
#   - Edge geometry: hdfury_edge_job_observe at the job's main function (LS
#     0x6500) records each job's parameters for HDFURY_EDGE_INVENTORY
#     (edge_inventory.cpp), and hdfury_edge_cull_observe at its call to the
#     culling function (0x6830) records Edge's context. Neither handles the call.
set(HDFURY_JOBMOD_HOOKS
    "jobmod_f976d268e0cf_e0030:00006500:hdfury_edge_job_observe"
    "jobmod_f976d268e0cf_e0030:00006650:hdfury_edge_phase_b"
    "jobmod_f976d268e0cf_e0030:000067E8:hdfury_edge_predecode_observe"
    "jobmod_f976d268e0cf_e0030:00006814:hdfury_edge_phase_mid"
    "jobmod_f976d268e0cf_e0030:00006830:hdfury_edge_cull_observe")
hdfury_apply_spu_hooks("${_jobmods_dir}" "${HDFURY_JOBMOD_HOOKS}")
file(GLOB _jobmod_sources "${_jobmods_dir}/*/spu_recomp.c")
list(APPEND _jobmod_sources "${_jobmods_dir}/jobmods_register.c")
list(LENGTH _jobmod_sources _n)
math(EXPR _n "${_n} - 1")
message(STATUS "Game:            ${_n} SPURS job module(s)")

# spu_dispatch_mt.c is the musttail indirect-branch path; it must be built by
# clang as part of the port, not the runtime library.
set(SPU_SOURCES ${SPU_GENERATED_SOURCES} ${_jobmod_sources}
    "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
list(LENGTH SPU_GENERATED_SOURCES _n)
message(STATUS "Game:            ${_n} generated SPU source(s)")

# ---------------------------------------------------------------------------
# The executable
# ---------------------------------------------------------------------------
# The PPU boot scaffold #includes the lift's ppu_recomp.h, so it is built here.
set(PS3RECOMP_SCAFFOLD
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp")

# Android: a shared library, libmain.so, that SDL's Java activity loads and
# calls (SDL_main); everywhere else an executable.
set(HDFURY_SOURCES
    main.cpp
    stubs.cpp
    spurs_lfqueue.cpp
    edge_inventory.cpp
    audio_inventory.cpp
    ms_dsp_overlays.cpp
    ms_dsp_native.cpp
    ms_mixer_native.cpp
    scene_width.cpp
    frame_pacing.cpp
    frame_timeline.cpp
    frame_map.cpp
    native_capture.cpp
    native_render.cpp
    native_resolve.cpp
    linux_sampler.cpp
    jm_trace.cpp
    jm_native.cpp
    edge_submit.cpp
    data_paths.cpp
    shader_prep.cpp
    shader_catalogue.cpp
    shader_job.cpp
    game_screen.cpp
    light_probes.cpp
    job_submit.cpp
    raymesh.cpp
    live_rcs.cpp
    autosave_probe.cpp
    debug_weapons.cpp
    boot_skip.cpp
    mp3_native.cpp
    port_extension.cpp
    ${PS3RECOMP_SCAFFOLD}
    ${HLE_NID_TABLE}
    ${SPU_SOURCES})
if(ANDROID)
    add_library(hdfury SHARED ${HDFURY_SOURCES} android_host.cpp android_saves.cpp)
    set_target_properties(hdfury PROPERTIES OUTPUT_NAME main)
    # SDL is linked in statically: keep its JNI entry point (it registers the
    # Java activity's native methods) and SDL_main exported from the library.
    target_link_options(hdfury PRIVATE -Wl,--undefined=JNI_OnLoad)
    target_link_libraries(hdfury PRIVATE android nativewindow log)
else()
    add_executable(hdfury ${HDFURY_SOURCES})
endif()
set_source_files_properties(ms_dsp_overlays.cpp PROPERTIES
    COMPILE_DEFINITIONS "HDFURY_MS_DSP_IDS=\"${HDFURY_MS_DSP_IDS}\"")

# The lifted PPU code is its own object library so its compiles can run in a
# smaller Ninja pool: each ~600k-line TU needs gigabytes of RAM, and a
# full-width parallel build exhausts the Docker VM's memory.
# Default: as many as fit in memory at ~2.6 GB each, keeping 4 GB for the
# linker and everything else.
cmake_host_system_information(RESULT _mem_mb QUERY TOTAL_PHYSICAL_MEMORY)
math(EXPR _lift_jobs "(${_mem_mb} - 4096) / 2600")
if(_lift_jobs LESS 1)
    set(_lift_jobs 1)
endif()
set(HDFURY_LIFT_JOBS ${_lift_jobs} CACHE STRING
    "Parallel compiles of lifted PPU sources (default from host memory)")
message(STATUS "Game:            lifted sources compile ${HDFURY_LIFT_JOBS} at a time (${_mem_mb} MB RAM)")
set_property(GLOBAL APPEND PROPERTY JOB_POOLS hdfury_lift=${HDFURY_LIFT_JOBS})
add_library(hdfury_lifted OBJECT ${PPU_RECOMP_SOURCES})
set_target_properties(hdfury_lifted PROPERTIES JOB_POOL_COMPILE hdfury_lift)
target_link_libraries(hdfury PRIVATE hdfury_lifted)

# Lifted PPU functions the port owns (tools/ppu_owned.py): the chunk that
# defines func_X gets a forced header renaming its definition to
# func_X_lifted; game code defines func_X and calls func_X_lifted for what it
# does not handle. Only the defining chunks recompile when this list changes.
set(HDFURY_PPU_OWNED
    003AC430    # did the last flip keep up (scene_width.cpp)
    003A6880    # Edge submission builder (edge_submit.cpp)
    0004DF2C    # ship reflection maps from light probes (light_probes.cpp)
    00479C50    # the Wws job queue barrier: a batch returned (light_probes.cpp)
    0047A1A4    # the Wws job queue submit: who submits what (job_submit.cpp)
    003A8190    # draw list to the SPU (LiveRcsBlackBox) (live_rcs.cpp)
    0051C9E4    # the game's printf (autosave_probe.cpp, diagnostics)
    0051C974    # the game's other printf (autosave_probe.cpp, diagnostics)
    00172D6C    # save manager update (autosave_probe.cpp, diagnostics)
    00172D4C    # save manager dialog callbacks (autosave_probe.cpp, diagnostics)
    00172D40
    00291798    # the AI pickup roll (debug_weapons.cpp: HDFURY_FORCE_WEAPON)
    00292224    # the player pickup roll (debug_weapons.cpp)
    000932D8    # the front end's screen switch (boot_skip.cpp)
    005C1500    # LibMP3 feed (mp3_native.cpp)
    005C13C8    # LibMP3 decode_frame (mp3_native.cpp)
    004521C4    # the game's poll-wait for the RSX (frame_timeline.cpp, timing only)
    00460D38    # set fragment program (frame_map.cpp, counting only)
    0045E838    # vertex-constant writers (frame_map.cpp, counting only)
    0045EBDC
    00460E34
    00460F88
    0045ED7C    # load vertex program (frame_map.cpp, counting only)
    00461124    # the game's draw writers (frame_map.cpp, counting only)
    0046119C
    00461238
    004613D0
)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/ppu_owned.py"
            "${PPU_RECOMP_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/ppu_owned" ${HDFURY_PPU_OWNED}
    OUTPUT_VARIABLE _owned OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _owned_rc)
if(NOT _owned_rc EQUAL 0)
    message(FATAL_ERROR "tools/ppu_owned.py failed")
endif()
string(REPLACE "\n" ";" _owned "${_owned}")
foreach(_pair IN LISTS _owned)
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _chunk)
    list(GET _pair 1 _hdr)
    if(MSVC)
        set_source_files_properties("${_chunk}" TARGET_DIRECTORY hdfury_lifted
            PROPERTIES COMPILE_OPTIONS "/FI${_hdr}" OBJECT_DEPENDS "${_hdr}")
    else()
        set_source_files_properties("${_chunk}" TARGET_DIRECTORY hdfury_lifted
            PROPERTIES COMPILE_OPTIONS "-include;${_hdr}" OBJECT_DEPENDS "${_hdr}")
    endif()
    get_filename_component(_n "${_chunk}" NAME)
    message(STATUS "Game:            ${_n} has port-owned functions")
endforeach()

set(_game_includes
    "${PPU_RECOMP_DIR}"
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/memory"
    "${PS3RECOMP_DIR}/runtime/syscalls"
    "${PS3RECOMP_DIR}/runtime/platform"
    "${PS3RECOMP_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(hdfury PRIVATE ${_game_includes})
target_include_directories(hdfury_lifted PRIVATE ${_game_includes})
# The native renderer (native_render.cpp) records Vulkan commands itself.
if(PS3RECOMP_VULKAN_INCLUDE_DIR)
    target_include_directories(hdfury PRIVATE "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
endif()
# hdfury_ui first: it uses the runtime's overlay hook (static link order)
target_link_libraries(hdfury PRIVATE hdfury_ui ps3recomp_runtime miniz)
# Linux: libstdc++ and libgcc linked in, so a release (an AppImage) needs only
# glibc from the host; the host's own libstdc++ stays the graphics drivers'.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(hdfury PRIVATE -static-libstdc++ -static-libgcc)
endif()
set_target_properties(hdfury PROPERTIES LINKER_LANGUAGE CXX)
if(WIN32)
    target_link_libraries(hdfury PRIVATE dbghelp user32 gdi32 winmm)
    enable_language(RC)
    target_sources(hdfury PRIVATE "${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.rc")   # the icon
    set_source_files_properties("${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.rc" PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.ico")
endif()

# Flags. clang-cl reports CMAKE_CXX_COMPILER_ID Clang with an MSVC front end;
# the GNU-style flags below go through its /clang: passthrough there.
if(MSVC)
    target_compile_options(hdfury PRIVATE /W3 /wd4100 /wd4244 /wd4267 /Zc:__cplusplus
        /clang:-fno-strict-aliasing /clang:-fwrapv)
    target_compile_definitions(hdfury PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(hdfury PRIVATE -Wall -Wextra -Wno-unused-parameter
        -fno-strict-aliasing -fwrapv)
endif()

# Lifted PPU translation units: generated, huge (~600k lines each).
#   - warnings off (nobody acts on them, and they bury real diagnostics)
#   - no FP contraction: a PPC fmadd is spelt as one where the lifter means one
#   - /bigobj: one lifted file passes the default COFF section limit
#   - always at least -O1, even in Debug: -O0 makes every inline helper a real
#     call and the game unplayably slow; debug the scaffold and runtime instead.
#   - -fwrapv: the lift spells PPC arithmetic as signed C arithmetic, which must wrap
if(MSVC)
    target_compile_options(hdfury_lifted PRIVATE
        /w /bigobj /clang:-fno-strict-aliasing /clang:-fwrapv /clang:-ffp-contract=off /clang:-O1)
else()
    target_compile_options(hdfury_lifted PRIVATE
        -w -fno-strict-aliasing -fwrapv -ffp-contract=off -O1)
endif()

# SPU sources: small and decode-hot, so full optimisation, and their bare
# #include "spu_context.h" scoped to them alone. /GS- drops the stack-cookie
# check clang-cl adds by default: ~4% of SPU-thread time, and the race slow
# phase went from 3-4 to 6-8 fps in Release without it.
# HDFURY_SPU_FAST_FLOAT: lifted SPU code does single-precision float maths with
# the host's IEEE operations instead of ps3recomp's bit-exact SPU emulation
# (local patch 0007; see the end of runtime/spu/spu_helpers.h). The
# interpreter and runtime stay exact. SPU number rules are matched where
# WipEout HD needs them: every group is bit-exact against the exact helpers
# over 1M lanes of every value class (an earlier round-to-nearest fma made the
# track vanish). On by default since the race became bound by Edge's SPU
# throughput (2026-12-05): A-B-B-A 26.7 / 23.4 vs exact 21.2 / 21.2 fps (~+18%);
# Edge's hot loop compiles to ~30% fewer instructions. Before that it made no
# difference, the race being paced elsewhere.
option(HDFURY_SPU_FAST_FLOAT "Approximate SPU float maths in lifted SPU code" ON)
set(_spu_defs SPU_USE_DISPATCH_MT)
# HDFURY_SPU_LS_READ_DIAG: keep ps3recomp's local-store read diagnostics (the
# SPU_LS_PROBE / watch / WWS-probe hooks) in lifted SPU code. Off: their gate is
# a call that may write memory on every local-store read, so the compiler
# reloads the SPU registers it holds after each one (local patch 0016).
option(HDFURY_SPU_LS_READ_DIAG "Keep local-store read diagnostics in lifted SPU code" OFF)
if(NOT HDFURY_SPU_LS_READ_DIAG)
    list(APPEND _spu_defs SPU_LS_READ_DIAG=0)
endif()
if(HDFURY_SPU_FAST_FLOAT)
    list(APPEND _spu_defs SPU_FAST_FLOAT)
    # HDFURY_SPU_FAST_FLOAT_MASK: which helper groups go fast (see spu_helpers.h).
    set(HDFURY_SPU_FAST_FLOAT_MASK 31 CACHE STRING "SPU_FAST_FLOAT_MASK for lifted SPU code")
    list(APPEND _spu_defs "SPU_FAST_FLOAT_MASK=${HDFURY_SPU_FAST_FLOAT_MASK}")
endif()
set_source_files_properties(${SPU_SOURCES} PROPERTIES
    INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
    COMPILE_DEFINITIONS "${_spu_defs}")
if(MSVC)
    set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "/clang:-O2;/GS-")
else()
    set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "-O2")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PortExtensions.cmake")
port_apply_extensions(hdfury)

install(TARGETS hdfury RUNTIME DESTINATION bin)
