# Pure CMake generator for compile-time schema key constants (SchemaKeys.h).
# Requires CMake >= 3.19 for string(JSON ...). No Python or external tools.
#
# Usage from CMakeLists.txt:
#   include(cmake/GenerateSchemaKeys.cmake)
#
# Standalone CLI test:
#   cmake -DSETTINGSCORE_SCHEMA_DIR=/path/to/schema \
#         -DOUTPUT_FILE=/tmp/SchemaKeys.h \
#         -P cmake/GenerateSchemaKeys.cmake

if(NOT DEFINED SETTINGSCORE_SCHEMA_DIR OR "${SETTINGSCORE_SCHEMA_DIR}" STREQUAL "")
    message(FATAL_ERROR "GenerateSchemaKeys.cmake: SETTINGSCORE_SCHEMA_DIR is not set")
endif()

set(_schema_file "${SETTINGSCORE_SCHEMA_DIR}/schema.json")
set(_defaults_file "${SETTINGSCORE_SCHEMA_DIR}/defaults.json")

if(NOT EXISTS "${_schema_file}")
    message(FATAL_ERROR "GenerateSchemaKeys.cmake: missing ${_schema_file}")
endif()

if(DEFINED OUTPUT_FILE AND NOT "${OUTPUT_FILE}" STREQUAL "")
    set(_output_file "${OUTPUT_FILE}")
elseif(DEFINED CMAKE_CURRENT_BINARY_DIR AND NOT "${CMAKE_CURRENT_BINARY_DIR}" STREQUAL "")
    set(_output_file "${CMAKE_CURRENT_BINARY_DIR}/SchemaKeys.h")
else()
    message(FATAL_ERROR "GenerateSchemaKeys.cmake: OUTPUT_FILE or CMAKE_CURRENT_BINARY_DIR must be set")
endif()

if(NOT CMAKE_SCRIPT_MODE_FILE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_schema_file}")
    if(EXISTS "${_defaults_file}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_defaults_file}")
    endif()
endif()

function(_lerp_schema_to_pascal_case input out_var)
    string(REGEX REPLACE "[^A-Za-z0-9]+" ";" _parts "${input}")
    set(_result "")
    foreach(_part IN LISTS _parts)
        if(_part STREQUAL "")
            continue()
        endif()
        string(SUBSTRING "${_part}" 0 1 _first)
        string(TOUPPER "${_first}" _first)
        string(SUBSTRING "${_part}" 1 -1 _rest)
        string(APPEND _result "${_first}${_rest}")
    endforeach()
    if(_result STREQUAL "")
        set(_result "Key")
    elseif(_result MATCHES "^[0-9]")
        set(_result "Key${_result}")
    endif()
    set(${out_var} "${_result}" PARENT_SCOPE)
endfunction()

function(_lerp_schema_escape_cpp input out_var)
    string(REPLACE "\\" "\\\\" _escaped "${input}")
    string(REPLACE "\"" "\\\"" _escaped "${_escaped}")
    set(${out_var} "${_escaped}" PARENT_SCOPE)
endfunction()

file(READ "${_schema_file}" _schema_json)
set(_has_defaults FALSE)
if(EXISTS "${_defaults_file}")
    file(READ "${_defaults_file}" _defaults_json)
    set(_has_defaults TRUE)
endif()

string(JSON _sections_type ERROR_VARIABLE _json_err TYPE "${_schema_json}" sections)
if(_json_err OR NOT _sections_type STREQUAL "OBJECT")
    message(FATAL_ERROR "GenerateSchemaKeys.cmake: ${_schema_file} missing top-level 'sections' object (${_json_err})")
endif()

string(JSON _sections_len ERROR_VARIABLE _json_err LENGTH "${_schema_json}" sections)
if(_json_err)
    message(FATAL_ERROR "GenerateSchemaKeys.cmake: failed reading sections length: ${_json_err}")
endif()

set(_section_names "")
if(_sections_len GREATER 0)
    math(EXPR _sections_last "${_sections_len} - 1")
    foreach(_sidx RANGE 0 ${_sections_last})
        string(JSON _sec_name ERROR_VARIABLE _json_err MEMBER "${_schema_json}" sections ${_sidx})
        if(_json_err)
            message(FATAL_ERROR "GenerateSchemaKeys.cmake: failed reading section index ${_sidx}: ${_json_err}")
        endif()
        list(APPEND _section_names "${_sec_name}")
    endforeach()
endif()

set(_body "")
set(_section_count 0)
set(_key_count 0)

foreach(_sec_name IN LISTS _section_names)
    math(EXPR _section_count "${_section_count} + 1")

    set(_keys "")

    # 1. Canonical keys from defaults.json (when available alongside schema.json).
    if(_has_defaults)
        string(JSON _def_type ERROR_VARIABLE _def_err TYPE "${_defaults_json}" defaults "${_sec_name}")
        if(NOT _def_err AND _def_type STREQUAL "OBJECT")
            string(JSON _def_len ERROR_VARIABLE _def_err LENGTH "${_defaults_json}" defaults "${_sec_name}")
            if(NOT _def_err AND _def_len GREATER 0)
                math(EXPR _def_last "${_def_len} - 1")
                foreach(_didx RANGE 0 ${_def_last})
                    string(JSON _dkey ERROR_VARIABLE _def_err MEMBER "${_defaults_json}" defaults "${_sec_name}" ${_didx})
                    if(NOT _def_err)
                        list(FIND _keys "${_dkey}" _pos)
                        if(_pos EQUAL -1)
                            list(APPEND _keys "${_dkey}")
                        endif()
                    endif()
                endforeach()
            endif()
        endif()
    endif()

    # 2. Keys listed in schema.json globalOnlyKeys.
    string(JSON _gk_type ERROR_VARIABLE _gk_err TYPE "${_schema_json}" sections "${_sec_name}" globalOnlyKeys)
    if(NOT _gk_err AND _gk_type STREQUAL "ARRAY")
        string(JSON _gk_len ERROR_VARIABLE _gk_err LENGTH "${_schema_json}" sections "${_sec_name}" globalOnlyKeys)
        if(NOT _gk_err AND _gk_len GREATER 0)
            math(EXPR _gk_last "${_gk_len} - 1")
            foreach(_gidx RANGE 0 ${_gk_last})
                string(JSON _gtype ERROR_VARIABLE _gk_err TYPE "${_schema_json}" sections "${_sec_name}" globalOnlyKeys ${_gidx})
                if(NOT _gk_err AND _gtype STREQUAL "STRING")
                    string(JSON _gkey ERROR_VARIABLE _gk_err GET "${_schema_json}" sections "${_sec_name}" globalOnlyKeys ${_gidx})
                    if(NOT _gk_err)
                        list(FIND _keys "${_gkey}" _pos)
                        if(_pos EQUAL -1)
                            list(APPEND _keys "${_gkey}")
                        endif()
                    endif()
                endif()
            endforeach()
        endif()
    endif()

    # 3. Keys listed in schema.json fields (including nested dotted paths such as tokens space.xs).
    string(JSON _fields_type ERROR_VARIABLE _fld_err TYPE "${_schema_json}" sections "${_sec_name}" fields)
    if(NOT _fld_err AND _fields_type STREQUAL "OBJECT")
        string(JSON _fields_len ERROR_VARIABLE _fld_err LENGTH "${_schema_json}" sections "${_sec_name}" fields)
        if(NOT _fld_err AND _fields_len GREATER 0)
            math(EXPR _fields_last "${_fields_len} - 1")
            foreach(_fidx RANGE 0 ${_fields_last})
                string(JSON _fkey ERROR_VARIABLE _fld_err MEMBER "${_schema_json}" sections "${_sec_name}" fields ${_fidx})
                if(NOT _fld_err)
                    list(FIND _keys "${_fkey}" _pos)
                    if(_pos EQUAL -1)
                        list(APPEND _keys "${_fkey}")
                    endif()
                endif()
            endforeach()
        endif()
    endif()

    _lerp_schema_to_pascal_case("${_sec_name}" _sec_ns)
    _lerp_schema_escape_cpp("${_sec_name}" _sec_lit)

    string(APPEND _body "namespace ${_sec_ns} {\n")
    string(APPEND _body "inline constexpr QLatin1StringView Section{\"${_sec_lit}\"};\n")

    set(_used_idents "Section")
    foreach(_key IN LISTS _keys)
        _lerp_schema_to_pascal_case("${_key}" _key_ident)
        list(FIND _used_idents "${_key_ident}" _ident_pos)
        if(NOT _ident_pos EQUAL -1)
            set(_suffix 2)
            while(TRUE)
                set(_candidate "${_key_ident}_${_suffix}")
                list(FIND _used_idents "${_candidate}" _cand_pos)
                if(_cand_pos EQUAL -1)
                    set(_key_ident "${_candidate}")
                    break()
                endif()
                math(EXPR _suffix "${_suffix} + 1")
            endwhile()
        endif()
        list(APPEND _used_idents "${_key_ident}")

        _lerp_schema_escape_cpp("${_key}" _key_lit)
        string(APPEND _body "inline constexpr QLatin1StringView ${_key_ident}{\"${_key_lit}\"};\n")
        math(EXPR _key_count "${_key_count} + 1")
    endforeach()

    string(APPEND _body "} // namespace ${_sec_ns}\n\n")
endforeach()

set(_header_content
"// Auto-generated from schema.json by GenerateSchemaKeys.cmake. Do not edit.
#pragma once

#include <QLatin1StringView>

namespace LerpSchema {

inline constexpr int kSectionCount = ${_section_count};
inline constexpr int kKeyCount = ${_key_count};

${_body}} // namespace LerpSchema
")

get_filename_component(_output_dir "${_output_file}" DIRECTORY)
if(NOT "${_output_dir}" STREQUAL "")
    file(MAKE_DIRECTORY "${_output_dir}")
endif()

set(_write_output TRUE)
if(EXISTS "${_output_file}")
    file(READ "${_output_file}" _existing_content)
    if(_existing_content STREQUAL _header_content)
        set(_write_output FALSE)
    endif()
endif()

if(_write_output)
    file(WRITE "${_output_file}" "${_header_content}")
endif()
