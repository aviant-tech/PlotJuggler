# the DRS parachute log decoder, shared with the FMS toolbox
add_library(drs_log STATIC drs_log.h drs_log.cpp drs_log_series.h drs_log_series.cpp)
set_target_properties(drs_log PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(drs_log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(drs_log PUBLIC Qt5::Core plotjuggler_base)

add_library(DataLoadBinLog SHARED dataload_bin_log.h dataload_bin_log.cpp)

target_link_libraries(DataLoadBinLog PRIVATE Qt5::Widgets Qt5::Xml plotjuggler_base drs_log)

target_compile_definitions(DataLoadBinLog PRIVATE QT_PLUGIN)

install(TARGETS DataLoadBinLog DESTINATION ${PJ_PLUGIN_INSTALL_DIRECTORY})
