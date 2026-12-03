add_executable(distributed-judge main.cpp)

target_precompile_headers(distributed-judge REUSE_FROM lemon-core)
get_target_property(LEMON_CORE_IPO lemon-core INTERPROCEDURAL_OPTIMIZATION)
if(LEMON_CORE_IPO)
    set_property(TARGET distributed-judge PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

target_link_libraries(distributed-judge PRIVATE
    lemon-core
    ${LEMON_QT_LIBNAME}::Test
    spdlog::spdlog
)

add_test(NAME distributed-judge COMMAND distributed-judge)
set_tests_properties(distributed-judge PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    TIMEOUT 120
)
