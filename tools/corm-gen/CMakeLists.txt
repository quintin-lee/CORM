cmake_minimum_required(VERSION 3.10)

add_executable(corm-gen corm_gen.c)
target_link_libraries(corm-gen PRIVATE sqlite3)
target_include_directories(corm-gen PRIVATE ${CMAKE_SOURCE_DIR}/include)
set_target_properties(corm-gen PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
