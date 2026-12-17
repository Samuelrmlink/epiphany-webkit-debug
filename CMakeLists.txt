cmake_minimum_required(VERSION 3.16)
project(epiphany-webkit-debug VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

option(EWD_ASAN "Build with AddressSanitizer" OFF)
if(EWD_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  glib-2.0>=2.64 gio-2.0>=2.64 gio-unix-2.0 json-glib-1.0>=1.4)
pkg_check_modules(SOUP3 QUIET IMPORTED_TARGET libsoup-3.0>=3.0)
if(SOUP3_FOUND)
  set(SOUP_TARGET PkgConfig::SOUP3)
  set(EWD_HAVE_LIBSOUP3 1)
  message(STATUS "Using libsoup-3.0 (${SOUP3_VERSION})")
else()
  pkg_check_modules(SOUP2 REQUIRED IMPORTED_TARGET libsoup-2.4>=2.58)
  set(SOUP_TARGET PkgConfig::SOUP2)
  set(EWD_HAVE_LIBSOUP3 0)
  message(STATUS "Using libsoup-2.4 (${SOUP2_VERSION})")
endif()
find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)

# Web UI compiled into the binary as a GResource (fully offline).
set(WEB_FILES
  ${CMAKE_SOURCE_DIR}/web/index.html
  ${CMAKE_SOURCE_DIR}/web/app.js
  ${CMAKE_SOURCE_DIR}/web/style.css
  ${CMAKE_SOURCE_DIR}/web/vendor/uPlot.iife.min.js
  ${CMAKE_SOURCE_DIR}/web/vendor/uPlot.min.css)
set(RES_C ${CMAKE_BINARY_DIR}/ewd-resources.c)
add_custom_command(
  OUTPUT ${RES_C}
  COMMAND ${GLIB_COMPILE_RESOURCES} --generate-source --target=${RES_C}
          --sourcedir=${CMAKE_SOURCE_DIR}/web ${CMAKE_SOURCE_DIR}/web/ewd.gresource.xml
  DEPENDS ${CMAKE_SOURCE_DIR}/web/ewd.gresource.xml ${WEB_FILES}
  VERBATIM)

add_library(ewdcore STATIC
  src/util.c src/config.c src/wire.c src/device.c src/target.c
  src/devmgr.c src/sessions.c src/store.c src/web.c)
target_include_directories(ewdcore PUBLIC src)
target_link_libraries(ewdcore PUBLIC PkgConfig::DEPS ${SOUP_TARGET} m)
target_compile_definitions(ewdcore PUBLIC EWD_VERSION="${PROJECT_VERSION}" EWD_HAVE_LIBSOUP3=${EWD_HAVE_LIBSOUP3})

add_executable(epiphany-webkit-debug src/main.c ${RES_C})
target_link_libraries(epiphany-webkit-debug PRIVATE ewdcore)

add_executable(mock_device tests/mock_device.c src/wire.c)
target_include_directories(mock_device PRIVATE src)
target_link_libraries(mock_device PRIVATE PkgConfig::DEPS m)

enable_testing()
add_executable(test_core tests/test_core.c)
target_link_libraries(test_core PRIVATE ewdcore)
add_test(NAME core COMMAND test_core)

# ---- install ----------------------------------------------------------------
# System integration files go under /etc for local installs (e.g. /usr/local),
# or /usr/lib for system package installs (CMAKE_INSTALL_PREFIX=/usr).
set(EWD_SYSCONFDIR /etc CACHE PATH "Directory for config files")
set(CMAKE_INSTALL_FULL_SYSCONFDIR ${EWD_SYSCONFDIR})

if(CMAKE_INSTALL_PREFIX STREQUAL "/usr")
  set(_default_systemd_unitdir /usr/lib/systemd/system)
  set(_default_sysusersdir /usr/lib/sysusers.d)
else()
  set(_default_systemd_unitdir ${EWD_SYSCONFDIR}/systemd/system)
  set(_default_sysusersdir ${EWD_SYSCONFDIR}/sysusers.d)
endif()
if(EXISTS /etc/rc.d/init.d)
  set(_default_initdir ${EWD_SYSCONFDIR}/rc.d/init.d)
else()
  set(_default_initdir ${EWD_SYSCONFDIR}/init.d)
endif()

set(EWD_SYSTEMD_UNITDIR "${_default_systemd_unitdir}" CACHE PATH "Directory for systemd unit files")
set(EWD_SYSUSERSDIR "${_default_sysusersdir}" CACHE PATH "Directory for systemd-sysusers config")
set(EWD_INITDIR "${_default_initdir}" CACHE PATH "Directory for SysV init script")

configure_file(dist/epiphany-webkit-debug.service.in ${CMAKE_BINARY_DIR}/epiphany-webkit-debug.service @ONLY)
configure_file(dist/epiphany-webkit-debug.init.in ${CMAKE_BINARY_DIR}/epiphany-webkit-debug.init @ONLY)

install(TARGETS epiphany-webkit-debug DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${CMAKE_BINARY_DIR}/epiphany-webkit-debug.service DESTINATION ${EWD_SYSTEMD_UNITDIR})
install(FILES dist/epiphany-webkit-debug.sysusers DESTINATION ${EWD_SYSUSERSDIR} RENAME epiphany-webkit-debug.conf)
install(PROGRAMS ${CMAKE_BINARY_DIR}/epiphany-webkit-debug.init DESTINATION ${EWD_INITDIR} RENAME epiphany-webkit-debug)
install(FILES dist/epiphany-webkit-debug.conf DESTINATION ${CMAKE_INSTALL_DOCDIR} RENAME epiphany-webkit-debug.conf.example)
install(FILES README.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
# Never overwrite an existing config on reinstall.
install(CODE "
  set(_dst \"\$ENV{DESTDIR}${EWD_SYSCONFDIR}/epiphany-webkit-debug/epiphany-webkit-debug.conf\")
  if(NOT EXISTS \"\${_dst}\")
    file(INSTALL \"${CMAKE_SOURCE_DIR}/dist/epiphany-webkit-debug.conf\" DESTINATION \"${EWD_SYSCONFDIR}/epiphany-webkit-debug\")
  else()
    message(STATUS \"Keeping existing: \${_dst}\")
  endif()")

# ---- Debian package (cpack -G DEB) ------------------------------------------
set(CPACK_PACKAGE_NAME "epiphany-webkit-debug")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_CONTACT "epiphany-webkit-debug maintainers <noreply@localhost>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "WebKit remote-inspector monitor daemon")
set(CPACK_PACKAGE_DESCRIPTION
  "Attaches to WebKit (WebKitGTK/WPE) remote inspector servers, records memory, CPU, GC, latency and WebSocket activity per session to NDJSON files, and serves a live web UI.")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "devel")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
  "${CMAKE_SOURCE_DIR}/dist/deb/conffiles;${CMAKE_SOURCE_DIR}/dist/deb/postinst;${CMAKE_SOURCE_DIR}/dist/deb/prerm;${CMAKE_SOURCE_DIR}/dist/deb/postrm")
include(CPack)
