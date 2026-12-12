# Unit tests. The core sources (util, config, presets, ring) have no
# GTK/GL/PipeWire dependencies, so this target builds and runs anywhere.

set(TEST_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/util.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/config.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/presets.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/ring.c)

function(milkdrop_test name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_compile_options(${name} PRIVATE
        -Wall -Wextra -Wshadow -Wpointer-arith -Wstrict-prototypes
        -Wmissing-prototypes)
    target_link_libraries(${name} PRIVATE pthread)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

milkdrop_test(test_ring test_ring.c ${TEST_SOURCES})
milkdrop_test(test_util test_util.c ${TEST_SOURCES})
milkdrop_test(test_config test_config.c ${TEST_SOURCES})
milkdrop_test(test_presets test_presets.c ${TEST_SOURCES})