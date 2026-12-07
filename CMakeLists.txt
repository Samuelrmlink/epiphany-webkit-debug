cmake_minimum_required(VERSION 3.20)
project(garmon VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

option(GARMON_ASAN "Build with AddressSanitizer" OFF)
if(GARMON_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  glib-2.0>=2.68 gio-2.0>=2.68 gio-unix-2.0 libsoup-3.0>=3.0 json-glib-1.0>=1.6)
find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)

# Web UI compiled into the binary as a GResource (fully offline).
set(WEB_FILES
  ${CMAKE_SOURCE_DIR}/web/index.html
  ${CMAKE_SOURCE_DIR}/web/app.js
  ${CMAKE_SOURCE_DIR}/web/style.css
  ${CMAKE_SOURCE_DIR}/web/vendor/uPlot.iife.min.js
  ${CMAKE_SOURCE_DIR}/web/vendor/uPlot.min.css)
set(RES_C ${CMAKE_BINARY_DIR}/garmon-resources.c)
add_custom_command(
  OUTPUT ${RES_C}
  COMMAND ${GLIB_COMPILE_RESOURCES} --generate-source --target=${RES_C}
          --sourcedir=${CMAKE_SOURCE_DIR}/web ${CMAKE_SOURCE_DIR}/web/garmon.gresource.xml
  DEPENDS ${CMAKE_SOURCE_DIR}/web/garmon.gresource.xml ${WEB_FILES}
  VERBATIM)

add_library(garmoncore STATIC
  src/util.c src/config.c src/wire.c src/device.c src/target.c
  src/devmgr.c src/sessions.c src/store.c src/web.c)
target_include_directories(garmoncore PUBLIC src)
target_link_libraries(garmoncore PUBLIC PkgConfig::DEPS m)
target_compile_definitions(garmoncore PUBLIC GARMON_VERSION="${PROJECT_VERSION}")

add_executable(garmon src/main.c ${RES_C})
target_link_libraries(garmon PRIVATE garmoncore)

add_executable(mock_device tests/mock_device.c src/wire.c)
target_include_directories(mock_device PRIVATE src)
target_link_libraries(mock_device PRIVATE PkgConfig::DEPS m)

enable_testing()
add_executable(test_core tests/test_core.c)
target_link_libraries(test_core PRIVATE garmoncore)
add_test(NAME core COMMAND test_core)

# ---- install ----------------------------------------------------------------
# System integration files always go under /etc (daemon-wide, independent of prefix).
set(GARMON_SYSCONFDIR /etc CACHE PATH "Directory for config, unit and init files")
set(CMAKE_INSTALL_FULL_SYSCONFDIR ${GARMON_SYSCONFDIR})
configure_file(dist/garmon.service.in ${CMAKE_BINARY_DIR}/garmon.service @ONLY)
configure_file(dist/garmon.init.in ${CMAKE_BINARY_DIR}/garmon.init @ONLY)

install(TARGETS garmon DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${CMAKE_BINARY_DIR}/garmon.service DESTINATION ${GARMON_SYSCONFDIR}/systemd/system)
install(FILES dist/garmon.sysusers DESTINATION ${GARMON_SYSCONFDIR}/sysusers.d RENAME garmon.conf)
install(PROGRAMS ${CMAKE_BINARY_DIR}/garmon.init DESTINATION ${GARMON_SYSCONFDIR}/rc.d/init.d RENAME garmon)
install(FILES dist/garmon.conf DESTINATION ${CMAKE_INSTALL_DOCDIR} RENAME garmon.conf.example)
install(FILES README.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
# Never overwrite an existing config on reinstall.
install(CODE "
  set(_dst \"\$ENV{DESTDIR}${GARMON_SYSCONFDIR}/garmon/garmon.conf\")
  if(NOT EXISTS \"\${_dst}\")
    file(INSTALL \"${CMAKE_SOURCE_DIR}/dist/garmon.conf\" DESTINATION \"${GARMON_SYSCONFDIR}/garmon\")
  else()
    message(STATUS \"Keeping existing: \${_dst}\")
  endif()")
