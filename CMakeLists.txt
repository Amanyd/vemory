cmake_minimum_required(VERSION 3.20)
project(vemory VERSION 1.0.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# --- DETECT PLATFORM ----------------------------------------------------------
if(WIN32)
    set(VEMORY_PLATFORM "windows")
    set(VEMORY_ARCH "x64")
    set(ORT_OS "win")
    set(ORT_ARCH "x64")
    set(ORT_EXT "dll")
    set(ORT_LIB_PREFIX "")
elseif(APPLE)
    set(VEMORY_PLATFORM "macos")
    set(ORT_OS "osx")
    set(ORT_ARCH "universal2")
    set(ORT_EXT "dylib")
    set(ORT_LIB_PREFIX "lib")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64")
        set(VEMORY_ARCH "arm64")
    else()
        set(VEMORY_ARCH "x64")
    endif()
else()
    set(VEMORY_PLATFORM "linux")
    set(ORT_OS "linux")
    set(ORT_EXT "so")
    set(ORT_LIB_PREFIX "lib")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(VEMORY_ARCH "arm64")
        set(ORT_ARCH "aarch64")
    else()
        set(VEMORY_ARCH "x64")
        set(ORT_ARCH "x64")
    endif()
endif()

# --- COMPILER FLAGS -----------------------------------------------------------
if(MSVC)
    add_compile_options(/O2 /MP /GL /EHsc)
    add_link_options(/LTCG)
    # AVX2 only if supported
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("/arch:AVX2" MSVC_HAS_AVX2)
    if(MSVC_HAS_AVX2)
        add_compile_options(/arch:AVX2)
    endif()
else()
    add_compile_options(
        -O3
        -flto
        -ffast-math
        -funroll-loops
        -fvisibility=hidden
        -Wno-stringop-overflow
    )
    add_link_options(-flto)
    
    # Strip on non-Apple (Apple uses separate strip)
    if(NOT APPLE)
        add_link_options(-s)
    endif()
    
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-march=native" HAS_MARCH_NATIVE)
    if(HAS_MARCH_NATIVE)
        add_compile_options(-march=native)
    else()
        check_cxx_compiler_flag("-mavx2" HAS_AVX2)
        if(HAS_AVX2)
            add_compile_options(-mavx2 -mfma)
        endif()
    endif()
    
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-fno-rtti)
    endif()
endif()

# --- AUTO-DOWNLOAD MODEL & VOCAB ----------------------------------------------
set(MODEL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/models")
set(MODEL_FILE "${MODEL_DIR}/all-MiniLM-L6-v2.onnx")
set(VOCAB_FILE "${MODEL_DIR}/vocab.txt")

file(MAKE_DIRECTORY ${MODEL_DIR})

if(NOT EXISTS ${MODEL_FILE})
    message(STATUS "Downloading model: all-MiniLM-L6-v2.onnx (this may take a moment)...")
    file(DOWNLOAD
        "https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2/resolve/main/onnx/model.onnx"
        ${MODEL_FILE}
        SHOW_PROGRESS
        STATUS DL_STATUS
    )
    list(GET DL_STATUS 0 DL_CODE)
    if(NOT DL_CODE EQUAL 0)
        message(WARNING "Failed to download model. You can manually place it at: ${MODEL_FILE}")
    endif()
endif()

if(NOT EXISTS ${VOCAB_FILE})
    message(STATUS "Downloading vocab.txt...")
    file(DOWNLOAD
        "https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2/resolve/main/vocab.txt"
        ${VOCAB_FILE}
        SHOW_PROGRESS
        STATUS DL_STATUS
    )
    list(GET DL_STATUS 0 DL_CODE)
    if(NOT DL_CODE EQUAL 0)
        message(WARNING "Failed to download vocab. You can manually place it at: ${VOCAB_FILE}")
    endif()
endif()

find_package(OpenSSL REQUIRED)
find_package(simdjson CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

# --- ONNX RUNTIME: Try system first, download if not found -------------------
find_library(ONNXRUNTIME_LIB onnxruntime)
find_path(ONNXRUNTIME_INCLUDE onnxruntime_cxx_api.h PATH_SUFFIXES onnxruntime)

if(ONNXRUNTIME_LIB AND ONNXRUNTIME_INCLUDE)
    message(STATUS "Using system ONNX Runtime: ${ONNXRUNTIME_LIB}")
    set(USE_SYSTEM_ORT TRUE)
else()
    message(STATUS "System ONNX Runtime not found, downloading...")
    
    set(ORT_VERSION "1.17.1")
    if(WIN32)
        set(ORT_BASE "onnxruntime-${ORT_OS}-${ORT_ARCH}-${ORT_VERSION}")
        set(ORT_URL "https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/${ORT_BASE}.zip")
    else()
        set(ORT_BASE "onnxruntime-${ORT_OS}-${ORT_ARCH}-${ORT_VERSION}")
        set(ORT_URL "https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/${ORT_BASE}.tgz")
    endif()
    
    set(ORT_DIR "${CMAKE_CURRENT_BINARY_DIR}/onnxruntime")
    
    if(NOT EXISTS ${ORT_DIR}/lib)
        message(STATUS "Downloading ONNX Runtime ${ORT_VERSION} for ${ORT_OS}-${ORT_ARCH}...")
        file(MAKE_DIRECTORY ${ORT_DIR})
        
        if(WIN32)
            set(ORT_ARCHIVE "${ORT_DIR}/ort.zip")
        else()
            set(ORT_ARCHIVE "${ORT_DIR}/ort.tgz")
        endif()
        
        file(DOWNLOAD ${ORT_URL} ${ORT_ARCHIVE} SHOW_PROGRESS STATUS ORT_STATUS)
        list(GET ORT_STATUS 0 ORT_CODE)
        if(NOT ORT_CODE EQUAL 0)
            message(FATAL_ERROR "Failed to download ONNX Runtime. Install manually or check network.")
        endif()
        
        execute_process(COMMAND ${CMAKE_COMMAND} -E tar xf ${ORT_ARCHIVE} WORKING_DIRECTORY ${ORT_DIR})
        file(GLOB ORT_CONTENTS "${ORT_DIR}/${ORT_BASE}/*")
        file(COPY ${ORT_CONTENTS} DESTINATION ${ORT_DIR})
        file(REMOVE_RECURSE "${ORT_DIR}/${ORT_BASE}" "${ORT_ARCHIVE}")
    endif()
    
    if(WIN32)
        set(ONNXRUNTIME_LIB "${ORT_DIR}/lib/onnxruntime.lib")
        set(ONNXRUNTIME_DLL "${ORT_DIR}/lib/onnxruntime.dll")
    else()
        set(ONNXRUNTIME_LIB "${ORT_DIR}/lib/${ORT_LIB_PREFIX}onnxruntime.${ORT_EXT}")
    endif()
    set(ONNXRUNTIME_INCLUDE "${ORT_DIR}/include")
    set(USE_SYSTEM_ORT FALSE)
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET ON)

FetchContent_Declare(tree-sitter
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter
    GIT_TAG v0.22.6
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(tree-sitter)

add_executable(vemory
    src/main.cpp
    src/database.cpp
    src/embedder.cpp
    src/scanner.cpp
    src/chunker.cpp
    src/utils_hash.cpp
    vendor/sqlite-vec.c
)

macro(add_ts_lang name url tag)
    FetchContent_Declare(ts-${name}
        GIT_REPOSITORY ${url}
        GIT_TAG ${tag}
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(ts-${name})
    
    set(_src ${ts-${name}_SOURCE_DIR}/src)
    target_sources(vemory PRIVATE ${_src}/parser.c)
    
    if(EXISTS ${_src}/scanner.c)
        target_sources(vemory PRIVATE ${_src}/scanner.c)
    elseif(EXISTS ${_src}/scanner.cc)
        target_sources(vemory PRIVATE ${_src}/scanner.cc)
    endif()
    
    target_include_directories(vemory PRIVATE ${_src})
endmacro()

add_ts_lang(cpp https://github.com/tree-sitter/tree-sitter-cpp v0.22.3)
add_ts_lang(go https://github.com/tree-sitter/tree-sitter-go v0.21.0)
add_ts_lang(python https://github.com/tree-sitter/tree-sitter-python v0.21.0)
add_ts_lang(javascript https://github.com/tree-sitter/tree-sitter-javascript v0.21.4)
add_ts_lang(rust https://github.com/tree-sitter/tree-sitter-rust v0.21.2)
add_ts_lang(lua https://github.com/tree-sitter-grammars/tree-sitter-lua v0.1.0)

# TypeScript & TSX share same repo - single fetch
FetchContent_Declare(ts-typescript-repo
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-typescript
    GIT_TAG v0.21.2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(ts-typescript-repo)
target_sources(vemory PRIVATE
    ${ts-typescript-repo_SOURCE_DIR}/typescript/src/parser.c
    ${ts-typescript-repo_SOURCE_DIR}/typescript/src/scanner.c
    ${ts-typescript-repo_SOURCE_DIR}/tsx/src/parser.c
    ${ts-typescript-repo_SOURCE_DIR}/tsx/src/scanner.c
)
target_include_directories(vemory PRIVATE 
    ${ts-typescript-repo_SOURCE_DIR}/typescript/src
    ${ts-typescript-repo_SOURCE_DIR}/tsx/src
)

target_link_libraries(vemory PRIVATE
    tree-sitter
    ${ONNXRUNTIME_LIB}
    OpenSSL::Crypto
    simdjson::simdjson
    unofficial::sqlite3::sqlite3
)

target_include_directories(vemory PRIVATE 
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor
    ${ONNXRUNTIME_INCLUDE}
)

target_compile_definitions(vemory PRIVATE
    SIMDJSON_EXCEPTIONS=0
    $<$<CONFIG:Release>:NDEBUG>
)

# Static linking for portable binaries (Linux only - macOS uses system libs)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(vemory PRIVATE -static-libstdc++ -static-libgcc)
endif()

install(TARGETS vemory RUNTIME DESTINATION bin)
install(DIRECTORY models/ DESTINATION share/vemory/models
    FILES_MATCHING PATTERN "*.onnx" PATTERN "*.txt"
)

# Install downloaded ONNX Runtime libs alongside binary
if(NOT USE_SYSTEM_ORT)
    if(WIN32)
        file(GLOB ORT_DLLS "${ORT_DIR}/lib/*.dll")
        install(FILES ${ORT_DLLS} DESTINATION bin)
    else()
        file(GLOB ORT_LIBS "${ORT_DIR}/lib/${ORT_LIB_PREFIX}onnxruntime*")
        install(FILES ${ORT_LIBS} DESTINATION bin)
    endif()
endif()

# Copy models to build dir for local testing
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/models)
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/models DESTINATION ${CMAKE_CURRENT_BINARY_DIR})
endif()

# Set RPATH for relocatable binary (finds libs next to executable)
if(APPLE)
    set_target_properties(vemory PROPERTIES
        INSTALL_RPATH "@executable_path"
        BUILD_WITH_INSTALL_RPATH ON
    )
elseif(UNIX)
    set_target_properties(vemory PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()

# Windows: Copy DLL to build dir for local testing
if(WIN32 AND NOT USE_SYSTEM_ORT)
    add_custom_command(TARGET vemory POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${ORT_DIR}/lib/onnxruntime.dll"
            $<TARGET_FILE_DIR:vemory>
    )
endif()

message(STATUS "")
message(STATUS "vemory ${PROJECT_VERSION}")
message(STATUS "  Platform: ${VEMORY_PLATFORM}-${VEMORY_ARCH}")
message(STATUS "  Build: ${CMAKE_BUILD_TYPE}")
message(STATUS "  Compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
if(USE_SYSTEM_ORT)
    message(STATUS "  ONNX Runtime: system")
else()
    message(STATUS "  ONNX Runtime: downloaded ${ORT_VERSION}")
endif()
message(STATUS "")
