# The browser build (Emscripten): emcmake cmake -B build-web. Does nothing for other targets.
#
# It must run before any target is made: the flags go on every target, SDL included.
if(NOT EMSCRIPTEN)
    return()
endif()

if(EMBER_SHARED OR EMBER_NET)
    message(FATAL_ERROR "The browser build has no shared library and no sockets: leave EMBER_SHARED and EMBER_NET off")
endif()
if(EMBER_MIN_SIZE OR EMBER_COMPRESS_ASSETS)
    # The compressor (tools/lz) would be built for wasm and could not run in the build.
    message(FATAL_ERROR "EMBER_MIN_SIZE and EMBER_COMPRESS_ASSETS are not supported in the browser build")
endif()

# SDL's Emscripten sources use EM_ASM, which needs the GNU dialect.
set(CMAKE_C_EXTENSIONS ON)

# The JS engine boxes 64-bit pointers in its values (src/js/value.h), so the module is wasm64.
add_compile_options(-m64)
add_link_options(-m64)
# try_compile (SDL's checks) and find_* must see the same target.
string(APPEND CMAKE_REQUIRED_FLAGS " -m64")

# JSPI lets C wait for the browser (SDL_Delay, the GPU fences, buffer maps). SDL's WebGPU backend needs it or Asyncify, and
# Asyncify would rewrite nearly every function of the engine.
add_link_options(-sJSPI=1)

# The browser's own call stack (about 984 KB) runs out before this one: the engine's limits (EMBI_JS_DEFAULT_NATIVE_BYTES,
# EMBI_LAY_MAX_DEPTH) are set for it, and this one only has to hold what they allow. The heap is large because the garbage of a script stays until the script ends (src/js/heap.h, embi_js_gc_safepoint).
add_link_options(-sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=128MB -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=8MB)
add_link_options(-sEXIT_RUNTIME=1)

# SDL's WebGPU backend sits on emdawnwebgpu, a port that Emscripten downloads and that is C++ inside. It has to be linked
# as C++; none of Ember is compiled as it.
add_link_options(-sDEFAULT_TO_CXX=1)
