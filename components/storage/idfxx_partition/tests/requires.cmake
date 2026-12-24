# Components that these tests use beyond idfxx_partition's own dependencies, for the filtered test
# app (see tests/CMakeLists.txt). The tests register a partition on the main flash chip.
set(test_requires spi_flash)
