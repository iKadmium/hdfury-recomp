# Configure-time PPU lift of the game executable.
#
#   hdfury_lift_ppu(<elf> <out_dir>)
#
# Runs ps3recomp's ppu_loader + ppu_lifter on <elf>, writing ppu_recomp.h and
# the ppu_recomp_NNN.cpp chunks to <out_dir>. The lift takes minutes and its
# output does not depend on the target platform, so it is cached: <out_dir>
# carries a stamp of the ELF's and the tools' hashes, and is regenerated only
# when that stamp changes. Several presets can share one <out_dir> (a lock
# serialises concurrent configures). Re-runs CMake if the ELF or a tool changes.
#
# Sets in the caller's scope:
#   PPU_RECOMP_DIR      <out_dir>
#   PPU_RECOMP_SOURCES  the lifted translation units
function(hdfury_lift_ppu elf out_dir)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(tools "${PS3RECOMP_DIR}/tools")

    # Every Python file in tools/ may be imported by the loader or the lifter.
    file(GLOB tool_files "${tools}/*.py")
    list(SORT tool_files)
    file(SHA256 "${elf}" elf_hash)
    set(stamp_text "elf ${elf_hash}\n")
    foreach(f IN LISTS tool_files)
        file(SHA256 "${f}" h)
        get_filename_component(n "${f}" NAME)
        string(APPEND stamp_text "${n} ${h}\n")
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${elf}" ${tool_files})

    file(MAKE_DIRECTORY "${out_dir}/..")
    file(LOCK "${out_dir}.lock" GUARD FUNCTION TIMEOUT 3600)

    set(stamp "${out_dir}/lift.stamp")
    set(current "")
    if(EXISTS "${stamp}")
        file(READ "${stamp}" current)
    endif()

    if(NOT current STREQUAL stamp_text)
        message(STATUS "Lifting ${elf} -> ${out_dir} (takes a few minutes)")
        set(tmp "${out_dir}.tmp")
        file(REMOVE_RECURSE "${tmp}")
        file(MAKE_DIRECTORY "${tmp}/meta" "${tmp}/ppu")
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" "${tools}/ppu_loader.py" "${elf}" -o "${tmp}/meta"
            OUTPUT_FILE "${tmp}/loader.log" ERROR_FILE "${tmp}/loader.log"
            RESULT_VARIABLE rc)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "ppu_loader failed; see ${tmp}/loader.log")
        endif()
        get_filename_component(elf_base "${elf}" NAME_WE)
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" "${tools}/ppu_lifter.py" "${elf}"
                    --functions "${tmp}/meta/${elf_base}.functions.json"
                    --hle-stubs "${tmp}/meta/${elf_base}.imports.json"
                    --output "${tmp}/ppu"
            OUTPUT_FILE "${tmp}/lifter.log" ERROR_FILE "${tmp}/lifter.log"
            RESULT_VARIABLE rc)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "ppu_lifter failed; see ${tmp}/lifter.log")
        endif()
        file(WRITE "${tmp}/lift.stamp" "${stamp_text}")
        file(REMOVE_RECURSE "${out_dir}")
        file(RENAME "${tmp}" "${out_dir}")
        file(STRINGS "${out_dir}/lifter.log" summary REGEX "functions lifted|WARNING")
        foreach(line IN LISTS summary)
            message(STATUS "  ${line}")
        endforeach()
    else()
        message(STATUS "PPU lift up to date: ${out_dir}")
    endif()

    file(GLOB sources "${out_dir}/ppu/*.cpp")
    if(NOT sources OR NOT EXISTS "${out_dir}/ppu/ppu_recomp.h")
        message(FATAL_ERROR "Lift in ${out_dir} is incomplete; delete it and reconfigure")
    endif()
    set(PPU_RECOMP_DIR "${out_dir}/ppu" PARENT_SCOPE)
    set(PPU_RECOMP_SOURCES "${sources}" PARENT_SCOPE)
endfunction()
