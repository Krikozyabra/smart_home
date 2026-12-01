option(SMART_HOME_BUILD_NLU "Build offline Russian natural language understanding" OFF)
if(NOT SMART_HOME_BUILD_NLU)
    return()
endif()

include(${PROJECT_SOURCE_DIR}/cmake/LlamaCpp.cmake)
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSON_C REQUIRED IMPORTED_TARGET json-c>=0.15)

add_library(smart_home_nlu STATIC
    src/ActionValidator.cpp
    src/CascadeNluEngine.cpp
    src/Clarification.cpp
    src/FastActions.cpp
    src/GrammarBuilder.cpp
    src/NluConfig.cpp
    src/RussianTextNorm.cpp
    src/Stage1FastRouter.cpp
    src/Stage2LlamaFallback.cpp
)
add_library(SmartHome::Nlu ALIAS smart_home_nlu)
target_include_directories(smart_home_nlu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(smart_home_nlu PUBLIC cxx_std_17)
set_target_properties(smart_home_nlu PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(smart_home_nlu PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(smart_home_nlu PUBLIC SmartHome::Common SmartHome::Devices
    PRIVATE SmartHome::OnnxRuntime SmartHome::Drivers SmartHome::Logging
            SmartHome::LlamaCpp PkgConfig::JSON_C)
