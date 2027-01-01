cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" PACKAGE_VERSION LIMIT_COUNT 1)
project(FilesystemSFS2 VERSION ${PACKAGE_VERSION} LANGUAGES C)
include(FetchContent)
set(INFILTRATR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INFILTRATR_COMMON_BUILD_SHARED OFF CACHE BOOL "" FORCE)
FetchContent_Declare(infiltratr_common
 GIT_REPOSITORY https://github.com/Infiltrator-Projects/Libraries.git
 GIT_TAG 2ae380271b60df3b68f12fec36ec495ef4c0abb9)
FetchContent_MakeAvailable(infiltratr_common)
set_property(DIRECTORY "${infiltratr_common_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
include(CTest)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_library(sfs2-driver SHARED
    native/filesystems/sfs2/core/sfs2_core.c
    module/sfs2_module.c
    module/sfs2_reader.c)
set_target_properties(sfs2-driver PROPERTIES PREFIX "" OUTPUT_NAME "SFS2" SUFFIX ".so")
target_include_directories(sfs2-driver PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_include_directories(sfs2-driver PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/native/filesystems/sfs2/core"
    "${infiltratr_common_SOURCE_DIR}/include")
target_compile_definitions(sfs2-driver PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(sfs2-driver PRIVATE -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden)
target_link_options(sfs2-driver PRIVATE -Wl,-z,defs
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map")
# One standalone Common V2 ELF. Boot supplies a read-only host at run time.
target_sources(sfs2-driver PRIVATE module/standalone.c)
set_source_files_properties(module/standalone.c PROPERTIES COMPILE_OPTIONS "-fno-lto")
set_target_properties(sfs2-driver PROPERTIES NO_SONAME TRUE)
target_include_directories(sfs2-driver PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
target_compile_options(sfs2-driver PRIVATE -ffunction-sections -fdata-sections -fvisibility=hidden
  -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
# GCC training and sanitizer runs use compiler instrumentation. Never install
# those temporary objects. The final profile-use build must pass the ELF audit.
if("${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_RELEASE} ${CMAKE_SHARED_LINKER_FLAGS}" MATCHES "-f(profile-generate|sanitize)")
  set(IFS_TEST_INSTRUMENTED TRUE)
  target_link_options(sfs2-driver PRIVATE -Wl,-Bsymbolic)
  install(CODE [[message(FATAL_ERROR "Instrumented test output cannot be installed")]])
else()
  target_link_options(sfs2-driver PRIVATE
    -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
    -nostdlib -Wl,-Bsymbolic,-z,defs,-z,noexecstack,-z,relro,-z,now,-z,nopack-relative-relocs,-z,max-page-size=4096 -Wl,--gc-sections)
  add_custom_command(TARGET sfs2-driver POST_BUILD
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check-single-driver.sh" "$<TARGET_FILE:sfs2-driver>"
    VERBATIM)
endif()
if(BUILD_TESTING)
    add_executable(sfs2-native-format-test tests/test_format.c)
  target_link_libraries(sfs2-native-format-test PRIVATE InfiltratrCommon::Common ${CMAKE_DL_LIBS})
  target_compile_options(sfs2-native-format-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
  add_test(NAME sfs2-native-format COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/format_media.sh"
    "$<TARGET_FILE:sfs2-native-format-test>" "$<TARGET_FILE:sfs2-driver>")
  add_executable(sfs2-module-test tests/test_sfs2_module.c)
    target_link_libraries(sfs2-module-test PRIVATE sfs2-driver InfiltratrCommon::Common ${CMAKE_DL_LIBS})
    target_compile_definitions(sfs2-module-test PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
    target_compile_options(sfs2-module-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME sfs2-independent-module COMMAND sfs2-module-test)
    add_test(NAME sfs2-freestanding-real-namespace
        COMMAND sfs2-module-test "$<TARGET_FILE:sfs2-driver>")
    if(NOT IFS_TEST_INSTRUMENTED)
      add_test(NAME sfs2-freestanding-v2-elf
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_firmware_v2.sh"
            "$<TARGET_FILE:sfs2-driver>" "$<TARGET_FILE:sfs2-driver>")
    endif()
    add_test(NAME sfs2-production-v2-exports
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_v2_exports.sh"
                "$<TARGET_FILE:sfs2-driver>")
endif()
install(TARGETS sfs2-driver LIBRARY DESTINATION /System/Libraries/Filesystems)
# Install only this filesystem's illustrated PDF beside its native shared object.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/SFS2.pdf"
        DESTINATION /System/Resources/Manuals/Filesystems RENAME "SFS2.pdf")
# ABI header is distributed in source, not installed as a runtime payload.
