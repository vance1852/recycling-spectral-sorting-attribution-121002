cmake_minimum_required(VERSION 3.16)
project(FixtureIntegrity LANGUAGES CXX)
enable_testing()
add_test(NAME bench_1 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_alpha.txt")
add_test(NAME bench_2 COMMAND sh -c "exec \"$1\" < \"$2\"" _ "${CMAKE_CURRENT_SOURCE_DIR}/devices/bench.elf" "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_beta.txt")
add_executable(fixture_probe fixture_probe.cpp)
target_compile_features(fixture_probe PRIVATE cxx_std_17)
add_test(NAME tables COMMAND fixture_probe "${CMAKE_CURRENT_SOURCE_DIR}/config/board_windows.csv")

add_executable(sort_settle src/sort_settle.cpp)
target_compile_features(sort_settle PRIVATE cxx_std_17)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sort_settle PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME sort_settle_alpha
    COMMAND sort_settle
        --profiles "${CMAKE_CURRENT_SOURCE_DIR}/config/calibration_profiles.csv"
        --boards "${CMAKE_CURRENT_SOURCE_DIR}/config/board_windows.csv"
        --archive "${CMAKE_CURRENT_SOURCE_DIR}/config/archive.csv"
        --next "${CMAKE_CURRENT_SOURCE_DIR}/config/next_lots.csv"
        --reacquire "${CMAKE_CURRENT_SOURCE_DIR}/config/reacquire.csv"
        --detector "${CMAKE_CURRENT_SOURCE_DIR}/combinations/detector.csv"
        --inventory "${CMAKE_CURRENT_SOURCE_DIR}/combinations/batch_inventory.csv"
        --receipts "${CMAKE_CURRENT_SOURCE_DIR}/combinations/external_receipts.csv"
        --lot "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_alpha.txt"
        --lot "${CMAKE_CURRENT_SOURCE_DIR}/cases/lot_beta.txt")

# Full evidence-integrity verification: bench replay + tool completion in one
# run, with exit/stdout preservation, input hashing and resource ceilings.
add_test(NAME full_verification
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify.sh"
            "${CMAKE_CURRENT_SOURCE_DIR}"
            "$<TARGET_FILE_DIR:sort_settle>")
