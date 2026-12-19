add_executable(device_tests DeviceTests.cpp)
target_link_libraries(device_tests PRIVATE SmartHome::Devices)
set_target_properties(device_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME device_tests COMMAND device_tests)

add_executable(command_dispatcher_tests
CommandDispatcherTests.cpp
)

target_link_libraries(command_dispatcher_tests PRIVATE
SmartHome::Registry
SmartHome::Drivers
SmartHome::Execution
)

add_test(
NAME command_dispatcher_tests
COMMAND command_dispatcher_tests
)

add_executable(storage_tests
StorageTests.cpp
)

target_link_libraries(storage_tests
SmartHome::Storage
SmartHome::DeviceManagement
)

add_test(
NAME storage_tests
COMMAND storage_tests
)

add_executable(sql_storage_tests
SQLStorageTests.cpp
)

target_link_libraries(sql_storage_tests
SmartHome::Storage
SmartHome::DeviceManagement
)

add_test(
NAME sql_storage_tests
COMMAND sql_storage_tests
)

add_executable(sqlite_dump_tests SQLiteDumpTests.cpp)
target_include_directories(sqlite_dump_tests PRIVATE ${PROJECT_SOURCE_DIR})
target_link_libraries(sqlite_dump_tests PRIVATE SmartHome::Storage SmartHome::Logging spdlog::spdlog)
set_target_properties(sqlite_dump_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME sqlite_dump_tests COMMAND sqlite_dump_tests)
set_tests_properties(sqlite_dump_tests PROPERTIES TIMEOUT 30)

add_executable(factories_tests
FactoriesTests.cpp
)

target_link_libraries(factories_tests
SmartHome::Drivers
SmartHome::Storage
)

add_test(
NAME factories_tests
COMMAND factories_tests
)

add_executable(drivers_zigbee_tests
    DriversZigbeeTests.cpp
    DriversZigbeeTopicsTests.cpp
    DriversZigbeeJsonTests.cpp
    DriversZigbeeIdentityTests.cpp
    DriversZigbeeExposesTests.cpp
    DriversZigbeeCommandsTests.cpp
    DriversZigbeeTelemetryTests.cpp
    DriversZigbeeReportsTests.cpp
)
target_compile_definitions(drivers_zigbee_tests PRIVATE
    ZIGBEE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/drivers/zigbee2mqtt")
target_include_directories(drivers_zigbee_tests PRIVATE ${PROJECT_SOURCE_DIR}/drivers/src)
target_link_libraries(drivers_zigbee_tests PRIVATE SmartHome::Drivers
    SmartHome::Execution SmartHome::Mqtt SmartHome::Registry PkgConfig::JSON_C)
add_test(NAME drivers_zigbee_tests COMMAND drivers_zigbee_tests)

add_executable(device_registry_tests
DeviceRegistryTests.cpp
)

target_link_libraries(device_registry_tests PRIVATE
SmartHome::Registry
SmartHome::Drivers
SmartHome::Devices
)

add_test(
NAME device_registry_tests
COMMAND device_registry_tests
)

add_executable(driver_factory_registry_tests
DriverFactoryRegistryTests.cpp
)

target_link_libraries(driver_factory_registry_tests PRIVATE
SmartHome::Registry
SmartHome::Drivers
)

add_test(
NAME driver_factory_registry_tests
COMMAND driver_factory_registry_tests
)

add_executable(device_manager_tests
DeviceManagerTests.cpp
)

target_link_libraries(device_manager_tests PRIVATE
SmartHome::Registry
SmartHome::Drivers
SmartHome::Storage
SmartHome::DeviceManagement
)

add_test(
NAME device_manager_tests
COMMAND device_manager_tests
)


add_executable(discovery_tests
    DiscoveryTests.cpp
)

target_link_libraries(discovery_tests PRIVATE
    SmartHome::Discovery
)

add_test(
    NAME discovery_tests
    COMMAND discovery_tests
)


add_executable(discovery_service_tests
    DiscoveryServiceTests.cpp
)

target_link_libraries(discovery_service_tests
    SmartHome::Discovery
    SmartHome::DeviceManagement
    SmartHome::Storage
    SmartHome::Drivers
    SmartHome::Registry
)

add_test(
    NAME discovery_service_tests
    COMMAND discovery_service_tests
)

add_executable(zigbee_discovery_tests
    Zigbee2MqttDiscoveryTests.cpp
    Zigbee2MqttSourceTests.cpp
    Zigbee2MqttRegistrationTests.cpp
)
target_compile_definitions(zigbee_discovery_tests PRIVATE
    ZIGBEE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/drivers/zigbee2mqtt")
target_link_libraries(zigbee_discovery_tests PRIVATE
    SmartHome::Discovery SmartHome::DeviceManagement SmartHome::Storage
    SmartHome::Registry SmartHome::Drivers)
set_target_properties(zigbee_discovery_tests PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME zigbee_discovery_tests COMMAND zigbee_discovery_tests)

add_executable(logging_tests LoggingTests.cpp)
target_include_directories(logging_tests PRIVATE ${PROJECT_SOURCE_DIR}/logging/src)
target_link_libraries(logging_tests PRIVATE SmartHome::Logging SmartHome::Discovery
    SmartHome::DeviceManagement SmartHome::Storage spdlog::spdlog)
add_test(NAME logging_tests COMMAND logging_tests)
add_test(NAME logging_cli_tests COMMAND ${CMAKE_COMMAND}
    -DSMART_HOME_EXE=$<TARGET_FILE:smart_home>
    -P ${CMAKE_CURRENT_SOURCE_DIR}/LoggingCliTests.cmake)

add_executable(cli_tests CliTests.cpp)
target_link_libraries(cli_tests PRIVATE SmartHome::Cli)
set_target_properties(cli_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(cli_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME cli_tests COMMAND cli_tests)

add_executable(events_tests EventsTests.cpp)
target_link_libraries(events_tests PRIVATE SmartHome::Events Threads::Threads)
set_target_properties(events_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(events_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME events_tests COMMAND events_tests)
set_tests_properties(events_tests PROPERTIES TIMEOUT 15)

add_executable(platform_tests PlatformTests.cpp)
target_link_libraries(platform_tests PRIVATE SmartHome::Platform Threads::Threads)
set_target_properties(platform_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(platform_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME platform_tests COMMAND platform_tests)
set_tests_properties(platform_tests PROPERTIES TIMEOUT 15)

add_executable(mqtt_tests MqttTests.cpp)
target_include_directories(mqtt_tests PRIVATE ${PROJECT_SOURCE_DIR}/mqtt/src)
target_link_libraries(mqtt_tests PRIVATE SmartHome::Mqtt Threads::Threads)
add_test(NAME mqtt_tests COMMAND mqtt_tests)
set_tests_properties(mqtt_tests PROPERTIES TIMEOUT 15)

add_executable(actions_tests ActionsTests.cpp)
add_executable(actions_mqtt_tests ActionsMqttTests.cpp)
foreach(action_test actions_tests actions_mqtt_tests)
    target_include_directories(${action_test} PRIVATE ${PROJECT_SOURCE_DIR}/actions/src)
    target_link_libraries(${action_test} PRIVATE SmartHome::Actions)
    set_target_properties(${action_test} PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ${action_test} COMMAND ${action_test})
    set_tests_properties(${action_test} PROPERTIES TIMEOUT 15)
endforeach()

option(SMART_HOME_MQTT_INTEGRATION_TESTS "Test MQTT against a temporary loopback broker" ON)
if(SMART_HOME_MQTT_INTEGRATION_TESTS AND UNIX)
    find_program(SMART_HOME_MOSQUITTO_EXECUTABLE NAMES mosquitto)
    if(SMART_HOME_MOSQUITTO_EXECUTABLE)
        add_executable(mqtt_integration_tests MqttIntegrationTests.cpp)
        target_link_libraries(mqtt_integration_tests PRIVATE SmartHome::Mqtt SmartHome::Actions
            SmartHome::Drivers SmartHome::Execution SmartHome::DeviceManagement Threads::Threads)
        set(MQTT_DEMO_TEST_ARGUMENT)
        if(TARGET smart_home_mqtt_demo)
            set(MQTT_DEMO_TEST_ARGUMENT $<TARGET_FILE:smart_home_mqtt_demo>)
        endif()
        add_test(NAME mqtt_integration_tests
            COMMAND mqtt_integration_tests ${SMART_HOME_MOSQUITTO_EXECUTABLE} ${MQTT_DEMO_TEST_ARGUMENT})
        set_tests_properties(mqtt_integration_tests PROPERTIES TIMEOUT 60)
    else()
        message(STATUS "Mosquitto broker executable not found; MQTT integration tests are disabled.")
    endif()
endif()

foreach(suite Config Storage Dump Concurrency)
    string(TOLOWER "${suite}" suite_lower)
    set(target "ontology_${suite_lower}_tests")
    add_executable(${target} Ontology${suite}Tests.cpp)
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/ontology/src)
    target_link_libraries(${target} PRIVATE SmartHome::Ontology Ladybug::SDK Threads::Threads)
    set_target_properties(${target} PROPERTIES CXX_STANDARD ${SMART_HOME_LADYBUG_CXX_STANDARD} CXX_STANDARD_REQUIRED ON)
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 60)
endforeach()

add_executable(oww_tests OwwTests.cpp)
target_link_libraries(oww_tests PRIVATE SmartHome::Oww)
set_target_properties(oww_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME oww_tests COMMAND oww_tests ${CMAKE_CURRENT_SOURCE_DIR}/oww/models)
set_tests_properties(oww_tests PROPERTIES TIMEOUT 30)

add_executable(oww_model_tests OwwModelTests.cpp)
target_link_libraries(oww_model_tests PRIVATE SmartHome::Oww)
set(SMART_HOME_OWW_TEST_MODEL "" CACHE FILEPATH "Optional trained binary OpenWakeWord ONNX classifier for smoke tests")
set(SMART_HOME_OWW_TEST_MELSPEC "" CACHE FILEPATH "Optional melspectrogram.onnx path; empty uses classifier directory")
set(SMART_HOME_OWW_TEST_EMBEDDING "" CACHE FILEPATH "Optional embedding_model.onnx path; empty uses classifier directory")
if(SMART_HOME_OWW_TEST_MODEL)
    add_test(NAME oww_model_tests COMMAND oww_model_tests "${SMART_HOME_OWW_TEST_MODEL}"
        "${SMART_HOME_OWW_TEST_MELSPEC}" "${SMART_HOME_OWW_TEST_EMBEDDING}")
    set_tests_properties(oww_model_tests PROPERTIES TIMEOUT 180)
endif()

if(TARGET SmartHome::Stt)
    add_executable(stt_tests SttTests.cpp)
    target_link_libraries(stt_tests PRIVATE SmartHome::Stt SmartHome::Platform)
    set_target_properties(stt_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME stt_tests COMMAND stt_tests "${CMAKE_CURRENT_SOURCE_DIR}/stt")
    set_tests_properties(stt_tests PROPERTIES TIMEOUT 60)

    add_executable(stt_model_tests SttModelTests.cpp)
    target_link_libraries(stt_model_tests PRIVATE SmartHome::Stt SmartHome::SherpaOnnx)
    set_target_properties(stt_model_tests PROPERTIES CXX_EXTENSIONS OFF)
    set(SMART_HOME_STT_TEST_MODEL "" CACHE FILEPATH "Optional GigaAM-v3 CTC ONNX model for STT benchmark")
    set(SMART_HOME_STT_TEST_TOKENS "" CACHE FILEPATH "GigaAM-v3 vocabulary for STT benchmark")
    set(SMART_HOME_STT_TEST_WAV "" CACHE FILEPATH "Reference mono PCM16 16 kHz WAV for STT benchmark")
    set(SMART_HOME_STT_TEST_EXPECTED_TEXT "" CACHE STRING "Optional expected substring of the STT transcript")
    if(SMART_HOME_STT_TEST_MODEL OR SMART_HOME_STT_TEST_TOKENS OR SMART_HOME_STT_TEST_WAV)
        if(NOT (SMART_HOME_STT_TEST_MODEL AND SMART_HOME_STT_TEST_TOKENS AND SMART_HOME_STT_TEST_WAV))
            message(FATAL_ERROR "Set SMART_HOME_STT_TEST_MODEL, SMART_HOME_STT_TEST_TOKENS and SMART_HOME_STT_TEST_WAV together.")
        endif()
        add_test(NAME stt_model_tests COMMAND stt_model_tests
            "${SMART_HOME_STT_TEST_MODEL}" "${SMART_HOME_STT_TEST_TOKENS}"
            "${SMART_HOME_STT_TEST_WAV}" "${SMART_HOME_STT_TEST_EXPECTED_TEXT}")
        set_tests_properties(stt_model_tests PROPERTIES TIMEOUT 300 LABELS model)
    endif()
endif()

if(TARGET SmartHome::Tts)
    add_executable(tts_tests TtsTests.cpp)
    target_link_libraries(tts_tests PRIVATE SmartHome::Tts SmartHome::Platform)
    set_target_properties(tts_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME tts_tests COMMAND tts_tests "${CMAKE_CURRENT_SOURCE_DIR}/tts/models")
    set_tests_properties(tts_tests PROPERTIES TIMEOUT 30)

    add_executable(tts_model_tests TtsModelTests.cpp)
    target_link_libraries(tts_model_tests PRIVATE SmartHome::Tts)
    set_target_properties(tts_model_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    set(SMART_HOME_TTS_TEST_MODEL "" CACHE FILEPATH "Optional trained Silero ONNX model for a TTS benchmark")
    set(SMART_HOME_TTS_TEST_TOKENS "" CACHE FILEPATH "Optional model-specific vocabulary for the TTS benchmark")
    if(SMART_HOME_TTS_TEST_MODEL)
        add_test(NAME tts_model_tests COMMAND tts_model_tests
            "${SMART_HOME_TTS_TEST_MODEL}" "${SMART_HOME_TTS_TEST_TOKENS}")
        set_tests_properties(tts_model_tests PROPERTIES TIMEOUT 300 LABELS model)
    endif()
endif()

if(TARGET SmartHome::Nlu)
    add_executable(nlu_tests NluTests.cpp)
    target_include_directories(nlu_tests PRIVATE ${PROJECT_SOURCE_DIR}/nlu/src)
    target_link_libraries(nlu_tests PRIVATE SmartHome::Nlu SmartHome::Platform)
    set_target_properties(nlu_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME nlu_tests COMMAND nlu_tests "${CMAKE_CURRENT_SOURCE_DIR}/nlu/encoder.onnx")
    set_tests_properties(nlu_tests PROPERTIES TIMEOUT 30)

    add_executable(nlu_model_tests NluModelTests.cpp)
    target_link_libraries(nlu_model_tests PRIVATE SmartHome::Nlu SmartHome::Platform)
    set_target_properties(nlu_model_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    set(SMART_HOME_NLU_TEST_ENCODER "" CACHE FILEPATH "Trained WordPiece ONNX encoder for the NLU benchmark")
    set(SMART_HOME_NLU_TEST_VOCAB "" CACHE FILEPATH "WordPiece vocabulary of the NLU test encoder")
    set(SMART_HOME_NLU_TEST_INTENTS "" CACHE FILEPATH "Intent prototypes for the NLU benchmark")
    set(SMART_HOME_NLU_TEST_GGUF "" CACHE FILEPATH "Chat GGUF model for the NLU benchmark")
    set(SMART_HOME_NLU_TEST_MIN_ACCURACY "0" CACHE STRING "Minimum exact-match accuracy, from 0 to 1")
    if(SMART_HOME_NLU_TEST_ENCODER OR SMART_HOME_NLU_TEST_VOCAB OR SMART_HOME_NLU_TEST_INTENTS OR SMART_HOME_NLU_TEST_GGUF)
        if(NOT (SMART_HOME_NLU_TEST_ENCODER AND SMART_HOME_NLU_TEST_VOCAB AND SMART_HOME_NLU_TEST_INTENTS AND SMART_HOME_NLU_TEST_GGUF))
            message(FATAL_ERROR "Set all four SMART_HOME_NLU_TEST_{ENCODER,VOCAB,INTENTS,GGUF} paths together.")
        endif()
        add_test(NAME nlu_model_tests COMMAND nlu_model_tests
            "${SMART_HOME_NLU_TEST_ENCODER}" "${SMART_HOME_NLU_TEST_VOCAB}"
            "${SMART_HOME_NLU_TEST_INTENTS}" "${SMART_HOME_NLU_TEST_GGUF}"
            "${SMART_HOME_NLU_TEST_MIN_ACCURACY}")
        set_tests_properties(nlu_model_tests PROPERTIES TIMEOUT 600 LABELS model)
    endif()
endif()

foreach(suite Config Capture Buffer Concurrency Playback)
    string(TOLOWER "${suite}" suite_lower)
    set(target "audio_${suite_lower}_tests")
    add_executable(${target} Audio${suite}Tests.cpp)
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/audio/src)
    target_link_libraries(${target} PRIVATE SmartHome::Audio Threads::Threads)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 20)
endforeach()
target_link_libraries(audio_concurrency_tests PRIVATE SmartHome::Logging spdlog::spdlog)
# Header-only format compatibility check; Audio itself has no OWW dependency.
target_include_directories(audio_config_tests PRIVATE ${PROJECT_SOURCE_DIR}/oww/include)

if(TARGET SmartHome::Voice)
    add_executable(voice_tests VoiceTests.cpp)
    target_link_libraries(voice_tests PRIVATE SmartHome::Voice Threads::Threads)
    set_target_properties(voice_tests PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_compile_options(voice_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME voice_tests COMMAND voice_tests)
    set_tests_properties(voice_tests PROPERTIES TIMEOUT 30)
endif()

set(SMART_HOME_AUDIO_TEST_DEVICE "" CACHE STRING "Explicit capture PCM for optional hardware tests")
if(SMART_HOME_AUDIO_TEST_DEVICE)
    add_executable(audio_alsa_tests AudioAlsaTests.cpp)
    target_link_libraries(audio_alsa_tests PRIVATE SmartHome::Audio Threads::Threads)
    add_test(NAME audio_alsa_tests COMMAND audio_alsa_tests "${SMART_HOME_AUDIO_TEST_DEVICE}")
    set_tests_properties(audio_alsa_tests PROPERTIES TIMEOUT 20 LABELS hardware)
endif()

if(TARGET smart_home_audio_oww_demo)
    add_test(NAME audio_oww_demo_help COMMAND smart_home_audio_oww_demo --help)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME audio_oww_demo_tests
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/AudioOwwDemoTests.py
                $<TARGET_FILE:smart_home_audio_oww_demo> ${CMAKE_CURRENT_SOURCE_DIR}/oww/models)
        set_tests_properties(audio_oww_demo_tests PROPERTIES TIMEOUT 60)
    endif()
endif()

set(persistence_suites StateStore GenerationManager Worker)
set(persistence_targets state_store generation_manager worker)
foreach(suite target IN ZIP_LISTS persistence_suites persistence_targets)
    set(test_target persistence_${target}_tests)
    add_executable(${test_target} Persistence${suite}Tests.cpp)
    target_link_libraries(${test_target} PRIVATE SmartHome::Persistence SmartHome::Storage)
    set_target_properties(${test_target} PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ${test_target} COMMAND ${test_target})
    set_tests_properties(${test_target} PROPERTIES TIMEOUT 30)
endforeach()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
if(TARGET smart_home_voice_demo)
    add_test(NAME voice_demo_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/VoiceDemoTests.py
            $<TARGET_FILE:smart_home_voice_demo> ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(voice_demo_tests PROPERTIES TIMEOUT 30)
endif()

# The test executable uses the instrumented persistence library.
add_runtime_app(runtime_test_app smart_home_runtime_testing SmartHome::PersistenceTesting ON)
add_executable(runtime_config_tests RuntimeConfigTests.cpp)
target_link_libraries(runtime_config_tests PRIVATE smart_home_runtime_testing
    SmartHome::PersistenceTesting SmartHome::Platform SmartHome::Drivers
    $<TARGET_NAME_IF_EXISTS:SmartHome::Voice>)
set_target_properties(runtime_config_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
add_test(NAME runtime_config_tests COMMAND runtime_config_tests)
function(add_runtime_zigbee_test name source)
    add_executable(${name} ${source})
    target_compile_definitions(${name} PRIVATE
        ZIGBEE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/drivers/zigbee2mqtt")
    target_link_libraries(${name} PRIVATE smart_home_runtime_testing
        SmartHome::PersistenceTesting SmartHome::Cli SmartHome::Platform SmartHome::Events
        SmartHome::Discovery SmartHome::Execution SmartHome::Drivers SmartHome::Mqtt
        SmartHome::Logging $<TARGET_NAME_IF_EXISTS:SmartHome::Voice>)
    target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(${name} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()
add_runtime_zigbee_test(runtime_zigbee_controller_tests RuntimeZigbeeControllerTests.cpp)
add_runtime_zigbee_test(runtime_zigbee_session_tests RuntimeZigbeeSessionTests.cpp)
if(TARGET mqtt_integration_tests)
    find_program(SMART_HOME_MOSQUITTO_PUB NAMES mosquitto_pub)
    find_program(SMART_HOME_MOSQUITTO_SUB NAMES mosquitto_sub)
    if(SMART_HOME_MOSQUITTO_PUB AND SMART_HOME_MOSQUITTO_SUB)
        add_test(NAME runtime_zigbee_integration_tests
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/RuntimeZigbeeTests.py
                $<TARGET_FILE:runtime_test_app> ${SMART_HOME_MOSQUITTO_EXECUTABLE}
                ${SMART_HOME_MOSQUITTO_PUB} ${SMART_HOME_MOSQUITTO_SUB})
        set_tests_properties(runtime_zigbee_integration_tests PROPERTIES TIMEOUT 120)
    endif()
endif()
if(TARGET SmartHome::Voice)
    add_executable(runtime_voice_tests RuntimeVoiceTests.cpp)
    target_link_libraries(runtime_voice_tests PRIVATE smart_home_runtime_testing
        SmartHome::Voice SmartHome::PersistenceTesting SmartHome::Cli
        SmartHome::Platform SmartHome::Discovery SmartHome::Execution Threads::Threads)
    target_compile_options(runtime_voice_tests PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(runtime_voice_tests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME runtime_voice_tests COMMAND runtime_voice_tests "${CMAKE_CURRENT_SOURCE_DIR}/nlu/encoder.onnx")
    set_tests_properties(runtime_voice_tests PROPERTIES TIMEOUT 30)
endif()
foreach(suite console persistence events failures)
    add_test(NAME runtime_${suite}_tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/RuntimeTests.py
            $<TARGET_FILE:runtime_test_app> ${suite})
    set_tests_properties(runtime_${suite}_tests PROPERTIES TIMEOUT 120)
endforeach()
