# Surge XT as a WCLAP, see circuit-forge/cmake/circuit-forge.cmake for the two configurations. Parts come from
# open-webclap's ports/surge-xt (MIT, LICENSE-open-webclap).
# Submodules it needs: PEGTL, eurorack/eurorack, fmt, pffft, r8brain-free-src, simde, tuning-library, zstd and sst/
# (basic-blocks, cpputils, effects, filters, plugininfra, waveshapers).
cmake_minimum_required(VERSION 3.25)
project(surge-xt-wclap VERSION 1.4.0 LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CIRCUIT_FORGE "${CMAKE_CURRENT_LIST_DIR}/../../circuit-forge" CACHE PATH "circuit-forge checkout")
option(SURGE_WCLAP_THIRD_PARTY "Ship the third party patches, wavetables and impulses too (430 MB)" OFF)

set(CIRCUIT_FORGE_JUCE_DEFINITIONS
    JucePlugin_Name="Surge XT" JucePlugin_Desc="Surge XT" JucePlugin_Manufacturer="Surge Synth Team"
    JucePlugin_VersionString="${PROJECT_VERSION}" JucePlugin_IsSynth=1 JucePlugin_WantsMidiInput=1
    JucePlugin_ProducesMidiOutput=0 JucePlugin_IsMidiEffect=0 JucePlugin_EditorRequiresKeyboardFocus=1)
include("${CIRCUIT_FORGE}/cmake/circuit-forge-juce.cmake")

set(ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(SRC "${ROOT}/src")
set(LIBS "${ROOT}/libs")
set(GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(BUNDLE "${CMAKE_BINARY_DIR}/surge.wclap")

# The flags Surge's own CMakeLists.txt sets for clang, and the kit's
add_compile_options(${CIRCUIT_FORGE_COMPILE_OPTIONS} -w -fno-math-errno -fno-trapping-math
    # Upstream gets these two through other headers of its standard libraries
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-fno-char8_t -include algorithm -include cstdlib>")

# ----------------------------------------------------------------------------------------------------------------------
# Generated sources: version (no date, host or branch: builds must be reproducible), shared resources, Lua preludes

set(SURGE_MAJOR_VERSION 1)
set(SURGE_SUB_VERSION 4)
set(SURGE_RELEASE_VERSION 0)
set(SURGE_RELEASE_NUMBER 0)
set(SURGE_BUILD_IS_RELEASE 1)
set(SURGE_FULL_VERSION "${PROJECT_VERSION} (WCLAP)")
set(SURGE_BUILD_HASH "93d4e2b")
set(GIT_COMMIT_HASH "93d4e2b")
set(GIT_BRANCH "v1.4.0")
set(SURGE_BUILD_ARCH "wasm32")
set(SURGE_BUILD_LOCATION "WCLAP")
set(CMAKE_INSTALL_PREFIX "/")
configure_file("${SRC}/common/version.cpp.in" "${GENERATED}/version.cpp")

include("${SRC}/cmake/CmakeRC.cmake")
set(SHARED "${ROOT}/resources/surge-shared")
cmrc_add_resource_library(surge-common-binary ALIAS surge::common-binary NAMESPACE surge_common_binary WHENCE "${SHARED}"
    "${SHARED}/configuration.xml" "${SHARED}/memoryWavetable.wt" "${SHARED}/oscspecification.html"
    "${SHARED}/paramdocumentation.xml" "${SHARED}/README_UserArea.txt" "${SHARED}/windows.wt")

set(LUA_PRELUDES formula_prelude.lua formula_prelude_test.lua wtse_prelude.lua)
add_custom_command(OUTPUT "${GENERATED}/LuaSources.cpp" "${GENERATED}/include/lua/LuaSources.h"
    COMMAND ${CMAKE_COMMAND} -P lua2cpp.cmake "${GENERATED}" LuaSources.cpp lua/LuaSources.h Surge::LuaSources ${LUA_PRELUDES}
    WORKING_DIRECTORY "${SRC}/lua" DEPENDS "${SRC}/lua/lua2cpp.cmake")

# ----------------------------------------------------------------------------------------------------------------------
# Libraries

add_subdirectory("${LIBS}/airwindows" airwindows EXCLUDE_FROM_ALL)
set(EURORACK_CLOUDS_IS_CLOUDS TRUE)
add_subdirectory("${LIBS}/eurorack" eurorack EXCLUDE_FROM_ALL)

# Lua 5.2.4, Surge's own fallback for platforms without LuaJIT (libs/lua). Its errors are longjmps.
file(GLOB LUA_SOURCES "${LIBS}/lua/lua-5.2.4/src/*.c")
add_library(surge_lua STATIC ${LUA_SOURCES} "${LIBS}/lua/luabitop-1.0.4/bit.c" "${LIBS}/lua/surge-lua-openlibs.c")
target_include_directories(surge_lua PUBLIC "${LIBS}/lua/lua-5.2.4/src")
target_compile_definitions(surge_lua PUBLIC LUA_COMPAT_ALL HAS_LUA=1)
if(EMSCRIPTEN)
    target_compile_options(surge_lua PRIVATE -sSUPPORT_LONGJMP=wasm)
    target_link_options(surge_lua PUBLIC -sSUPPORT_LONGJMP=wasm)
else()
    target_compile_options(surge_lua PRIVATE "SHELL:-mllvm -wasm-enable-sjlj")
    target_compile_definitions(surge_lua PRIVATE L_tmpnam=32 _WASI_EMULATED_PROCESS_CLOCKS)
    target_link_libraries(surge_lua PUBLIC setjmp wasi-emulated-process-clocks)
endif()

# Reading a line is from a gist without a licence in the original: wclap/shim/getline.h does it here, in a copy of the library
set(TUNINGS "${CMAKE_CURRENT_BINARY_DIR}/tuning-library")
foreach(header Tunings.h TuningsConcepts.h TuningsImpl.h)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LIBS}/tuning-library/include/${header}")
    file(READ "${LIBS}/tuning-library/include/${header}" text)
    if(header STREQUAL "TuningsImpl.h")
        string(REPLACE "#include <math.h>\n" "#include <math.h>\n#include \"getline.h\"\n" text "${text}")
        string(REPLACE "// Thank you to: https://gist.github.com/josephwb/df09e3a71679461fc104\ninline std::istream &getlineEndingIndependent(std::istream &is, std::string &t)\n{"
            "#if 0\n{" text "${text}")
        string(REPLACE "inline double locale_atof(" "#endif\ninline double locale_atof(" text "${text}")
        if(NOT text MATCHES "getline\\.h.*#if 0.*#endif" OR text MATCHES "gist")
            message(FATAL_ERROR "tuning-library is not the version this expects")
        endif()
    endif()
    file(CONFIGURE OUTPUT "${TUNINGS}/${header}" CONTENT "${text}" @ONLY)
endforeach()

file(GLOB ZSTD_SOURCES "${LIBS}/zstd/lib/common/*.c" "${LIBS}/zstd/lib/compress/*.c" "${LIBS}/zstd/lib/decompress/*.c")
add_library(surge_support STATIC ${ZSTD_SOURCES}
    plugininfra_wclap.cpp
    "${LIBS}/binn/binn.c" "${LIBS}/sqlite-3.23.3/sqlite3.c" "${LIBS}/pffft/pffft.c" "${LIBS}/pffft/fft_convolve.cpp"
    "${LIBS}/sst/sst-plugininfra/libs/strnatcmp/strnatcmp.cpp"
    "${LIBS}/sst/sst-plugininfra/libs/tinyxml/src/tinystr.cpp"
    "${LIBS}/sst/sst-plugininfra/libs/tinyxml/src/tinyxml.cpp"
    "${LIBS}/sst/sst-plugininfra/libs/tinyxml/src/tinyxmlerror.cpp"
    "${LIBS}/sst/sst-plugininfra/libs/tinyxml/src/tinyxmlparser.cpp"
    "${LIBS}/r8brain-free-src/r8bbase.cpp" "${LIBS}/fmt/src/format.cc" "${GENERATED}/LuaSources.cpp")
target_include_directories(surge_support PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/shim" "${GENERATED}/include"
    "${LIBS}/sst/sst-cpputils/include" "${LIBS}/sst/sst-basic-blocks/include" "${LIBS}/sst/sst-filters/include"
    "${LIBS}/sst/sst-filters/include-extras" "${LIBS}/sst/sst-waveshapers/include" "${LIBS}/sst/sst-effects/include"
    "${LIBS}/sst/sst-plugininfra/include" "${LIBS}/sst/sst-plugininfra/libs/tinyxml/include"
    "${LIBS}/sst/sst-plugininfra/libs/strnatcmp" "${LIBS}/simde" "${LIBS}/fmt/include" "${LIBS}/binn/include"
    "${LIBS}/sqlite-3.23.3" "${LIBS}/zstd/lib"
    "${LIBS}/r8brain-free-src" "${LIBS}/pffft" # this order: both have a pffft.h, LuaSupport.h wants the first
    "${TUNINGS}" "${LIBS}/PEGTL/include"
    PRIVATE "${LIBS}/binn/include/binn" "${LIBS}/sst/sst-plugininfra/libs/tinyxml/include/tinyxml")
target_compile_definitions(surge_support PUBLIC TIXML_USE_STL=1
    SIMDE_FLOAT16_API=1 # portable: simde picks _Float16 for WASI, which clang doesn't have there
    PRIVATE SQLITE_THREADSAFE=0 SQLITE_OMIT_LOAD_EXTENSION=1 ZSTD_DISABLE_ASM=1 ZSTD_MULTITHREAD=0
    $<$<NOT:$<BOOL:${EMSCRIPTEN}>>:SQLITE_OS_OTHER=1>) # the module has no database, see module.cpp

# ----------------------------------------------------------------------------------------------------------------------
# surge-common, the source list as upstream builds it

file(READ "${SRC}/common/CMakeLists.txt" COMMON_CMAKE)
string(REGEX MATCH "add_library\\(\\\${PROJECT_NAME}[^)]*\\)" COMMON_BLOCK "${COMMON_CMAKE}")
string(REGEX MATCHALL "[A-Za-z0-9_/]+\\.cpp" COMMON_FILES "${COMMON_BLOCK}")
list(REMOVE_ITEM COMMON_FILES version.cpp) # version.cpp.in
list(TRANSFORM COMMON_FILES PREPEND "${SRC}/common/")

add_library(surge_engine OBJECT ${COMMON_FILES} "${GENERATED}/version.cpp"
    "${SRC}/surge-xt/SurgeSynthProcessor.cpp" "${SRC}/surge-xt/osc/OpenSoundControl.cpp"
    "${CIRCUIT_FORGE_JUCE}/modules/juce_osc/juce_osc.cpp")
# The Linux branches for paths, plugininfra_wclap.cpp says where they point. Not where JUCE is included: it looks at LINUX
set_source_files_properties(${COMMON_FILES} PROPERTIES COMPILE_DEFINITIONS LINUX=1)
target_include_directories(surge_engine PUBLIC "${CMAKE_CURRENT_LIST_DIR}"
    "${SRC}/common" "${SRC}/common/dsp" "${SRC}/common/dsp/effects" "${SRC}/common/dsp/filters"
    "${SRC}/common/dsp/modulators" "${SRC}/common/dsp/oscillators" "${SRC}/common/dsp/utilities"
    "${SRC}/common/dsp/vembertech" "${SRC}/platform" "${SRC}/surge-xt" "${SRC}/surge-xt/gui" "${SRC}/surge-xt/osc")
target_compile_definitions(surge_engine PUBLIC
    SURGE_COMPILE_BLOCK_SIZE=32 SURGE_SKIP_ODDSOUND_MTS=1 SST_SIMD_OMIT_NATIVE_ALIASES=1 SST_EFFECTS_EURORACK=1
    SURGE_XT_1X_WST=1 JUCE_STRICT_REFCOUNTEDPOINTER=1 BUILD_IS_RELEASE=1 JUCE_MODULE_AVAILABLE_juce_osc=1
    SURGE_STOCK_JUCE=1
    $<IF:$<STREQUAL:${CIRCUIT_FORGE_VARIANT},editor>,SURGE_NO_THREADS=1,SURGE_HEADLESS=1>)
target_link_libraries(surge_engine PUBLIC circuit_forge_juce surge_support surge_lua airwindows eurorack
    surge::common-binary)

# ----------------------------------------------------------------------------------------------------------------------

if(CIRCUIT_FORGE_VARIANT STREQUAL "editor")
    file(GLOB EMBEDDED "${ROOT}/resources/classic-skin-svgs/*.svg" "${ROOT}/resources/fonts/Lato*ttf")
    circuit_forge_binary_data(XT_BINARY SurgeXTBinary ${EMBEDDED}
        "${ROOT}/resources/fonts/IndieFlower.ttf" "${ROOT}/resources/fonts/FiraMono-Regular.ttf"
        "${ROOT}/resources/surge-xt/memory-skin.xml" "${ROOT}/resources/surge-xt/wtfile_icon.svg"
        "${ROOT}/resources/surge-xt/wtscript_icon.svg")
    set(FONTS "${CIRCUIT_FORGE}/.toolchains/fonts")
    circuit_forge_binary_data(WEB_FONTS WebFonts "${FONTS}/DejaVuSans.ttf" "${FONTS}/DejaVuSans-Bold.ttf")

    file(READ "${SRC}/surge-xt/CMakeLists.txt" XT_CMAKE)
    string(REGEX MATCH "target_sources\\(\\$\\{PROJECT_NAME\\} PRIVATE[^)]*\\)" XT_BLOCK "${XT_CMAKE}")
    string(REGEX MATCHALL "[A-Za-z0-9_/]+\\.cpp" XT_FILES "${XT_BLOCK}")
    list(REMOVE_ITEM XT_FILES SurgeSynthProcessor.cpp osc/OpenSoundControl.cpp SurgeCLAPPresetDiscovery.cpp)
    list(TRANSFORM XT_FILES PREPEND "${SRC}/surge-xt/")

    add_executable(surge_editor editor.cpp ${XT_FILES} ${XT_BINARY} ${WEB_FONTS})
    target_include_directories(surge_editor PRIVATE "${GENERATED}")
    target_link_libraries(surge_editor PRIVATE surge_engine)
    circuit_forge_editor(surge_editor BUNDLE "${BUNDLE}" PAGE "${CMAKE_CURRENT_LIST_DIR}/index.html")

    # The factory data: files of the bundle that load when the editor first reads them (webclap-ui-worker.js)
    add_custom_command(TARGET surge_editor POST_BUILD
        COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/factory.py" "${ROOT}/resources/data" "${BUNDLE}/ui/factory"
            $<$<BOOL:${SURGE_WCLAP_THIRD_PARTY}>:--third-party> VERBATIM COMMAND_EXPAND_LISTS)
else()
    add_executable(surge_module module.cpp "${CIRCUIT_FORGE}/modules/wclap_juce/plugin.cpp")
    target_link_libraries(surge_module PRIVATE surge_engine)
    circuit_forge_module(surge_module BUNDLE "${BUNDLE}")
    add_custom_command(TARGET surge_module POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy "${ROOT}/LICENSE" "${BUNDLE}/LICENSE" VERBATIM)
endif()
