cmake_minimum_required(VERSION 3.10)

add_executable(corm-gen corm_gen.c sql_parser.c codegen.c)
target_link_libraries(corm-gen PRIVATE sqlite3)
target_include_directories(corm-gen PRIVATE ${CMAKE_SOURCE_DIR}/include)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(corm-gen PRIVATE -Wall -Wextra -Wformat=2 -Werror=format-security -fstack-protector-strong)
endif()
set_target_properties(corm-gen PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
