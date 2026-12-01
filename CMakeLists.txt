cmake_minimum_required(VERSION 3.15)
project(bnuuy_audio LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(WIN32)
    set(SOURCE_FILES
        native/addon.cpp
        native/wasapi_engine.cpp)
else()
    set(SOURCE_FILES
        native/addon.cpp
        native/pipewire_engine.cpp)
endif()

# node-addon-api (header-only C++ wrapper around N-API). Resolve its include dir
# via the npm package from the build directory.
execute_process(COMMAND node -p "require('node-addon-api').include"
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE NODE_ADDON_API_DIR
    OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REPLACE "\"" "" NODE_ADDON_API_DIR ${NODE_ADDON_API_DIR})

add_library(${PROJECT_NAME} SHARED ${SOURCE_FILES} ${CMAKE_JS_SRC})
set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX ".node")

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_JS_INC}       # Node.js headers (provided by cmake-js)
    ${NODE_ADDON_API_DIR}
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    NAPI_VERSION=8
    NAPI_CPP_EXCEPTIONS    # node-addon-api throws Napi::Error -> JS exceptions
)

# Link the Node import library (node.lib on Windows; empty/no-op on Unix, where the
# napi_* symbols are resolved from the node executable at load time).
target_link_libraries(${PROJECT_NAME} PRIVATE ${CMAKE_JS_LIB})

if(WIN32)
    # WASAPI process loopback: ActivateAudioInterfaceAsync comes from mmdevapi.lib,
    # COM helpers from ole32.lib. All headers ship in the Windows SDK (no pkg-config).
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX)
    target_link_libraries(${PROJECT_NAME} PRIVATE ole32 mmdevapi)
else()
    # PipeWire (libpipewire-0.3 + libspa-0.2 via pkg-config)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::PIPEWIRE)
endif()
