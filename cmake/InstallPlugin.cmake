# SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Runs at install time (see src/effect/CMakeLists.txt), with
#   KUP_PLUGIN      the plugin that was built
#   KUP_BUILDS_DIR  installed folder with one folder per build
#   KUP_PLUGIN_DIR  installed folder KWin looks for effects in
#
# A library stays in KWin's memory after its effect is unloaded, and loading
# the same path again gives the old copy. So each build is installed under a
# path of its own, with a link to it where KWin looks: Qt follows the link,
# and reloading the effect (`kupscale restart`) runs the new build. The file
# name has to stay the same, it is the effect's id.
foreach(var KUP_BUILDS_DIR KUP_PLUGIN_DIR)
    if(NOT IS_ABSOLUTE "${${var}}")
        set(${var} "${CMAKE_INSTALL_PREFIX}/${${var}}")
    endif()
endforeach()
get_filename_component(kup_name "${KUP_PLUGIN}" NAME)
file(SHA256 "${KUP_PLUGIN}" kup_build)
string(SUBSTRING "${kup_build}" 0 12 kup_build)

file(INSTALL DESTINATION "${KUP_BUILDS_DIR}/${kup_build}" TYPE MODULE FILES "${KUP_PLUGIN}")

# the link, put in place in one step
set(kup_link "${KUP_PLUGIN_DIR}/${kup_name}")
file(RELATIVE_PATH kup_target "${KUP_PLUGIN_DIR}" "${KUP_BUILDS_DIR}/${kup_build}/${kup_name}")
file(MAKE_DIRECTORY "$ENV{DESTDIR}${KUP_PLUGIN_DIR}")
file(CREATE_LINK "${kup_target}" "$ENV{DESTDIR}${kup_link}.new" SYMBOLIC)
file(RENAME "$ENV{DESTDIR}${kup_link}.new" "$ENV{DESTDIR}${kup_link}")
list(APPEND CMAKE_INSTALL_MANIFEST_FILES "${kup_link}")
message(STATUS "Installing: $ENV{DESTDIR}${kup_link} -> ${kup_target}")

# earlier builds; a KWin still running one keeps it in memory
file(GLOB kup_old "$ENV{DESTDIR}${KUP_BUILDS_DIR}/*/${kup_name}")
foreach(file IN LISTS kup_old)
    get_filename_component(dir "${file}" DIRECTORY)
    get_filename_component(build "${dir}" NAME)
    if(NOT build STREQUAL kup_build)
        message(STATUS "Removing old build: ${dir}")
        file(REMOVE_RECURSE "${dir}")
    endif()
endforeach()
