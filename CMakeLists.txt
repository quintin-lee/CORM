cmake_minimum_required(VERSION 3.10)
project(corm
    VERSION 1.0.3
    DESCRIPTION "C Database Adapter Layer (GORM-inspired)"
    LANGUAGES C
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Internal headers (e.g. src/internal/pool.h) use POSIX types like clockid_t in
# prototypes; keep them visible even under strict -std=c11 consumers. Both are
# required: _POSIX_C_SOURCE alone suppresses glibc's implicit _DEFAULT_SOURCE
# and would hide GNU extensions such as timegm().
add_definitions(-D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE)
include(GNUInstallDirs)

# ── Source file list(for formatting / linting) ──
file(GLOB_RECURSE CORM_ALL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/corm/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c
)

file(GLOB_RECURSE CORM_FORMAT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/corm/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/fuzzers/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/benchmark/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/benchmark/*.h
)

# ── Options ──
option(CORM_WITH_SQLITE3  "Build with SQLite3 support"           ON)
option(CORM_WITH_MYSQL    "Build with MySQL support"             ON)
option(CORM_WITH_POSTGRES "Build with PostgreSQL support"        ON)
option(CORM_WITH_MONGODB  "Build with MongoDB support"           ON)
option(CORM_WITH_ORACLE   "Build with Oracle support (ODPI-C)"   ON)
option(CORM_WITH_REDIS    "Build with Redis cache/lock support"  ON)
option(CORM_BUILD_TESTS   "Build tests"                          ON)
option(CORM_BUILD_EXAMPLES "Build examples"                      ON)
option(CORM_BUILD_TOOLS   "Build CLI tools (corm-gen)"           ON)
option(CORM_ENABLE_ASAN    "Enable AddressSanitizer"             OFF)
option(CORM_ENABLE_UBSAN   "Enable UndefinedBehaviorSanitizer"   OFF)
option(CORM_ENABLE_TSAN    "Enable ThreadSanitizer"              OFF)
option(CORM_ENABLE_BENCHMARKS "Build benchmarks and fuzzers"      OFF)
option(CORM_ENABLE_CLANG_TIDY "Enable clang-tidy static analysis" OFF)

# ── Sanitizers (ASan + UBSan can be combined; TSan is mutually exclusive) ──
if(CORM_ENABLE_TSAN AND (CORM_ENABLE_ASAN OR CORM_ENABLE_UBSAN))
  message(FATAL_ERROR "CORM_ENABLE_TSAN cannot be combined with CORM_ENABLE_ASAN or CORM_ENABLE_UBSAN")
endif()
set(CORM_SANITIZE_ITEMS "")
if(CORM_ENABLE_ASAN)
  list(APPEND CORM_SANITIZE_ITEMS "address")
endif()
if(CORM_ENABLE_UBSAN)
  list(APPEND CORM_SANITIZE_ITEMS "undefined")
endif()
if(CORM_ENABLE_TSAN)
  list(APPEND CORM_SANITIZE_ITEMS "thread")
endif()
string(REPLACE ";" "," CORM_SANITIZE_LIST "${CORM_SANITIZE_ITEMS}")
if(CORM_SANITIZE_LIST)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=${CORM_SANITIZE_LIST} -fno-sanitize-recover=all -fno-omit-frame-pointer")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=${CORM_SANITIZE_LIST}")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fsanitize=${CORM_SANITIZE_LIST}")
  message(STATUS "Sanitizer: ${CORM_SANITIZE_LIST}")
endif()

# ── Find dependencies ──
find_package(Threads REQUIRED)
if(CORM_WITH_SQLITE3)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SQLITE3 sqlite3)
    endif()
    if(NOT SQLITE3_FOUND)
        find_path(SQLITE3_INCLUDE_DIR sqlite3.h)
        find_library(SQLITE3_LIBRARY sqlite3)
        if(SQLITE3_INCLUDE_DIR AND SQLITE3_LIBRARY)
            set(SQLITE3_FOUND TRUE)
        endif()
    endif()
    if(SQLITE3_FOUND)
        if(SQLITE3_LIBRARIES)
            list(APPEND CORM_EXTRA_LIBS ${SQLITE3_LIBRARIES})
        else()
            list(APPEND CORM_EXTRA_LIBS ${SQLITE3_LIBRARY})
        endif()
        message(STATUS "SQLite3: FOUND (${CORM_EXTRA_LIBS})")
    else()
        message(STATUS "SQLite3: NOT FOUND (using stub)")
    endif()
endif()

if(CORM_WITH_MYSQL)
    find_path(MYSQL_INCLUDE_DIR mysql/mysql.h
        PATHS /usr/include/mysql /usr/local/include/mysql /opt/homebrew/include/mysql
    )
    find_library(MYSQL_LIBRARY mysqlclient
        PATHS /usr/lib/mysql /usr/local/lib/mysql /opt/homebrew/lib/mysql
    )
    if(MYSQL_INCLUDE_DIR AND MYSQL_LIBRARY)
        set(MYSQL_FOUND TRUE)
        set(CORM_EXTRA_LIBS ${CORM_EXTRA_LIBS} ${MYSQL_LIBRARY})
        message(STATUS "MySQL: FOUND")
    else()
        message(STATUS "MySQL: NOT FOUND (using stub)")
    endif()
endif()

if(CORM_WITH_POSTGRES)
    find_package(PostgreSQL QUIET)
    if(PostgreSQL_FOUND)
        set(CORM_EXTRA_LIBS ${CORM_EXTRA_LIBS} ${PostgreSQL_LIBRARIES})
        message(STATUS "PostgreSQL: FOUND")
    else()
        message(STATUS "PostgreSQL: NOT FOUND (using stub)")
    endif()
endif()

if(CORM_WITH_MONGODB)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(MONGOC mongoc2 bson2)
        if(NOT MONGOC_FOUND)
            pkg_check_modules(MONGOC libmongoc-1.0 libbson-1.0)
        endif()
    endif()
    if(NOT MONGOC_FOUND)
        find_path(MONGOC_INCLUDE_DIR mongoc/mongoc.h
            PATHS /usr/include /usr/include/mongoc-2.2 /usr/include/libmongoc-1.0
                  /usr/local/include/libmongoc-1.0 /opt/homebrew/include/libmongoc-1.0
        )
        find_path(BSON_INCLUDE_DIR bson/bson.h
            PATHS /usr/include /usr/include/bson-2.2 /usr/include/libbson-1.0
                  /usr/local/include/libbson-1.0 /opt/homebrew/include/libbson-1.0
        )
        find_library(MONGOC_LIBRARY NAMES mongoc2 mongoc-1.0)
        find_library(BSON_LIBRARY NAMES bson2 bson-1.0)
        if(MONGOC_INCLUDE_DIR AND BSON_INCLUDE_DIR AND MONGOC_LIBRARY AND BSON_LIBRARY)
            set(MONGOC_FOUND TRUE)
            set(MONGOC_INCLUDE_DIRS ${MONGOC_INCLUDE_DIR} ${BSON_INCLUDE_DIR})
            set(MONGOC_LIBRARIES ${MONGOC_LIBRARY} ${BSON_LIBRARY})
        endif()
    endif()
    if(MONGOC_FOUND)
        set(MONGODB_FOUND TRUE)
        if(MONGOC_LINK_LIBRARIES)
            set(MONGOC_LIBS_USED ${MONGOC_LINK_LIBRARIES})
        else()
            set(MONGOC_LIBS_USED ${MONGOC_LIBRARIES})
        endif()
        list(APPEND CORM_EXTRA_LIBS ${MONGOC_LIBS_USED})
        message(STATUS "MongoDB: FOUND (${MONGOC_LIBS_USED})")
    else()
        message(STATUS "MongoDB: NOT FOUND (using stub)")
    endif()
endif()

if(CORM_WITH_ORACLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(ODPIC odpic)
    endif()
    if(NOT ODPIC_FOUND)
        find_path(ODPIC_INCLUDE_DIR dpi.h
            PATHS /usr/include /usr/local/include /opt/homebrew/include
                  /usr/include/odpi /usr/local/include/odpi
        )
        find_library(ODPIC_LIBRARY NAMES odpic)
        if(ODPIC_INCLUDE_DIR AND ODPIC_LIBRARY)
            set(ODPIC_FOUND TRUE)
            set(ODPIC_INCLUDE_DIRS ${ODPIC_INCLUDE_DIR})
            set(ODPIC_LIBRARIES ${ODPIC_LIBRARY})
        endif()
    endif()
    if(ODPIC_FOUND)
        set(ORACLE_FOUND TRUE)
        if(ODPIC_LINK_LIBRARIES)
            set(ODPIC_LIBS_USED ${ODPIC_LINK_LIBRARIES})
        else()
            set(ODPIC_LIBS_USED ${ODPIC_LIBRARIES})
        endif()
        # ODPI-C thick-mode drivers use math calls (floor/etc.) and libm
        # does not propagate through -lodpic; link it explicitly.
        list(APPEND CORM_EXTRA_LIBS ${ODPIC_LIBS_USED} m)
        message(STATUS "Oracle (ODPI-C): FOUND (${ODPIC_LIBS_USED})")
    else()
        message(STATUS "Oracle (ODPI-C): NOT FOUND (using stub)")
    endif()
endif()

if(CORM_WITH_REDIS)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(HIREDIS hiredis)
    endif()
    if(NOT HIREDIS_FOUND)
        find_path(HIREDIS_INCLUDE_DIR hiredis/hiredis.h)
        find_library(HIREDIS_LIBRARY hiredis)
        if(HIREDIS_INCLUDE_DIR AND HIREDIS_LIBRARY)
            set(HIREDIS_FOUND TRUE)
            set(HIREDIS_INCLUDE_DIRS ${HIREDIS_INCLUDE_DIR})
            set(HIREDIS_LIBRARIES ${HIREDIS_LIBRARY})
        endif()
    endif()
    if(HIREDIS_FOUND)
        set(REDIS_FOUND TRUE)
        list(APPEND CORM_EXTRA_LIBS ${HIREDIS_LIBRARIES})
        if(PkgConfig_FOUND)
            pkg_check_modules(HIREDIS_SSL hiredis_ssl)
        endif()
        if(NOT HIREDIS_SSL_FOUND)
            find_path(HIREDIS_SSL_INCLUDE_DIR hiredis/hiredis_ssl.h)
            find_library(HIREDIS_SSL_LIBRARY hiredis_ssl)
            if(HIREDIS_SSL_INCLUDE_DIR AND HIREDIS_SSL_LIBRARY)
                set(HIREDIS_SSL_FOUND TRUE)
                set(HIREDIS_SSL_INCLUDE_DIRS ${HIREDIS_SSL_INCLUDE_DIR})
                set(HIREDIS_SSL_LIBRARIES ${HIREDIS_SSL_LIBRARY})
            endif()
        endif()
        find_package(OpenSSL QUIET)
        if(HIREDIS_SSL_FOUND AND OpenSSL_FOUND)
            set(REDIS_SSL_FOUND TRUE)
            list(APPEND CORM_EXTRA_LIBS ${HIREDIS_SSL_LIBRARIES} OpenSSL::SSL OpenSSL::Crypto)
            message(STATUS "Redis: FOUND (${HIREDIS_LIBRARIES}, TLS: ${HIREDIS_SSL_LIBRARIES})")
        else()
            message(STATUS "Redis: FOUND (${HIREDIS_LIBRARIES}, TLS: OFF)")
        endif()
    else()
        message(STATUS "Redis: NOT FOUND (using stub)")
    endif()
endif()

# ── Formatting (top-level project only to avoid target collisions when embedded) ──
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    find_program(CLANG_FORMAT clang-format)
    if(CLANG_FORMAT)
        add_custom_target(format
            COMMAND ${CLANG_FORMAT} -i --style=file ${CORM_FORMAT_SOURCES}
            COMMENT "Formatting all source files with clang-format"
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )

        add_custom_target(check-format
            COMMAND ${CLANG_FORMAT} --dry-run -Werror --style=file ${CORM_FORMAT_SOURCES}
            COMMENT "Checking source file formatting with clang-format"
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
    endif()
endif()

# ── Sources ──
set(CORM_SOURCES
    src/core/alloc.c
    src/core/corm.c
    src/core/corm_dsn.c
    src/core/corm_backend_locks.c
    src/core/corm_exec_record.c
    src/core/corm_tx.c
    src/core/corm_error.c
    src/core/result.c
    src/core/datetime.c
    src/model/model.c
    src/model/model_schema.c
    src/model/model_json.c
    src/query/query.c
    src/query/query_where.c
    src/query/query_validate.c
    src/query/query_exec.c
    src/query/query_cte.c
    src/query/query_preload.c
    src/query/query_batch.c
    src/query/builder.c
    src/query/builder_placeholder.c
    src/query/builder_insert.c
    src/query/dialect.c
    src/query/expression.c
    src/query/expression_subq.c
    src/migration/migration.c
    src/migration/migrator.c
    src/migration/migrator_dir.c
    src/runtime/pool.c
    src/runtime/pool_wait.c
    src/runtime/stmt_cache.c
    src/runtime/async.c
    src/runtime/future.c
    src/backend/backend.c
    src/backend/sqlite3/sqlite3.c
    src/backend/sqlite3/sqlite3_rows.c
    src/backend/sqlite3/sqlite3_schema.c
    src/backend/mysql/mysql.c
    src/backend/mysql/mysql_dsn.c
    src/backend/mysql/mysql_query.c
    src/backend/mysql/mysql_ddl.c
    src/backend/postgres/postgres.c
    src/backend/postgres/postgres_params.c
    src/backend/postgres/postgres_schema.c
    src/backend/postgres/postgres_dsn.c
    src/backend/mongodb/mongodb.c
    src/backend/mongodb/mongodb_crud.c
    src/backend/mongodb/mongodb_admin.c
    src/backend/oracle/oracle.c
    src/backend/oracle/oracle_dsn.c
    src/backend/oracle/oracle_query.c
    src/cache/cache.c
    src/cache/cache_mem.c
    src/cache/cache_codec.c
    src/cache/redis_cache.c
)

# ── clang-tidy static analysis (top-level project only) ──
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  if(CORM_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY clang-tidy)
    if(CLANG_TIDY)
      add_custom_target(check-tidy
        COMMAND ${CLANG_TIDY} -p ${CMAKE_BINARY_DIR} --quiet ${CORM_ALL_SOURCES}
        COMMENT "Running clang-tidy static analysis"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      )
      add_custom_target(check-tidy-src
        COMMAND ${CLANG_TIDY} -p ${CMAKE_BINARY_DIR} --quiet ${CORM_SOURCES}
        COMMENT "Running clang-tidy static analysis on library sources"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      )
      message(STATUS "clang-tidy: ${CLANG_TIDY}")
    else()
      add_custom_target(check-tidy
        COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy not found -- skipping"
      )
      add_custom_target(check-tidy-src
        COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy not found -- skipping"
      )
      message(STATUS "clang-tidy: NOT FOUND — install clang-tidy to enable")
    endif()
  else()
    add_custom_target(check-tidy
      COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy option disabled -- skipping"
    )
    add_custom_target(check-tidy-src
      COMMAND ${CMAKE_COMMAND} -E echo "clang-tidy option disabled -- skipping"
    )
  endif()
endif()

# ── Library ──
add_library(corm ${CORM_SOURCES})
add_library(corm::corm ALIAS corm)
# SOVERSION policy: while 0.x, any minor release may extend or break the
# ABI (exec2, NOBACKEND, strbuf promotion all landed in 0.1.0), so the
# shared library ships SOVERSION 0. At 1.0+ the ABI freezes and
# SOVERSION tracks PROJECT_VERSION_MAJOR (1 for 1.x; docs/1_0_READINESS.md, gate G1).
if(PROJECT_VERSION VERSION_GREATER_EQUAL 1.0.0)
    set(_corm_soversion ${PROJECT_VERSION_MAJOR})
else()
    set(_corm_soversion 0)
endif()
set_target_properties(corm PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${_corm_soversion}
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_definitions(corm PRIVATE CORM_BUILDING_LIB)
target_link_libraries(corm PRIVATE Threads::Threads ${CORM_EXTRA_LIBS})

# ── Target includes and definitions ──
# Public consumers only see include/. src/ is kept PRIVATE; internal tests opt in.
set(CORM_BACKEND_DEFS "")
set(CORM_BACKEND_INCLUDES "")
if(CORM_WITH_SQLITE3 AND SQLITE3_FOUND)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_SQLITE3)
    if(SQLITE3_INCLUDE_DIRS)
        list(APPEND CORM_BACKEND_INCLUDES ${SQLITE3_INCLUDE_DIRS})
    elseif(SQLITE3_INCLUDE_DIR)
        list(APPEND CORM_BACKEND_INCLUDES ${SQLITE3_INCLUDE_DIR})
    endif()
endif()
if(CORM_WITH_MYSQL AND MYSQL_INCLUDE_DIR AND MYSQL_LIBRARY)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_MYSQL)
    list(APPEND CORM_BACKEND_INCLUDES ${MYSQL_INCLUDE_DIR})
endif()
if(CORM_WITH_POSTGRES AND PostgreSQL_FOUND)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_POSTGRES)
    list(APPEND CORM_BACKEND_INCLUDES ${PostgreSQL_INCLUDE_DIRS})
endif()
if(CORM_WITH_MONGODB AND MONGODB_FOUND)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_MONGODB)
    list(APPEND CORM_BACKEND_INCLUDES ${MONGOC_INCLUDE_DIRS})
endif()
if(CORM_WITH_ORACLE AND ORACLE_FOUND)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_ORACLE)
    list(APPEND CORM_BACKEND_INCLUDES ${ODPIC_INCLUDE_DIRS})
endif()
if(CORM_WITH_REDIS AND REDIS_FOUND)
    list(APPEND CORM_BACKEND_DEFS CORM_HAVE_REDIS)
    list(APPEND CORM_BACKEND_INCLUDES ${HIREDIS_INCLUDE_DIRS})
    if(REDIS_SSL_FOUND)
        list(APPEND CORM_BACKEND_DEFS CORM_HAVE_REDIS_SSL)
        list(APPEND CORM_BACKEND_INCLUDES ${HIREDIS_SSL_INCLUDE_DIRS})
    endif()
endif()

target_include_directories(corm PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CORM_BACKEND_INCLUDES}
)
target_include_directories(corm PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_definitions(corm PRIVATE ${CORM_BACKEND_DEFS})

# ── Warnings & hardening (library only; third-party backend headers stay unaffected) ──
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(corm PRIVATE -Wall -Wextra -Wformat=2 -Werror=format-security -fstack-protector-strong)
endif()

# When building shared libs, compile a non-installed static helper archive so
# white-box unit tests can link against internal hidden symbols without
# exporting them from libcorm.so.
if(BUILD_SHARED_LIBS AND CORM_BUILD_TESTS)
    add_library(corm_internal_testlib STATIC ${CORM_SOURCES})
    target_link_libraries(corm_internal_testlib PRIVATE Threads::Threads ${CORM_EXTRA_LIBS})
    target_include_directories(corm_internal_testlib PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CORM_BACKEND_INCLUDES}
    )
    target_include_directories(corm_internal_testlib PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_compile_definitions(corm_internal_testlib PRIVATE ${CORM_BACKEND_DEFS})
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(corm_internal_testlib PRIVATE -Wall -Wextra -Wformat=2 -Werror=format-security -fstack-protector-strong)
    endif()
    set(CORM_INTERNAL_LIB corm_internal_testlib)
else()
    set(CORM_INTERNAL_LIB corm)
endif()

# ── Format else (clang-format not found, top-level project only) ──
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if(NOT CLANG_FORMAT)
        add_custom_target(format
            COMMAND ${CMAKE_COMMAND} -E echo "clang-format not found -- skipping"
        )
        add_custom_target(check-format
            COMMAND ${CMAKE_COMMAND} -E echo "clang-format not found -- skipping"
        )
    endif()

    # ── Enforce format on build ──
    option(CORM_ENFORCE_FORMAT_ON_BUILD "Run clang-format check during build" OFF)
    if(CORM_ENFORCE_FORMAT_ON_BUILD AND CLANG_FORMAT)
        add_dependencies(corm check-format)
        message(STATUS "Format enforcement on build: ENABLED")
    endif()
endif()

# ── Tests ──
if(CORM_BUILD_TESTS)
    enable_testing()

    # For tests, we need sqlite3 at minimum
    if(CORM_WITH_SQLITE3 AND SQLITE3_FOUND)
        add_executable(test_core tests/test_core.c)
        target_link_libraries(test_core ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_core PRIVATE src)
        add_test(NAME test_core COMMAND test_core)

        add_executable(test_model tests/test_model.c)
        target_link_libraries(test_model corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_model COMMAND test_model)

        add_executable(test_jsonb tests/test_jsonb.c)
        target_link_libraries(test_jsonb corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_jsonb COMMAND test_jsonb)

        add_executable(test_upsert tests/test_upsert.c)
        target_link_libraries(test_upsert corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_upsert COMMAND test_upsert)

        add_executable(test_migrator tests/test_migrator.c)
        target_link_libraries(test_migrator corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_migrator COMMAND test_migrator)

        add_executable(test_query tests/test_query.c)
        target_link_libraries(test_query ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_query PRIVATE src)
        add_test(NAME test_query COMMAND test_query)

        add_executable(test_sqlite tests/test_sqlite.c)
        target_link_libraries(test_sqlite corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_sqlite COMMAND test_sqlite)

        add_executable(test_oracle tests/test_oracle.c)
        target_link_libraries(test_oracle ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_oracle PRIVATE src)
        add_test(NAME test_oracle COMMAND test_oracle)

        add_executable(test_backend_drivers tests/test_backend_drivers.c)
        target_link_libraries(test_backend_drivers ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_backend_drivers PRIVATE src)
        add_test(NAME test_backend_drivers COMMAND test_backend_drivers)

        add_executable(test_pool tests/test_pool.c)
        target_link_libraries(test_pool ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS} pthread)
        target_include_directories(test_pool PRIVATE src)
        add_test(NAME test_pool COMMAND test_pool)

        add_executable(test_pool_torture tests/test_pool_torture.c)
        target_link_libraries(test_pool_torture corm ${CORM_EXTRA_LIBS} pthread)
        add_test(NAME test_pool_torture COMMAND test_pool_torture)

        add_executable(test_migration tests/test_migration.c)
        target_link_libraries(test_migration ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_migration PRIVATE src)
        add_test(NAME test_migration COMMAND test_migration)

        add_executable(test_hooks tests/test_hooks.c)
        target_link_libraries(test_hooks corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_hooks COMMAND test_hooks)

        add_executable(test_full_hooks tests/test_full_hooks.c)
        target_link_libraries(test_full_hooks corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_full_hooks COMMAND test_full_hooks)

        add_executable(test_predicates tests/test_predicates.c)
        target_link_libraries(test_predicates corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_predicates COMMAND test_predicates)

        add_executable(test_oom tests/test_oom.c)
        target_link_libraries(test_oom ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_oom PRIVATE src)
        add_test(NAME test_oom COMMAND test_oom)

        add_executable(test_preload tests/test_preload.c)
        target_link_libraries(test_preload corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_preload COMMAND test_preload)

        add_executable(test_stmt_cache tests/test_stmt_cache.c)
        target_link_libraries(test_stmt_cache ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_stmt_cache PRIVATE src)
        add_test(NAME test_stmt_cache COMMAND test_stmt_cache)

        add_executable(test_soft_delete tests/test_soft_delete.c)
        target_link_libraries(test_soft_delete corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_soft_delete COMMAND test_soft_delete)

        add_executable(test_logger tests/test_logger.c)
        target_link_libraries(test_logger ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_logger PRIVATE src)
        add_test(NAME test_logger COMMAND test_logger)

        add_executable(test_corm_api tests/test_corm_api.c)
        target_link_libraries(test_corm_api corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_corm_api COMMAND test_corm_api)

        add_executable(test_optimization tests/test_optimization.c)
        target_link_libraries(test_optimization ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_optimization PRIVATE src)
        add_test(NAME test_optimization COMMAND test_optimization)

        add_executable(test_arena tests/test_arena.c)
        target_sources(test_arena PRIVATE
            src/memory/arena.c
            src/memory/pool_alloc.c
            src/memory/slab.c
            src/memory/arena_query.c
            src/memory/arena_result.c
        )
        target_link_libraries(test_arena ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS})
        target_include_directories(test_arena PRIVATE src)
        add_test(NAME test_arena COMMAND test_arena)

        add_executable(test_model_schema tests/test_model_schema.c)
        target_link_libraries(test_model_schema corm ${CORM_EXTRA_LIBS})
        add_test(NAME test_model_schema COMMAND test_model_schema)

        add_executable(test_structured_backend tests/test_structured_backend.c)
        target_link_libraries(test_structured_backend ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS} pthread)
        target_include_directories(test_structured_backend PRIVATE src)
        add_test(NAME test_structured_backend COMMAND test_structured_backend)

        add_executable(test_cache tests/test_cache.c)
        target_link_libraries(test_cache ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS} pthread)
        target_include_directories(test_cache PRIVATE src)
        if(CORM_WITH_REDIS AND REDIS_FOUND)
            target_compile_definitions(test_cache PRIVATE CORM_HAVE_REDIS)
        endif()
        add_test(NAME test_cache COMMAND test_cache)

        add_executable(test_async tests/test_async.c)
        target_link_libraries(test_async ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS} pthread)
        target_include_directories(test_async PRIVATE src)
        set_target_properties(test_async PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        add_test(NAME test_async COMMAND test_async)

        add_executable(test_security tests/test_security.c)
        target_link_libraries(test_security ${CORM_INTERNAL_LIB} ${CORM_EXTRA_LIBS} pthread)
        target_include_directories(test_security PRIVATE src)
        add_test(NAME test_security COMMAND test_security)

        # ── Hour-level soak test (SQLite only, no external server) ──
        add_executable(test_soak tests/test_soak.c)
        target_link_libraries(test_soak corm ${CORM_EXTRA_LIBS} pthread)
        add_test(NAME test_soak COMMAND test_soak)

# ── Code generator tests ──
add_executable(test_corm_gen tests/test_corm_gen.c)
target_compile_definitions(test_corm_gen PRIVATE CORM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(test_corm_gen PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
add_test(NAME test_corm_gen COMMAND test_corm_gen)

# ── Integration tests (optional, requires backend libs) ──
if(CORM_WITH_MYSQL AND MYSQL_FOUND)
    add_executable(test_mysql_integration tests/test_mysql_integration.c)
    target_link_libraries(test_mysql_integration corm ${MYSQL_LIBRARY} pthread)
    target_include_directories(test_mysql_integration PRIVATE src)
endif()

if(CORM_WITH_POSTGRES AND PostgreSQL_FOUND)
    add_executable(test_postgres_integration tests/test_postgres_integration.c)
    target_link_libraries(test_postgres_integration corm ${PostgreSQL_LIBRARIES} pthread)

    add_executable(test_pgbouncer_integration tests/test_pgbouncer_integration.c)
    target_link_libraries(test_pgbouncer_integration corm ${PostgreSQL_LIBRARIES} pthread)
endif()

if(CORM_WITH_MONGODB AND MONGODB_FOUND)
    add_executable(test_mongodb_integration tests/test_mongodb_integration.c)
    target_link_libraries(test_mongodb_integration ${CORM_INTERNAL_LIB} ${MONGOC_LIBS_USED} m pthread)
    target_include_directories(test_mongodb_integration PRIVATE src ${MONGOC_INCLUDE_DIRS})
endif()

if(CORM_WITH_ORACLE AND ORACLE_FOUND)
    add_executable(test_oracle_integration tests/test_oracle_integration.c)
    target_link_libraries(test_oracle_integration corm ${ODPIC_LIBS_USED} m pthread)
    # ctest entry: skipped cleanly (exit 0) unless CORM_ORACLE_DSN is set.
    # The shell pre-check avoids exec'ing the binary in environments that have
    # the ODPI-C driver but not the Oracle Instant Client (libclntsh), where
    # even process load would fail; the nightly Oracle soak job exports the
    # DSN and runs the test against a live FREEPDB1 instance.
    add_test(NAME test_oracle_integration
             COMMAND /bin/sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/oracle_it_skip.sh"
                     "$<TARGET_FILE:test_oracle_integration>")
endif()

if(CORM_WITH_REDIS AND REDIS_FOUND)
    add_executable(test_redis_integration tests/test_redis_integration.c)
    if(REDIS_SSL_FOUND)
        target_link_libraries(test_redis_integration corm ${HIREDIS_LIBRARIES} ${HIREDIS_SSL_LIBRARIES} OpenSSL::SSL OpenSSL::Crypto pthread)
        target_include_directories(test_redis_integration PRIVATE ${HIREDIS_INCLUDE_DIRS} ${HIREDIS_SSL_INCLUDE_DIRS})
    else()
        target_link_libraries(test_redis_integration corm ${HIREDIS_LIBRARIES} pthread)
        target_include_directories(test_redis_integration PRIVATE ${HIREDIS_INCLUDE_DIRS})
    endif()
endif()

# ── Additional targeted integration tests (optional, requires backend libs) ──
if(CORM_WITH_REDIS AND REDIS_FOUND)
    add_executable(test_redis_fencing tests/test_redis_fencing.c)
    if(REDIS_SSL_FOUND)
        target_link_libraries(test_redis_fencing corm ${HIREDIS_LIBRARIES} ${HIREDIS_SSL_LIBRARIES} OpenSSL::SSL OpenSSL::Crypto pthread)
        target_include_directories(test_redis_fencing PRIVATE ${HIREDIS_INCLUDE_DIRS} ${HIREDIS_SSL_INCLUDE_DIRS})
    else()
        target_link_libraries(test_redis_fencing corm ${HIREDIS_LIBRARIES} pthread)
        target_include_directories(test_redis_fencing PRIVATE ${HIREDIS_INCLUDE_DIRS})
    endif()
endif()

if(CORM_WITH_MONGODB AND MONGODB_FOUND)
    add_executable(test_mongodb_tls_txn tests/test_mongodb_tls_txn.c)
    target_link_libraries(test_mongodb_tls_txn corm ${MONGOC_LIBS_USED} m pthread)
    target_include_directories(test_mongodb_tls_txn PRIVATE ${MONGOC_INCLUDE_DIRS})
endif()

# Tests call side-effecting APIs inside assert(). Keep assertions live so the
# tests execute for real under NDEBUG configs (e.g. Release); otherwise every
# checked call is compiled out and failures go silent (or NULL handles crash).
get_property(_corm_all_targets DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _corm_all_targets)
    if(_t MATCHES "^test_")
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${_t} PRIVATE -UNDEBUG)
        elseif(MSVC)
            target_compile_options(${_t} PRIVATE /UNDEBUG)
        endif()
    endif()
endforeach()

    endif()
endif()

# ── Examples ──
if(CORM_BUILD_EXAMPLES)
    add_executable(basic examples/basic.c)
    target_link_libraries(basic corm ${CORM_EXTRA_LIBS})
    add_executable(sqlite_full examples/sqlite_full.c)
    target_link_libraries(sqlite_full corm ${CORM_EXTRA_LIBS})
    add_executable(mysql_example examples/mysql_example.c)
    target_link_libraries(mysql_example corm ${CORM_EXTRA_LIBS})
    add_executable(postgres_example examples/postgres_example.c)
    target_link_libraries(postgres_example corm ${CORM_EXTRA_LIBS})
    add_executable(mongodb_example examples/mongodb_example.c)
    target_link_libraries(mongodb_example corm ${CORM_EXTRA_LIBS})
    add_executable(oracle_example examples/oracle_example.c)
    target_link_libraries(oracle_example corm ${CORM_EXTRA_LIBS})
    add_executable(redis_cache_example examples/redis_cache_example.c)
    target_link_libraries(redis_cache_example corm ${CORM_EXTRA_LIBS})
    add_executable(corm_prometheus_bridge examples/corm_prometheus_bridge.c)
    target_link_libraries(corm_prometheus_bridge corm ${CORM_EXTRA_LIBS} pthread)
endif()


# ── Code generator ──
if(CORM_BUILD_TOOLS)
    add_subdirectory(tools/corm-gen)
endif()
# ── Benchmarks ──
if(CORM_ENABLE_BENCHMARKS)
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/fuzzers)

    # Benchmark binaries (EXCLUDE_FROM_ALL: opt-in via 'make bench_all')
    add_executable(bench_crud tests/bench_crud.c)
    target_link_libraries(bench_crud corm ${CORM_EXTRA_LIBS} pthread)
    set_target_properties(bench_crud PROPERTIES EXCLUDE_FROM_ALL TRUE)

    add_executable(benchmark benchmark/main.c
        benchmark/bench_insert.c
        benchmark/bench_select.c
        benchmark/bench_update.c
        benchmark/bench_transaction.c
        benchmark/bench_pool.c)
    target_link_libraries(benchmark corm ${CORM_EXTRA_LIBS} pthread)
    set_target_properties(benchmark PROPERTIES EXCLUDE_FROM_ALL TRUE)

    add_custom_target(bench_all
        COMMAND ${CMAKE_BINARY_DIR}/benchmark
        DEPENDS benchmark
        COMMENT "Running CORM benchmark suite"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    # Fuzzer targets (compiled with -fsanitize=fuzzer)
    if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
        foreach(_fuzz fuzz_builder fuzz_dialect fuzz_validate fuzz_cache_codec fuzz_dsn)
            add_executable(${_fuzz} fuzzers/${_fuzz}.c)
            target_include_directories(${_fuzz} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
            target_link_libraries(${_fuzz} corm ${CORM_EXTRA_LIBS} pthread)
            set_target_properties(${_fuzz} PROPERTIES
                COMPILE_FLAGS "-fsanitize=fuzzer,address -fno-omit-frame-pointer"
                LINK_FLAGS "-fsanitize=fuzzer,address -fno-omit-frame-pointer"
                EXCLUDE_FROM_ALL TRUE
            )
        endforeach()
    endif()
endif()

# ── Installation ──
include(CMakePackageConfigHelpers)

set(_corm_pc_libs "-lpthread")
foreach(_lib IN LISTS CORM_EXTRA_LIBS)
    if(_lib STREQUAL "OpenSSL::SSL")
        list(APPEND _corm_pc_libs "-lssl")
    elseif(_lib STREQUAL "OpenSSL::Crypto")
        list(APPEND _corm_pc_libs "-lcrypto")
    elseif(_lib MATCHES "^-")
        list(APPEND _corm_pc_libs "${_lib}")
    elseif(IS_ABSOLUTE "${_lib}")
        get_filename_component(_lib_dir "${_lib}" DIRECTORY)
        get_filename_component(_lib_name "${_lib}" NAME_WE)
        string(REGEX REPLACE "^lib" "" _lib_name "${_lib_name}")
        if(NOT _lib_dir MATCHES "^(/usr/lib|/lib)")
            list(APPEND _corm_pc_libs "-L${_lib_dir}")
        endif()
        list(APPEND _corm_pc_libs "-l${_lib_name}")
    else()
        list(APPEND _corm_pc_libs "-l${_lib}")
    endif()
endforeach()
list(REMOVE_DUPLICATES _corm_pc_libs)
string(REPLACE ";" " " CORM_PC_LIBS_PRIVATE "${_corm_pc_libs}")

set(CORM_CONFIG_FIND_DEPS "")
if(REDIS_SSL_FOUND)
    set(CORM_CONFIG_FIND_DEPS "find_dependency(OpenSSL)")
endif()

file(RELATIVE_PATH CORM_PC_PREFIX_REL "/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/")
string(REGEX REPLACE "/$" "" CORM_PC_PREFIX_REL "${CORM_PC_PREFIX_REL}")

configure_file(corm.pc.in corm.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/corm.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

install(TARGETS corm EXPORT cormTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/corm DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT cormTargets
    FILE cormTargets.cmake
    NAMESPACE corm::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/corm
)

configure_package_config_file(cormConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/cormConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/corm
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/cormConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/cormConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/cormConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/corm
)
