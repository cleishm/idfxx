# Link options for the test app while these tests are in it (see tests/CMakeLists.txt).
# simulated_driver_test.cpp defines the wrappers, which simulate the driver's transaction queue.
set(test_link_options
    "-Wl,--wrap=spi_device_queue_trans"
    "-Wl,--wrap=spi_device_get_trans_result"
    "-Wl,--wrap=spi_device_polling_transmit"
)
