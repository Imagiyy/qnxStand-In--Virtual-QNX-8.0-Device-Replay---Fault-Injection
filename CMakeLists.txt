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
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
)
target_compile_options(standin_core PUBLIC -Wall -Wextra -Werror)

if(STANDIN_ENABLE_SANITIZERS)
    target_compile_options(standin_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(standin_core PUBLIC -fsanitize=address,undefined)
endif()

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

include(GNUInstallDirs)
install(TARGETS standin_host RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/standin"
    FILES_MATCHING PATTERN "*.h")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/faults/"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/standin/faults"
    FILES_MATCHING PATTERN "*.yaml")
