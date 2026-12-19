# Internal implementation shared by the production executable and the fault-injection build.
function(add_runtime_app app implementation persistence testing)
    set(src "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    add_library(${implementation} STATIC
        ${src}/RuntimeConfig.cpp ${src}/RuntimeStore.cpp
        ${src}/DeviceController.cpp ${src}/ZigbeeRuntime.cpp ${src}/RuntimeApp.cpp)
    target_include_directories(${implementation} PUBLIC "${src}")
    set(config_dependencies ${persistence} SmartHome::Mqtt SmartHome::Drivers)
    if(TARGET SmartHome::Voice)
        target_sources(${implementation} PRIVATE
            ${src}/ActionSettings.cpp ${src}/ActionPlanExecutor.cpp
            ${src}/DeviceControllerVoice.cpp ${src}/RussianReplyFormatter.cpp
            ${src}/VoiceOrchestrator.cpp ${src}/VoiceRuntimeStack.cpp)
        # RuntimeConfig and the internal orchestration tests use the module's configuration types.
        list(APPEND config_dependencies SmartHome::Voice SmartHome::Actions)
        target_link_libraries(${implementation} PRIVATE SmartHome::ActionJson OpenSSL::Crypto)
        target_compile_definitions(${implementation} PUBLIC SMART_HOME_HAS_VOICE=1)
    endif()
    target_link_libraries(${implementation} PRIVATE ${config_dependencies}
        SmartHome::DeviceManagement SmartHome::Discovery SmartHome::Execution
        SmartHome::Cli SmartHome::Platform SmartHome::Events SmartHome::Logging)
    if(testing)
        target_include_directories(${implementation} PRIVATE ${PROJECT_SOURCE_DIR}/persistence/src)
        target_compile_definitions(${implementation} PRIVATE SMART_HOME_RUNTIME_TESTING=1)
    endif()
    add_executable(${app} ${src}/main.cpp)
    target_link_libraries(${app} PRIVATE ${implementation} ${config_dependencies} SmartHome::Logging)
    foreach(target ${implementation} ${app})
        set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endforeach()
endfunction()

add_runtime_app(smart_home smart_home_runtime SmartHome::Persistence ${SMART_HOME_RUNTIME_TESTING})

option(SMART_HOME_BUILD_MQTT_DEMO "Build the standalone MQTT read/write demo" ON)
if(SMART_HOME_BUILD_MQTT_DEMO)
    add_executable(smart_home_mqtt_demo mqtt_demo.cpp)
    target_link_libraries(smart_home_mqtt_demo PRIVATE SmartHome::Mqtt SmartHome::Logging)
    set_target_properties(smart_home_mqtt_demo PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_compile_options(smart_home_mqtt_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(SMART_HOME_BUILD_AUDIO_OWW_DEMO "Build the audio/OpenWakeWord console demo" ON)
if(SMART_HOME_BUILD_AUDIO_OWW_DEMO)
    add_executable(smart_home_audio_oww_demo audio_oww_demo.cpp)
    target_link_libraries(smart_home_audio_oww_demo PRIVATE SmartHome::Audio SmartHome::Oww)
    set_target_properties(smart_home_audio_oww_demo PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_compile_options(smart_home_audio_oww_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(SMART_HOME_BUILD_VOICE_DEMO "Build the one-shot OWW/STT/TTS voice demo" OFF)
if(SMART_HOME_BUILD_VOICE_DEMO)
    if(NOT TARGET SmartHome::Stt OR NOT TARGET SmartHome::Tts)
        message(FATAL_ERROR "The voice demo requires SMART_HOME_BUILD_STT=ON and SMART_HOME_BUILD_TTS=ON.")
    endif()
    find_package(ALSA REQUIRED)
    add_executable(smart_home_voice_demo voice_demo.cpp)
    target_link_libraries(smart_home_voice_demo PRIVATE
        SmartHome::Audio SmartHome::Oww SmartHome::Stt SmartHome::Tts ALSA::ALSA)
    set_target_properties(smart_home_voice_demo PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_compile_options(smart_home_voice_demo PRIVATE -Wall -Wextra -Wpedantic)
endif()
