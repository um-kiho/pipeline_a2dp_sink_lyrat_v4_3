# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# Fall back to repository-relative ADF path when ADF_PATH is not exported.
if("$ENV{ADF_PATH}" STREQUAL "")
	get_filename_component(ADF_PATH "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
else()
	set(ADF_PATH "$ENV{ADF_PATH}")
endif()
# ADF's top-level CMakeLists relies on ENV{ADF_PATH}, so publish the resolved path.
set(ENV{ADF_PATH} "${ADF_PATH}")

list(APPEND EXTRA_COMPONENT_DIRS "${ADF_PATH}/examples/player/pipeline_flash_tone/components/audio_flash_tone")

include(${ADF_PATH}/CMakeLists.txt)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(esp32_lyrat_v4_3_bt_sink)
