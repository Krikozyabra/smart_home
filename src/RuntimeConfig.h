/** @file RuntimeConfig.h
 * @brief Параметры запуска консоли, хранилища и голосового тракта.
 */
#pragma once

#include "persistence/PersistenceConfig.h"

#ifdef SMART_HOME_HAS_VOICE
#include "audio/AudioConfig.h"
#include "audio/PlaybackConfig.h"
#include "nlu/NluConfig.h"
#include "oww/OwwConfig.h"
#include "stt/SttConfig.h"
#include "tts/TtsConfig.h"
#include "voice/VoiceConfig.h"
#include <optional>
#endif

#include <vector>

namespace smart_home::runtime {

#ifdef SMART_HOME_HAS_VOICE
/// Настройки одного голосового тракта, проверенные до создания моделей и PCM.
struct VoiceSettings {
    audio::AudioConfig capture;
    audio::PlaybackConfig playback;
    oww::OwwConfig oww;
    stt::SttConfig stt;
    nlu::NluConfig nlu;
    tts::TtsConfig tts;
    voice::VoiceConfig pipeline;
};
#endif

/// Владеет настройками одного запуска. Пустое поле voice выбирает консоль.
struct RuntimeConfig {
    persistence::PersistenceConfig persistence;
#ifdef SMART_HOME_HAS_VOICE
    std::optional<VoiceSettings> voice;
#endif
};

/** @brief Собирает и проверяет настройки до открытия баз, моделей и устройств.
 * @param argc Число элементов argv, включая имя программы. Допускается ноль.
 * @param argv Аргументы процесса. При нулевом argc допустим nullptr.
 * @param[out] logging_arguments Имя программы и аргументы для logging.
 * Указатели заимствуют строки argv. Запасное имя программы имеет статический
 * срок жизни.
 * @return Настройки с собственными копиями значений.
 * @throws std::invalid_argument При ошибке аргументов, файла или значений.
 * @pre Окружение процесса остаётся стабильным во время разбора.
 */
RuntimeConfig parseRuntimeConfig(int argc, const char *const argv[],
                                 std::vector<const char *> &logging_arguments);

} // namespace smart_home::runtime
