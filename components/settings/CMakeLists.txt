idf_component_register(SRCS "settings.c" INCLUDE_DIRS "include" REQUIRES nvs_flash i18n)

# Default Wi-Fi (local builds only): secrets.local in the project root, outside git.
# A release build (tools/release.ps1 sets ESP_TRACKER_RELEASE=1) must never contain it: the binary is published.
set(_secrets "${PROJECT_DIR}/secrets.local")
if(EXISTS "${_secrets}" AND NOT "$ENV{ESP_TRACKER_RELEASE}" STREQUAL "1")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_secrets}")
    file(STRINGS "${_secrets}" _lines)
    foreach(_l ${_lines})
        if(_l MATCHES "^WIFI_SSID=(.*)$")
            set(_ssid "${CMAKE_MATCH_1}")
        elseif(_l MATCHES "^WIFI_PASS=(.*)$")
            set(_pass "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(_ssid)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE DEFAULT_WIFI_SSID="${_ssid}" DEFAULT_WIFI_PASS="${_pass}")
    endif()
endif()
