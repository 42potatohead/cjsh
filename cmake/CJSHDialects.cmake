# CJSHDialects.cmake
#
# This file is part of cjsh, CJ's Shell
#
# MIT License
#
# Copyright (c) 2026 Caden Finley
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

# Each src/NAME/NAME_dialect.h supplies NAME_dialect. The selected modules own
# their sources, their include directories, and their entries in the registry.
function(cjsh_select_dialects)
    set(root "${CMAKE_CURRENT_SOURCE_DIR}/src")
    set(available)
    foreach(header IN LISTS CJSH_ALL_HEADERS)
        file(RELATIVE_PATH relative "${root}" "${header}")
        if(relative MATCHES "^([^/]+)/([^/]+)_dialect[.]h$" AND CMAKE_MATCH_1 STREQUAL CMAKE_MATCH_2)
            set(name "${CMAKE_MATCH_1}")
            if(NOT name MATCHES "^[a-z][a-z0-9_]*$" OR name STREQUAL "all" OR name STREQUAL "count")
                message(FATAL_ERROR "Invalid dialect directory '${name}'")
            endif()
            list(APPEND available "${name}")
        endif()
    endforeach()

    # Prefer the native shell, then the standard shell. Keep other names in lexical order.
    foreach(name IN ITEMS posix cjsh)
        if(name IN_LIST available)
            list(REMOVE_ITEM available "${name}")
            list(PREPEND available "${name}")
        endif()
    endforeach()
    if(NOT CJSH_DIALECTS STREQUAL "all")
        foreach(name IN LISTS CJSH_DIALECTS)
            if(NOT name IN_LIST available)
                message(FATAL_ERROR "Unknown dialect '${name}'. Available dialects are ${available}.")
            endif()
        endforeach()
    endif()

    set(enabled)
    set(ids)
    set(headers)
    set(profiles)
    foreach(name IN LISTS available)
        if(NOT CJSH_DIALECTS STREQUAL "all" AND NOT name IN_LIST CJSH_DIALECTS)
            foreach(files IN ITEMS CJSH_ALL_CPP CJSH_ALL_HEADERS)
                foreach(file IN LISTS ${files})
                    string(FIND "${file}" "${root}/${name}/" prefix)
                    if(prefix EQUAL 0)
                        list(REMOVE_ITEM ${files} "${file}")
                    endif()
                endforeach()
            endforeach()
            continue()
        endif()
        string(SUBSTRING "${name}" 0 1 initial)
        string(TOUPPER "${initial}" initial)
        string(SUBSTRING "${name}" 1 -1 rest)
        list(APPEND enabled "${name}")
        string(APPEND ids "    ${initial}${rest},\n")
        string(APPEND headers "#include \"${name}/${name}_dialect.h\"\n")
        string(APPEND profiles "    ${name}_dialect,\n")
    endforeach()
    if("${enabled}" STREQUAL "")
        message(FATAL_ERROR "Select at least one shell dialect.")
    endif()
    message(STATUS "Shell dialects: ${enabled}")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/include")
    file(GENERATE OUTPUT "${output}/dialect_ids.inc" CONTENT "${ids}")
    file(GENERATE OUTPUT "${output}/dialect_headers.inc" CONTENT "${headers}")
    file(GENERATE OUTPUT "${output}/dialect_profiles.inc" CONTENT "${profiles}")
    set(CJSH_ALL_CPP "${CJSH_ALL_CPP}" PARENT_SCOPE)
    set(CJSH_ALL_HEADERS "${CJSH_ALL_HEADERS}" PARENT_SCOPE)
    set(CJSH_ENABLED_DIALECTS "${enabled}" PARENT_SCOPE)
endfunction()
