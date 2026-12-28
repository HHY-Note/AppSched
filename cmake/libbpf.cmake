# 用官方 Makefile 构建静态库，libelf 和 zlib 由系统提供。
find_package(PkgConfig REQUIRED)
pkg_check_modules(ELF_ZLIB REQUIRED IMPORTED_TARGET libelf zlib)
if(CMAKE_GENERATOR STREQUAL "Unix Makefiles")
    set(libbpf_make "$(MAKE)")
else()
    find_program(libbpf_make NAMES gmake make REQUIRED)
endif()

set(libbpf_source "${PROJECT_SOURCE_DIR}/third_party/libbpf")
set(libbpf_include "${PROJECT_BINARY_DIR}/include")
set(libbpf_archive "${CMAKE_ARCHIVE_OUTPUT_DIRECTORY}/libbpf.a")
file(MAKE_DIRECTORY "${libbpf_include}" "${CMAKE_ARCHIVE_OUTPUT_DIRECTORY}")
file(GLOB_RECURSE libbpf_inputs CONFIGURE_DEPENDS
    "${libbpf_source}/src/*.c" "${libbpf_source}/src/*.h" "${libbpf_source}/include/*.h")

# 上游 Makefile 不跟踪头文件依赖。仅在输入变化时重新构建整库。
add_custom_command(OUTPUT ${libbpf_archive}
    COMMAND ${libbpf_make} -B -C ${libbpf_source}/src
            CC=${CMAKE_C_COMPILER} AR=${CMAKE_AR} BUILD_STATIC_ONLY=1
            OBJDIR=${CMAKE_ARCHIVE_OUTPUT_DIRECTORY}
            STATIC_OBJDIR=${PROJECT_BINARY_DIR}/third_party/libbpf
            INCLUDEDIR=${libbpf_include}
            ${libbpf_archive} install_headers
    DEPENDS ${libbpf_inputs} ${libbpf_source}/src/Makefile
    VERBATIM)
add_custom_target(build_libbpf DEPENDS ${libbpf_archive})

add_library(libbpf STATIC IMPORTED)
set_target_properties(libbpf PROPERTIES
    IMPORTED_LOCATION "${libbpf_archive}"
    INTERFACE_INCLUDE_DIRECTORIES "${libbpf_include}")
target_link_libraries(libbpf INTERFACE PkgConfig::ELF_ZLIB)
add_dependencies(libbpf build_libbpf)
