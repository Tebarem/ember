# ember_set_warnings(<target>)
#
# Applies the Ember warning policy to one target only. It is never applied
# globally, so third-party code (SDL3) keeps its own warning settings.
#
# It also turns off the contraction of float expressions (a * b + c into one
# fused multiply-add): the incremental paint moves a list by adding the change of
# a scroll offset where a build composes the offset into each transform, and the
# exact damage (EMBER_VERIFY_INCREMENTAL) compares the two bit for bit. Fused, the
# two differ in the last bit on the targets with FMA in their base ISA (arm64,
# where clang contracts by default), and items whose pixels did not change count
# as changed. Unfused, every target computes what x86-64 does.
function(ember_set_warnings target)
    set(_ember_warning_flags
        -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes
        -Wvla -Wimplicit-fallthrough)
    target_compile_options(${target} PRIVATE
        "$<$<C_COMPILER_ID:GNU,Clang>:${_ember_warning_flags}>"
        "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-ffp-contract=off>")
endfunction()
