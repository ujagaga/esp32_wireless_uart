cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS ../common/wu_link ../common/wu_ota)
# App version = FW_VERSION in main/config.h. OTA checks it in a downloaded image before flashing.
file(STRINGS main/config.h FW_VERSION_LINE REGEX "^#define FW_VERSION ")
string(REGEX MATCH "[0-9]+" PROJECT_VER "${FW_VERSION_LINE}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS main/config.h)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wu_dongle)
