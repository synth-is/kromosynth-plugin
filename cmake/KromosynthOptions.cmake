# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Björn Þór Jónsson
# Per-target compile configuration.
#
# KEEPABLE. Deliberately thin — one function, no policy beyond warnings and
# the C++ standard. Resist adding project-wide compile definitions here; they
# belong on the targets that need them so the dependency is visible.

function(kromosynth_configure_target target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)

    set_target_properties(${target_name} PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_STANDARD_REQUIRED ON)

    # -Wall/-Wextra/-Wpedantic are GCC/Clang spellings: MSVC reads /Wextra as a bad
    # numeric argument to /W (D8021), so it gets its own warning level.
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W3)
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic)
    endif()
endfunction()
