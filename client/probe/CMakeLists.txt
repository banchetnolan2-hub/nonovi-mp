# nonovi-probe : plugin VISE de test réseau (Windows x64, Visual Studio 2022).
cmake_minimum_required(VERSION 3.24)
project(NonoviProbe LANGUAGES CXX)

include(FetchContent)
# En-têtes du SDK VISE, figés sur la version installée chez les joueurs (0.9.0).
# Un SDK plus récent déclarerait une ABI que VISE 0.9.0 refuserait.
FetchContent_Declare(vise_sdk
    GIT_REPOSITORY https://github.com/letilav0/VISE.git
    GIT_TAG 67ddc83d2fb10d6a43e71c4c5e5bd8ace34ad308 # v0.9.0
    GIT_SHALLOW FALSE
    SOURCE_SUBDIR sdk/none) # en-têtes seulement : on ne construit rien du dépôt VISE
FetchContent_MakeAvailable(vise_sdk)

add_library(nonovi_probe MODULE src/probe.cpp)
target_include_directories(nonovi_probe PRIVATE "${vise_sdk_SOURCE_DIR}/sdk/include")
target_compile_features(nonovi_probe PRIVATE cxx_std_20)
target_link_libraries(nonovi_probe PRIVATE ws2_32)
set_target_properties(nonovi_probe PROPERTIES
    OUTPUT_NAME "nonovi-probe"
    PREFIX ""
    SUFFIX ".asi"
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>") # pas de dépendance aux DLL d'exécution
if(MSVC)
    target_compile_options(nonovi_probe PRIVATE /W4 /WX /permissive- /utf-8)
else()
    target_compile_options(nonovi_probe PRIVATE -Wall -Wextra -Werror)
    target_link_options(nonovi_probe PRIVATE -static)
endif()
