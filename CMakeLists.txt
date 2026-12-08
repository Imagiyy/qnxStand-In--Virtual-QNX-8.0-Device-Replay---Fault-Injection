cmake_minimum_required(VERSION 3.16)
project(standin VERSION 0.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(STANDIN_ENABLE_SANITIZERS "Enable ASan and UBSan on host targets" OFF)

add_library(standin_core STATIC
    core/fault_cfg.c
    core/fault_engine.c
    core/matcher.c
    core/report.c
    core/trace.c
)
target_include_directories(standin_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core>
    $<INSTALL_INTERFACE:include/standin>
)
target_compile_options(standin_core PUBLIC -Wall -Wextra -Werror)

if(STANDIN_ENABLE_SANITIZERS AND NOT CMAKE_SYSTEM_NAME STREQUAL "QNX")
    target_compile_options(standin_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(standin_core PUBLIC -fsanitize=address,undefined)
endif()

include(GNUInstallDirs)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_executable(standin
        qnx/main.c
        qnx/record.c
        qnx/replay.c
        qnx/test.c
        qnx/fault_glue.c
        qnx/pending.c
    )
    target_link_libraries(standin PRIVATE standin_core slog2)
    set_target_properties(standin PROPERTIES C_EXTENSIONS ON)

    foreach(qbin sensor_real standin_proxy test_client demo_client)
        add_executable(${qbin} "qnx/${qbin}.c")
        target_include_directories(${qbin} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/core"
        )
        target_compile_options(${qbin} PRIVATE -Wall -Wextra -Werror)
        set_target_properties(${qbin} PROPERTIES C_EXTENSIONS ON)
    endforeach()

    install(TARGETS standin sensor_real standin_proxy test_client demo_client
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
else()
    add_executable(standin_host tools/standin_host.c)
    target_link_libraries(standin_host PRIVATE standin_core)

    include(CTest)
    if(BUILD_TESTING)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/build/host")

        set(STANDIN_HOST_TESTS
            test_fault_cfg
            test_fault_engine
            test_matcher
            test_pending
            test_report
            test_trace
        )
        foreach(tname IN LISTS STANDIN_HOST_TESTS)
            add_executable(${tname} "tests/host/${tname}.c")
            target_link_libraries(${tname} PRIVATE standin_core)
            add_test(NAME ${tname} COMMAND ${tname}
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        endforeach()

        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME test_ai_fault_gen
                COMMAND "${Python3_EXECUTABLE}"
                        "${CMAKE_CURRENT_SOURCE_DIR}/tests/host/test_ai_fault_gen.py"
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(test_ai_fault_gen PROPERTIES
                ENVIRONMENT "STANDIN_HOST_BIN=$<TARGET_FILE:standin_host>")
        endif()
    endif()

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/standin.pc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/standin.pc"
        @ONLY
    )

    include(CMakePackageConfigHelpers)
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/standinConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/standinConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/standin"
    )
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/standinConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion
    )

    install(TARGETS standin_host standin_core
        EXPORT standinTargets
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
    install(EXPORT standinTargets
        NAMESPACE standin::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/standin")
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/standinConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/standinConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/standin")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/standin"
        FILES_MATCHING PATTERN "*.h")
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/core/fault_cfg.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/fault_engine.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/matcher.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/report.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/trace.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/standin")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/standin.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/faults/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/standin/faults"
        FILES_MATCHING PATTERN "*.yaml")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/man/"
        DESTINATION "${CMAKE_INSTALL_MANDIR}/man1"
        FILES_MATCHING PATTERN "*.1")
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/completions/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/standin/completions")

    set(CPACK_PACKAGE_NAME "standin")
    set(CPACK_PACKAGE_VENDOR "Stand-In")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
        "Virtual QNX 8.0 Resource Manager replay and fault-injection suite")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    set(CPACK_GENERATOR "TGZ")
    include(CPack)
endif()
