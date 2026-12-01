option(SMART_HOME_BUILD_VOICE "Build the asynchronous voice pipeline" OFF)
if(NOT SMART_HOME_BUILD_VOICE)
    return()
endif()

if(NOT TARGET SmartHome::Stt OR NOT TARGET SmartHome::Nlu OR NOT TARGET SmartHome::Tts)
    message(FATAL_ERROR
        "Voice requires SMART_HOME_BUILD_STT=ON, SMART_HOME_BUILD_NLU=ON and SMART_HOME_BUILD_TTS=ON.")
endif()

find_package(Threads REQUIRED)

add_library(smart_home_voice STATIC
    src/VoiceConfig.cpp
    src/VoicePipeline.cpp
    src/VadStateMachine.cpp
    src/TtsPhraseCache.cpp)
add_library(SmartHome::Voice ALIAS smart_home_voice)
target_include_directories(smart_home_voice PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(smart_home_voice PUBLIC cxx_std_17)
set_target_properties(smart_home_voice PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(smart_home_voice PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(smart_home_voice
    PUBLIC SmartHome::Audio SmartHome::Oww SmartHome::Stt SmartHome::Nlu
        SmartHome::Tts SmartHome::Events
    PRIVATE SmartHome::Logging Threads::Threads)
