# Link options for the test app while these tests are in it (see tests/CMakeLists.txt).
# ds18x20_test.cpp defines the wrapper, which simulates a bus with a given number of devices.
set(test_link_options "-Wl,--wrap=ds18x20_scan_devices")
