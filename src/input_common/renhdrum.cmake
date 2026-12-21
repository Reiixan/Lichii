# SPDX-License-Identifier: GPL-3.0-or-later

AddJsonPackage(NAME renhdrum DOWNLOAD_ONLY)

set(renhdrum_filename "${CMAKE_SHARED_LIBRARY_PREFIX}renhdrum${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(renhdrum_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
if (IS_MULTI_CONFIG)
    string(APPEND renhdrum_dir "/$<CONFIG>")
endif()
set(renhdrum_lib "${renhdrum_dir}/${renhdrum_filename}")
set(renhdrum_target "${CMAKE_CURRENT_BINARY_DIR}/renhdrum")
if (MSVC)
    set(renhdrum_triple x86_64-pc-windows-msvc)
    set(renhdrum_env "CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER=${CMAKE_LINKER}")
else()
    set(renhdrum_triple x86_64-unknown-linux-gnu)
endif()
set(renhdrum_notices "${renhdrum_SOURCE_DIR}/LICENSE-MIT" "${renhdrum_SOURCE_DIR}/NOTICE"
                     "${renhdrum_SOURCE_DIR}/vendor/opus/COPYING")
add_custom_command(
    OUTPUT "${renhdrum_lib}"
    COMMAND "${CMAKE_COMMAND}" -E env ${renhdrum_env}
            "${RENHDRUM_CARGO}" build --release --locked --target "${renhdrum_triple}"
            --target-dir "${renhdrum_target}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${renhdrum_dir}/licenses/renhdrum"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${renhdrum_notices}
            "${renhdrum_dir}/licenses/renhdrum"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${renhdrum_target}/${renhdrum_triple}/release/${renhdrum_filename}" "${renhdrum_lib}"
    WORKING_DIRECTORY "${renhdrum_SOURCE_DIR}"
    DEPENDS "${renhdrum_SOURCE_DIR}/Cargo.lock" "${PROJECT_SOURCE_DIR}/cpmfile.json"
    VERBATIM)
add_custom_target(build_renhdrum DEPENDS "${renhdrum_lib}")
add_library(renhdrum INTERFACE)
add_dependencies(renhdrum build_renhdrum)
target_include_directories(renhdrum INTERFACE "${renhdrum_SOURCE_DIR}/include")

install(FILES "${renhdrum_lib}" DESTINATION bin)
install(FILES ${renhdrum_notices} DESTINATION share/licenses/renhdrum)
