# Components that some chips can't build, because they need hardware that the chip does not have.
# Each of them lists the same chips under targets in its idf_component.yml. If the build includes
# one of them on another chip, the component manager rejects the whole project.
#
# The top-level CMakeLists.txt excludes these components from the build, and tests/CMakeLists.txt
# leaves them and their tests out of the test app.

# Chips that have Wi-Fi
set(IDFXX_TARGETS_idfxx_wifi esp32 esp32s2 esp32s3 esp32c2 esp32c3 esp32c5 esp32c6 esp32c61)

# Chips that have the RMT peripheral. idfxx_dht reads the sensor with it.
set(IDFXX_TARGETS_idfxx_rmt esp32 esp32s2 esp32s3 esp32c3 esp32c5 esp32c6 esp32h2 esp32p4)
set(IDFXX_TARGETS_idfxx_dht ${IDFXX_TARGETS_idfxx_rmt})

# Chips that have RTC memory. idfxx_persistent_log keeps its newest lines there across resets and
# deep sleep.
set(IDFXX_TARGETS_idfxx_persistent_log
    esp32 esp32s2 esp32s3 esp32c3 esp32c5 esp32c6 esp32h2 esp32p4)

# Sets <out> to the components that <target> can't build
function(idfxx_unavailable_components out target)
    set(_unavailable)
    foreach(_component idfxx_wifi idfxx_rmt idfxx_dht idfxx_persistent_log)
        if(NOT target IN_LIST IDFXX_TARGETS_${_component})
            list(APPEND _unavailable ${_component})
        endif()
    endforeach()
    set(${out} ${_unavailable} PARENT_SCOPE)
endfunction()
