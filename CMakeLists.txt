cmake_minimum_required(VERSION 3.20)

project(smart_home
    VERSION 0.1.0
    LANGUAGES CXX C
)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

include(CTest)

option(BUILD_DOCS "Сборка документации" ON)
if(BUILD_DOCS)
    include(cmake/Docs.cmake)
endif()

add_subdirectory(common)
add_subdirectory(events)
add_subdirectory(platform)
include(cmake/Spdlog.cmake)
add_subdirectory(logging)
add_subdirectory(audio)
add_subdirectory(devices)
add_subdirectory(descriptors)
add_subdirectory(drivers)
add_subdirectory(registry)
add_subdirectory(command)
add_subdirectory(execution)
add_subdirectory(storage)
include(cmake/LadybugSDK.cmake)
add_subdirectory(ontology)
add_subdirectory(persistence)
add_subdirectory(device_management)
add_subdirectory(discovery)
add_subdirectory(mqtt)
add_subdirectory(actions)
add_subdirectory(cli)
include(cmake/OnnxRuntime.cmake)
add_subdirectory(oww)
add_subdirectory(stt)
add_subdirectory(tts)
add_subdirectory(nlu)
add_subdirectory(voice)

add_subdirectory(src)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
