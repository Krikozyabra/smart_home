find_package(PkgConfig REQUIRED)
pkg_check_modules(MOSQUITTO REQUIRED IMPORTED_TARGET libmosquitto>=2.0)

# JSON implementation shared privately by providers, NLU and runtime.
add_library(smart_home_action_json STATIC json/ActionJson.cpp)
add_library(SmartHome::ActionJson ALIAS smart_home_action_json)
target_include_directories(smart_home_action_json PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/json)
target_compile_features(smart_home_action_json PUBLIC cxx_std_17)
target_link_libraries(smart_home_action_json PUBLIC PkgConfig::JSON_C)
set_target_properties(smart_home_action_json PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(smart_home_action_json PRIVATE -Wall -Wextra -Wpedantic)

add_library(smart_home_actions STATIC
    src/ActionCatalog.cpp
    src/ActionRegistry.cpp
    src/BuiltinActions.cpp
    src/MqttActions.cpp
)
add_library(SmartHome::Actions ALIAS smart_home_actions)
target_include_directories(smart_home_actions PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(smart_home_actions PUBLIC cxx_std_17)
target_link_libraries(smart_home_actions
    PUBLIC SmartHome::Devices SmartHome::Mqtt
    PRIVATE SmartHome::ActionJson PkgConfig::MOSQUITTO)
set_target_properties(smart_home_actions PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(smart_home_actions PRIVATE -Wall -Wextra -Wpedantic)
