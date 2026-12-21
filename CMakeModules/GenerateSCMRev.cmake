# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-License-Identifier: GPL-2.0-or-later

# generate git/build information
include(GetSCMRev)

function(get_timestamp _var)
    string(TIMESTAMP timestamp UTC)
    set(${_var} "${timestamp}" PARENT_SCOPE)
endfunction()

get_timestamp(BUILD_DATE)

if (LICHII_BUILD_TAG MATCHES "^build-[0-9]+$" OR LICHII_BUILD_TAG STREQUAL "nightly")
    set(BUILD_VERSION "${LICHII_BUILD_TAG}")
    set(IS_DEV_BUILD false)
elseif (DEFINED GIT_RELEASE)
    set(BUILD_VERSION "${GIT_TAG}")
    set(GIT_REFSPEC "${GIT_RELEASE}")
    set(IS_DEV_BUILD false)
else()
    string(SUBSTRING ${GIT_COMMIT} 0 10 BUILD_VERSION)
    set(BUILD_VERSION "${BUILD_VERSION}-${GIT_REFSPEC}")
    set(IS_DEV_BUILD true)
endif()

if (NIGHTLY_BUILD OR LICHII_BUILD_TAG STREQUAL "nightly")
    set(IS_NIGHTLY_BUILD true)
else()
    set(IS_NIGHTLY_BUILD false)
endif()

set(GIT_DESC ${BUILD_VERSION})
if (NOT (LICHII_BUILD_TAG MATCHES "^build-[1-9][0-9]*$" OR LICHII_BUILD_TAG STREQUAL "nightly"))
    set(LICHII_BUILD_LABEL "")
endif()
string(REPLACE "\\" "\\\\" LICHII_BUILD_LABEL "${LICHII_BUILD_LABEL}")
string(REPLACE "\"" "\\\"" LICHII_BUILD_LABEL "${LICHII_BUILD_LABEL}")
string(REPLACE "\n" "\\n" LICHII_BUILD_LABEL "${LICHII_BUILD_LABEL}")
string(REPLACE "\r" "\\r" LICHII_BUILD_LABEL "${LICHII_BUILD_LABEL}")
# The nightly tag moves, so the log's version line names the commit.
if (LICHII_BUILD_TAG STREQUAL "nightly")
    string(SUBSTRING ${GIT_COMMIT} 0 10 GIT_DESC)
    set(GIT_DESC "nightly-${GIT_DESC}")
endif()

# Generate cpp with Git revision from template

set(BUILD_AUTO_UPDATE_STABLE_REPO "zortos293/Lichii")
set(BUILD_AUTO_UPDATE_STABLE_API "api.github.com")
set(BUILD_AUTO_UPDATE_API_PATH "/repos/zortos293/Lichii/releases?per_page=100")
set(BUILD_AUTO_UPDATE_WEBSITE "https://github.com")
set(BUILD_AUTO_UPDATE_REPO "zortos293/Lichii")
if (NIGHTLY_BUILD)
    set(REPO_NAME "Lichii Nightly")
else()
    set(REPO_NAME "Lichii")
endif()

set(BUILD_ID ${GIT_REFSPEC})
set(BUILD_FULLNAME "${REPO_NAME} ${BUILD_VERSION} ")
set(CXX_COMPILER "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

configure_file(scm_rev.cpp.in scm_rev.cpp @ONLY)
