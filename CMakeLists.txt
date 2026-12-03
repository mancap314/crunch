cmake_minimum_required(VERSION 3.20)
project(crunch VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(CRUNCH_ENABLE_NATIVE_SIMD "Enable -march=native for maximum local SIMD performance" ON)
option(CRUNCH_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CRUNCH_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(CRUNCH_ENABLE_FUZZERS "Build libFuzzer harnesses (requires Clang)" OFF)
option(CRUNCH_BUILD_TESTS "Build crunch unit and integration tests" ON)
option(CRUNCH_BUILD_BENCHES "Build crunch microbenchmarks" ON)
option(CRUNCH_BUILD_EXAMPLES "Build crunch example programs" ON)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
pkg_check_modules(EXPAT REQUIRED IMPORTED_TARGET expat)
pkg_check_modules(MINIZIP REQUIRED IMPORTED_TARGET minizip)
pkg_check_modules(LIBPQ QUIET IMPORTED_TARGET libpq)

add_library(crunch STATIC
    src/core.c
    src/chain.c
    src/column.c
    src/expr.c
    src/thread_pool.c
    src/arrange.c
    src/groupby.c
    src/pivot.c
    src/join.c
    src/window.c
    src/optimize.c
    src/io_csv.c
    src/io_sqlite.c
    src/io_postgres.c
    src/io_xlsx.c
    src/io_parquet.c
    src/df.c
)

target_include_directories(crunch
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(crunch
    PUBLIC
        Threads::Threads
        m
        PkgConfig::SQLITE3
        PkgConfig::ZSTD
        PkgConfig::ZLIB
        PkgConfig::EXPAT
        PkgConfig::MINIZIP
)

if(LIBPQ_FOUND)
    target_compile_definitions(crunch PRIVATE CR_HAVE_LIBPQ=1)
    target_link_libraries(crunch PUBLIC PkgConfig::LIBPQ)
endif()

target_compile_options(crunch PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wshadow
    -Wstrict-prototypes
    -Wmissing-prototypes
    $<$<C_COMPILER_ID:Clang>:-Wno-dollar-in-identifier-extension>
)

if(CRUNCH_ENABLE_NATIVE_SIMD)
    target_compile_options(crunch PRIVATE -march=native)
endif()

if(CRUNCH_ENABLE_SANITIZERS)
    target_compile_options(crunch PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(crunch PUBLIC -fsanitize=address,undefined)
elseif(CRUNCH_ENABLE_TSAN)
    target_compile_options(crunch PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(crunch PUBLIC -fsanitize=thread)
elseif(CRUNCH_ENABLE_FUZZERS)
    target_compile_options(crunch PUBLIC -fsanitize=fuzzer-no-link,address -fno-omit-frame-pointer)
    target_link_options(crunch PUBLIC -fsanitize=address)
endif()

if(CRUNCH_BUILD_TESTS)
    enable_testing()

    foreach(t IN ITEMS test_phase0 test_phase1 test_phase2 test_phase3 test_tsan)
        add_executable(${t} tests/${t}.c)
        target_link_libraries(${t} PRIVATE crunch)
        target_compile_options(${t} PRIVATE
            -Wall -Wextra -Werror
            $<$<C_COMPILER_ID:Clang>:-Wno-dollar-in-identifier-extension>
        )
    endforeach()

    add_test(NAME phase0_smoke COMMAND test_phase0)
    add_test(NAME phase1_verbs COMMAND test_phase1)
    add_test(NAME phase2_io COMMAND test_phase2)
    add_test(NAME phase3_opt_joins_win COMMAND test_phase3)
    add_test(NAME phase4_tsan_stress COMMAND test_tsan)
endif()

if(CRUNCH_BUILD_BENCHES)
    foreach(b IN ITEMS bench_phase0 bench_phase1 bench_phase2 bench_phase3 bench_phase4 bench_cmp_crunch)
        add_executable(${b} benches/${b}.c)
        target_link_libraries(${b} PRIVATE crunch)
        target_compile_options(${b} PRIVATE
            -Wall -Wextra -Werror
            $<$<C_COMPILER_ID:Clang>:-Wno-dollar-in-identifier-extension>
        )
        if(CRUNCH_ENABLE_NATIVE_SIMD)
            target_compile_options(${b} PRIVATE -march=native)
        endif()
    endforeach()
endif()

if(CRUNCH_BUILD_EXAMPLES)
    foreach(ex IN ITEMS 01_dplyr_pipeline 02_joins_and_windows 03_pivots 04_io_etl)
        add_executable(example_${ex} example/${ex}.c)
        target_link_libraries(example_${ex} PRIVATE crunch)
        target_compile_options(example_${ex} PRIVATE
            -Wall -Wextra -Werror
            $<$<C_COMPILER_ID:Clang>:-Wno-dollar-in-identifier-extension>
        )
    endforeach()
endif()

if(CRUNCH_ENABLE_FUZZERS)
    foreach(fz IN ITEMS fuzz_csv fuzz_xlsx fuzz_parquet)
        add_executable(${fz} fuzz/${fz}.c)
        target_link_libraries(${fz} PRIVATE crunch)
        target_compile_options(${fz} PRIVATE
            -Wall -Wextra -Werror -fsanitize=fuzzer,address
            $<$<C_COMPILER_ID:Clang>:-Wno-dollar-in-identifier-extension>
        )
        target_link_options(${fz} PRIVATE -fsanitize=fuzzer,address)
    endforeach()
endif()
