# jcl-settings-web: browser settings page generated from jcl-settings. ESP-IDF.
cmake_minimum_required(VERSION 3.19)
if(ESP_PLATFORM)
    idf_component_register(SRCS "src/jcl_settings_web.c"
                           INCLUDE_DIRS "include"
                           REQUIRES jcl-settings jcl-json jcl-esp-base jcl-devrpc jcl-esp-connect esp_http_server)
    if(NOT CMAKE_BUILD_EARLY_EXPANSION)
        # The page, gzipped when CMake runs (again whenever it changes), linked into flash.
        set(page "${CMAKE_CURRENT_LIST_DIR}/web/index.html")
        set(gz "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${page}")
        file(ARCHIVE_CREATE OUTPUT "${gz}" PATHS "${page}" FORMAT raw COMPRESSION GZip COMPRESSION_LEVEL 9)
        target_add_binary_data(${COMPONENT_LIB} "${gz}" BINARY)
    endif()
    return()
endif()
