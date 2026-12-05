cmake_minimum_required(VERSION 3.20)
project(fbtop CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# A plain `cmake -B build` used to produce an unoptimized binary with the
# vendored toml++ assertions live (a config typo could abort the daemon) and
# _FORTIFY_SOURCE inert. Default to Release unless a type was asked for.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  message(STATUS "fbtop: no CMAKE_BUILD_TYPE given, using Release")
endif()
add_compile_options(-Wall -Wextra)
# Exploit-mitigation hardening for a long-running root process: the set Fedora
# and RHEL build their own packages with. Flags the compiler or target does not
# know are skipped rather than failing the build (-fcf-protection is x86 only).
include(CheckCXXCompilerFlag)
add_compile_options(-fstack-protector-strong -fPIE -Wformat -Werror=format-security)
foreach(_flag -fstack-clash-protection -fcf-protection)
  string(MAKE_C_IDENTIFIER "HAVE${_flag}" _var)
  check_cxx_compiler_flag(${_flag} ${_var})
  if(${_var})
    add_compile_options(${_flag})
  endif()
endforeach()
# Bounds-checked operator[], front(), back() and friends in libstdc++: a latent
# out-of-range index aborts instead of silently corrupting a root process.
add_compile_definitions(_GLIBCXX_ASSERTIONS)
add_link_options(-pie -Wl,-z,relro,-z,now,-z,noexecstack)
# FORTIFY level 3 needs GCC 12 or Clang 9; older compilers (GCC 11 on Rocky 9)
# warn on it and fall back to 2, so ask for 2 there. Undefine first: some
# toolchains predefine level 2 and would warn about the redefinition.
if((CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
   OR (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 9))
  set(FBTOP_FORTIFY_LEVEL 3)
else()
  set(FBTOP_FORTIFY_LEVEL 2)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DRM REQUIRED IMPORTED_TARGET libdrm)
pkg_check_modules(INPUT REQUIRED IMPORTED_TARGET libinput)
pkg_check_modules(UDEV REQUIRED IMPORTED_TARGET libudev)
pkg_check_modules(FT REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(XKB REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
find_library(PAM_LIB pam REQUIRED)
find_package(Threads REQUIRED)
# Terminal widget needs libtsm. Fedora's 4.4.2 has a resize/scrollback
# heap-overflow (fixed in 4.6.0) and Rocky 9 has no libtsm package, so we build
# 4.6.0 to /usr/local (packaging/build-libtsm.sh) and prefer it here, rpath'ing
# so the binary always loads the bundled 4.6.0 over any system copy. Without any
# libtsm, the "terminal" type is unavailable and its config is skipped.
#
# The version floor is REQUIRED, not cosmetic: a distro that ships libtsm 4.4.2
# would otherwise satisfy a bare `libtsm` check and silently build the terminal
# against the heap-overflow copy. Pinning >=4.6.0 makes such a system fall back
# to "terminal disabled" until build-libtsm.sh provides a good copy.
# Cover the Debian/Ubuntu multiarch prefix too (/usr/local/lib/<triple>/pkgconfig);
# lib64 is the Fedora/RHEL convention.
if(DEFINED CMAKE_LIBRARY_ARCHITECTURE)
  set(_tsm_ma "/usr/local/lib/${CMAKE_LIBRARY_ARCHITECTURE}/pkgconfig:")
endif()
set(ENV{PKG_CONFIG_PATH} "${_tsm_ma}/usr/local/lib64/pkgconfig:/usr/local/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
pkg_check_modules(TSM IMPORTED_TARGET libtsm>=4.6.0)

set(FBTOP_SOURCES
  src/main.cpp
  src/config/Config.cpp
  src/config/Toml.cpp
  src/display/DrmOutput.cpp
  src/display/Vt.cpp
  src/input/Input.cpp
  src/render/Canvas.cpp
  src/render/Text.cpp
  src/security/PamAuth.cpp
  src/security/Signals.cpp
  src/ui/Shell.cpp
  src/widgets/ExecSource.cpp
  src/widgets/SensorsSource.cpp
  src/widgets/Widgets.cpp
)
if(TSM_FOUND)
  list(APPEND FBTOP_SOURCES src/widgets/Terminal.cpp)
endif()

add_executable(fbtop ${FBTOP_SOURCES})
target_include_directories(fbtop PRIVATE src vendor)
# _FORTIFY_SOURCE needs optimization, so only for non-Debug configs.
target_compile_options(fbtop PRIVATE
  $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=${FBTOP_FORTIFY_LEVEL}>)
# The headless resize/typing self-test grants the unlock without PAM, so it is
# compiled in only on request (a debug/ASan build), never in a normal binary.
option(FBTOP_SELFTEST "Build the env-gated headless self-test (bypasses PAM)" OFF)
if(FBTOP_SELFTEST)
  target_compile_definitions(fbtop PRIVATE FBTOP_SELFTEST)
  message(WARNING "fbtop: FBTOP_SELFTEST is on; this binary can bypass the unlock gate")
endif()
target_link_libraries(fbtop PRIVATE PkgConfig::DRM PkgConfig::INPUT
                                    PkgConfig::UDEV PkgConfig::FT
                                    PkgConfig::XKB PkgConfig::SYSTEMD
                                    ${PAM_LIB} Threads::Threads)
if(TSM_FOUND)
  target_link_libraries(fbtop PRIVATE PkgConfig::TSM)
  target_compile_definitions(fbtop PRIVATE FBTOP_HAVE_LIBTSM)
  # rpath to wherever pkg-config found libtsm, /usr/local/lib64 on Fedora/RHEL,
  # /usr/local/lib/<triple> on Debian/Ubuntu multiarch, /usr/local/lib on Arch.
  # Hardcoding lib64 built fine everywhere but left the binary unable to load
  # libtsm at runtime off RHEL. TSM_LIBRARY_DIRS is empty when the
  # lib is already on the default loader path, in which case no rpath is needed.
  if(TSM_LIBRARY_DIRS)
    set_target_properties(fbtop PROPERTIES BUILD_RPATH "${TSM_LIBRARY_DIRS}"
                                           INSTALL_RPATH "${TSM_LIBRARY_DIRS}")
  endif()
  message(STATUS "fbtop: libtsm ${TSM_VERSION}, terminal widget enabled")
else()
  message(STATUS "fbtop: libtsm not found, terminal widget disabled "
                 "(run packaging/build-libtsm.sh)")
endif()

# Unit tests for the pure parsing helpers (src/util/Parse.h). No framework dep;
# run with `ctest --test-dir build` or `./build/fbtop_tests`.
option(BUILD_TESTING "Build unit tests" ON)
if(BUILD_TESTING)
  enable_testing()
  add_executable(fbtop_tests tests/test_parse.cpp src/config/Toml.cpp)
  target_include_directories(fbtop_tests PRIVATE src vendor)
  add_test(NAME parse COMMAND fbtop_tests)
endif()
