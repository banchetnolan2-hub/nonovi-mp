# nonovi-client : plugin VISE du client NonoVI (Windows x64).
#
# Construit d'abord la bibliothèque Rust nonovi-client-ffi (cargo, à installer
# depuis https://rustup.rs), puis le plugin C++ qui la lie statiquement :
# un seul fichier nonovi-client.asi, sans DLL à côté.
cmake_minimum_required(VERSION 3.24)
project(NonoviClient LANGUAGES CXX)

include(FetchContent)
# En-têtes du SDK VISE, figés sur la version installée chez les joueurs (0.9.0).
# Un SDK plus récent déclarerait une ABI que VISE 0.9.0 refuserait.
FetchContent_Declare(vise_sdk
    GIT_REPOSITORY https://github.com/letilav0/VISE.git
    GIT_TAG 67ddc83d2fb10d6a43e71c4c5e5bd8ace34ad308 # v0.9.0
    GIT_SHALLOW FALSE
    SOURCE_SUBDIR sdk/none) # en-têtes seulement : on ne construit rien du dépôt VISE
FetchContent_MakeAvailable(vise_sdk)

# ---- bibliothèque Rust ----------------------------------------------------------
set(NONOVI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(CARGO_TARGET_DIR "${CMAKE_BINARY_DIR}/cargo")
if(MSVC)
    set(RUST_TARGET x86_64-pc-windows-msvc)
    set(RUST_LIB "${CARGO_TARGET_DIR}/${RUST_TARGET}/release/nonovi_client_ffi.lib")
    set(RUST_SYSTEM_LIBS ws2_32 userenv ntdll bcrypt advapi32 kernel32)
else()
    set(RUST_TARGET x86_64-pc-windows-gnu)
    set(RUST_LIB "${CARGO_TARGET_DIR}/${RUST_TARGET}/release/libnonovi_client_ffi.a")
    set(RUST_SYSTEM_LIBS ws2_32 userenv ntdll bcrypt advapi32 kernel32 synchronization)
endif()
find_program(CARGO cargo HINTS "$ENV{USERPROFILE}/.cargo/bin" "$ENV{HOME}/.cargo/bin" REQUIRED)
file(GLOB_RECURSE RUST_SOURCES CONFIGURE_DEPENDS
    "${NONOVI_ROOT}/crates/*.rs" "${NONOVI_ROOT}/crates/*/Cargo.toml")
add_custom_command(
    OUTPUT "${RUST_LIB}"
    COMMAND "${CARGO}" build --release --locked -p nonovi-client-ffi
            --target ${RUST_TARGET} --target-dir "${CARGO_TARGET_DIR}"
    WORKING_DIRECTORY "${NONOVI_ROOT}"
    DEPENDS ${RUST_SOURCES} "${NONOVI_ROOT}/Cargo.lock"
    COMMENT "cargo : bibliothèque nonovi-client-ffi (${RUST_TARGET})"
    VERBATIM)
add_custom_target(nonovi_client_rust DEPENDS "${RUST_LIB}")
add_library(nonovi_client_ffi STATIC IMPORTED)
set_target_properties(nonovi_client_ffi PROPERTIES
    IMPORTED_LOCATION "${RUST_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${NONOVI_ROOT}/crates/client-ffi/include")
add_dependencies(nonovi_client_ffi nonovi_client_rust)

# ---- plugin ---------------------------------------------------------------------
add_library(nonovi_client MODULE src/plugin.cpp src/sync.cpp src/host_world.cpp
    src/play.cpp src/travel.cpp src/outfit.cpp src/weapons.cpp src/social.cpp src/wardrobe.cpp src/vehicle_look.cpp
    src/actions.cpp src/vehicle_damage.cpp src/police.cpp src/audit.cpp)
target_include_directories(nonovi_client PRIVATE "${vise_sdk_SOURCE_DIR}/sdk/include")
target_compile_features(nonovi_client PRIVATE cxx_std_20)
target_link_libraries(nonovi_client PRIVATE nonovi_client_ffi ${RUST_SYSTEM_LIBS})
set_target_properties(nonovi_client PROPERTIES
    OUTPUT_NAME "nonovi-client"
    PREFIX ""
    SUFFIX ".asi"
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>") # pas de dépendance aux DLL d'exécution
if(MSVC)
    target_compile_options(nonovi_client PRIVATE /W4 /WX /permissive- /utf-8)
else()
    target_compile_options(nonovi_client PRIVATE -Wall -Wextra -Werror)
    target_link_options(nonovi_client PRIVATE -static -s)
endif()
