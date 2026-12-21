# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(mod_store_install_tests
    mod_store_install.cpp
    ../../lichii/mod_store/mod_store_install.cpp
    ../../lichii/mod_store/mod_store_install.h
)
target_include_directories(mod_store_install_tests PRIVATE ../..)
target_link_libraries(mod_store_install_tests PRIVATE
    Qt6::Core Qt6::Test QuaZip::QuaZip LibArchive::LibArchive)
target_compile_definitions(mod_store_install_tests PRIVATE
    MOD_STORE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME mod_store_install COMMAND mod_store_install_tests)
