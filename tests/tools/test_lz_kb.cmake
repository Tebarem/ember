# SZ4: runs ember_incbin (width 8) and ember_kbstrip on a small header in the shape of kb_text_shape.h.
# Usage: cmake -DINCBIN=<exe> -DKBSTRIP=<exe> -DWORK=<dir> -P test_lz_kb.cmake

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# check(<what> <if() condition...>): stops with a message unless the condition holds.
function(check what)
    if(NOT (${ARGN}))
        message(FATAL_ERROR "FAIL: ${what}")
    endif()
endfunction()

# check_match(<what> <variable> <regex>) and check_no_match: the regex is not passed through a list.
function(check_match what var regex)
    if(NOT "${${var}}" MATCHES "${regex}")
        message(FATAL_ERROR "FAIL: ${what}")
    endif()
endfunction()
function(check_no_match what var regex)
    if("${${var}}" MATCHES "${regex}")
        message(FATAL_ERROR "FAIL: ${what}")
    endif()
endfunction()

set(_in "${WORK}/in.h")
file(WRITE "${_in}"
"/* fixture */
typedef unsigned long long u64;
static u64 Wide[3] = {
  1ull, 18446744073709551615ull, 0x0102030405060708ull,
};
static unsigned char Narrow[4] = { 1, 2, /* } ; */ 3, 4 };
static const unsigned char Frozen[2] = { 1, 2 };
static unsigned char Twice[1] = { 1 };
static unsigned char Twice[1] = { 2 };
static unsigned Get(unsigned i) { return Wide[i] + Narrow[i % 4]; }
")

# incbin width 8: little-endian, the full 64 bits.
execute_process(COMMAND "${INCBIN}" "${_in}" Wide 8 "${WORK}/wide.bin" RESULT_VARIABLE _r OUTPUT_VARIABLE _o)
check("incbin width 8 runs" _r EQUAL 0)
string(STRIP "${_o}" _o)
check("incbin prints the element count (got ${_o})" _o EQUAL 3)
file(READ "${WORK}/wide.bin" _hex HEX)
check("incbin width 8 bytes (got ${_hex})" _hex STREQUAL "0100000000000000ffffffffffffffff0807060504030201")

# A value that does not fit is still refused for the narrower widths.
execute_process(COMMAND "${INCBIN}" "${_in}" Wide 4 "${WORK}/narrow.bin" RESULT_VARIABLE _r ERROR_QUIET OUTPUT_QUIET)
check("incbin width 4 refuses a 64-bit value" NOT _r EQUAL 0)
execute_process(COMMAND "${INCBIN}" "${_in}" Narrow 3 "${WORK}/x.bin" RESULT_VARIABLE _r ERROR_QUIET OUTPUT_QUIET)
check("incbin refuses width 3" NOT _r EQUAL 0)

# kbstrip: the initializers go, the type and the length stay, the rest of the text is untouched.
execute_process(COMMAND "${KBSTRIP}" "${_in}" "${WORK}/out.h" Wide Narrow RESULT_VARIABLE _r OUTPUT_QUIET ERROR_VARIABLE _e)
check("kbstrip strips two tables (${_e})" _r EQUAL 0)
file(READ "${WORK}/out.h" _out)
check_match("Wide is declared without initializer" _out "static u64 Wide[[]3[]];")
check_match("Narrow is declared without initializer" _out "static unsigned char Narrow[[]4[]];")
check_no_match("the Wide values are gone" _out "18446744073709551615")
check_no_match("the Narrow initializer is gone, with its comment" _out "[}] ; ")
check_match("other tables are untouched" _out "static const unsigned char Frozen[[]2[]] = { 1, 2 };")
check_match("uses are untouched" _out "return Wide[[]i[]] [+] Narrow[[]i % 4[]];")
check_match("the text before is untouched" _out "^/[*] fixture [*]/")

# The same input again gives the same bytes.
file(READ "${WORK}/out.h" _first HEX)
execute_process(COMMAND "${KBSTRIP}" "${_in}" "${WORK}/out.h" Wide Narrow RESULT_VARIABLE _r OUTPUT_QUIET ERROR_QUIET)
file(READ "${WORK}/out.h" _second HEX)
check("kbstrip is repeatable" _r EQUAL 0 AND _first STREQUAL _second)

# Refusals: a missing name, a const table and a name defined twice. No output is written.
foreach(_bad IN ITEMS Missing Frozen Twice)
    file(REMOVE "${WORK}/bad.h")
    execute_process(COMMAND "${KBSTRIP}" "${_in}" "${WORK}/bad.h" Wide ${_bad} RESULT_VARIABLE _r OUTPUT_QUIET ERROR_VARIABLE _e)
    check("kbstrip refuses ${_bad}" NOT _r EQUAL 0)
    check("kbstrip writes no output for ${_bad}" NOT EXISTS "${WORK}/bad.h")
    check_match("the message names ${_bad} (${_e})" _e "${_bad}")
endforeach()
message(STATUS "tools_lz_kb: ok")
