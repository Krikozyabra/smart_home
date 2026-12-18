# План реализации модуля voice

Статус — программные тесты на Raspberry Pi пройдены. Аппаратная приёмка
ReSpeaker и AUX не пройдена. См. [протокол от 14.12.2026](stand-2026-12-14.md).
Основание: [spec.md](spec.md), [design.md](design.md), `AGENTS.md`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), CMake 3.20+, публичный API C++17.

---

## 1. Соответствие требованиям спецификации

| Требование | Реализация | Способ проверки |
|---|---|---|
| **VC-001** | `VoiceConfig` (`vad_energy_threshold`, `vad_onset_frames`, `post_playback_guard_ms`, `turn_response_timeout_ms`, `cached_phrases`) и `validateConfig()` | Юнит-тесты порогов, тайм-аутов, кратности 80 мс, `1..30` с, UTF-8 в `cached_phrases` |
| **VC-002** | `VoicePipeline` с явной инъекцией зависимостей, проверкой аудиоформатов в `start()` и `stop()` | Тесты повторных `start`/`stop`, несовместимых форматов `capture`/`playback`, отсутствия автозапуска в конструкторе |
| **VC-003** | Цикл чтения `IAudioCapture::snapshot()` на `condition_variable`, `rethrowIfFailed()`, вызов `OWW-006` `reset()` при разрыве/новом сеансе | Тесты смены `session_id`, пропуска `sequence`, `rethrowIfFailed()` и переноса pre-roll |
| **VC-004** | `VadStateMachine` (подтверждение `vad_onset_frames`, запись >5 с до тишины, потолок RAM) | Тесты фильтрации щелчков, короткой (<5 с), длинной (>5 с) речи и усечения по `max_utterance_seconds` |
| **VC-005** | Последовательный `STT -> NLU` и `Reactor::post(VoiceTurnCompletedEvent)` с `turn_id` | Тест пустого STT (пропуск NLU, отмена `Clarify` при активном уточнении) и доставки результата на поток `Reactor` |
| **VC-006** | `ProcessingTurn` с `completeTurn(turn_id)` / `turn_response_timeout_ms` и `WaitingClarifyOnset` после озвучивания вопроса `Clarify` | Тесты `turn_id`-рукопожатия, тайм-аута ответа `Reactor`, быстрого ответа, ответа >5 с и `VoiceClarifyTimedOutEvent` |
| **VC-007** | `Playback Worker` + `TtsPhraseCache` (предсинтез в `start()`) + `IAudioPlayback` | Тест использования кэша без вызова `ITtsSynthesizer::synthesize()` |
| **VC-008** | Полудуплексный `echo_guard` на всю очередь, перемотка кольца, `post_playback_guard_ms` и `wake_word.reset()` | Тест подавления срабатывания OWW/VAD на буферизованных во время TTS кадрах эха |
| **VC-009** | `VoiceErrorEvent`, вызов `playback_.stop()` / `capture_.stopContinuous()` в `stop()` и `noexcept` деструктор | Тесты отказа захвата/воспроизведения/моделей и немедленного прерывания долгого воспроизведения |

---

## 2. Последовательность работ (Work Breakdown Structure)

### Шаг 1: Предварительные зависимости
- [x] 1.1. Реализовать расширение `audio` (`AM-004`: `IAudioPlayback`, `AlsaAudioPlayback`).
- [x] 1.2. Реализовать расширение `oww` (`OWW-006`: `IOpenWakeWord::reset()`).
- [x] 1.3. Реализовать модуль `nlu` (`SmartHome::Nlu`).

### Шаг 2: Каркас модуля `voice` и CMake
- [x] 2.1. Создать `voice/CMakeLists.txt` (`SmartHome::Voice`, флаг `SMART_HOME_BUILD_VOICE`, C++17, `-Wall -Wextra -Wpedantic`).
- [x] 2.2. Подключить `voice` в корневой `CMakeLists.txt` и добавить `voice` и `specs/voice` в `cmake/Docs.cmake`.

### Шаг 3: Публичные заголовки и внутренние компоненты
- [x] 3.1. Создать `voice/include/voice/VoiceConfig.h` и `voice/src/VoiceConfig.cpp`.
- [x] 3.2. Создать `voice/include/voice/VoiceTypes.h` (состояния и события `EventBus`).
- [x] 3.3. Создать `voice/include/voice/VoicePipeline.h` с русской Doxygen-документацией (включая `completeTurn`, `setAmbiguityPolicy`, `speak`).
- [x] 3.4. Реализовать `VadStateMachine.h/.cpp` (буфер предзаписи, оценка RMS 80 мс кадра, подтверждение `vad_onset_frames`, счётчик тишины `vad_silence_hangover_ms`, жёсткий лимит `max_utterance_seconds`).
- [x] 3.5. Реализовать `TtsPhraseCache.h/.cpp` и `VoicePipeline.cpp` (два рабочих потока, полудуплексная блокировка со сбросом кольца и `post_playback_guard_ms`, взаимодействие с `Reactor`/`EventBus`, безопасный `stop()`).

### Шаг 4: Автоматические тесты
- [x] 4.1. Создать `tests/VoiceTests.cpp` с детерминированными фейковыми реализациями всех зависимостей (`IAudioCapture`, `IAudioPlayback`, `IOpenWakeWord`, `ISttRecognizer`, `INluEngine`, `ITtsSynthesizer`).
- [x] 4.2. Зарегистрировать `voice_tests` в `tests/CMakeLists.txt` с тайм-аутом CTest.
- [x] 4.3. Выполнить прогон под ThreadSanitizer и AddressSanitizer/UBSan.

---

## 3. План верификации

```sh
cmake -B build -S . \
  -DSMART_HOME_BUILD_STT=ON -DSMART_HOME_BUILD_TTS=ON \
  -DSMART_HOME_BUILD_NLU=ON -DSMART_HOME_BUILD_VOICE=ON
cmake --build build -j 4
ctest --test-dir build --output-on-failure
cmake --build build --target docs
clang-format --dry-run --Werror voice/include/voice/*.h voice/src/*.h voice/src/*.cpp tests/VoiceTests.cpp
git diff --check
```

В сборке с Voice, STT, NLU и TTS прошли все 42 теста CTest. `voice_tests`
и `audio_playback_tests` прошли по 12 повторных запусков и прогоны под
ASan/UBSan и TSan. Цель `docs`, проверка форматирования и `git diff --check`
завершились успешно.

## 4. Проверка физических микрофонов ReSpeaker 2-Mics и динамика на AUX

[Команды для Raspberry Pi 4B, действия у стенда и протокол проверки](respeaker-2mic-plan.md).
При повторной проверке после изменения схемы выполнить все пять проб.
Их можно выполнить до сборки приложения, без моделей. Нужен человек у стенда. Перед началом сверить
ревизию платы, устройства ALSA и подключение к разъёму 3,5 мм ReSpeaker.

- [ ] **Динамик.** Проиграть две ноты трижды. На самой колонке выключить
  звук для второй пробы. Услышать ноты только в первой и третьей пробах.
- [ ] **Левый микрофон.** Поднести источник звука слева, определить канал
  по изменению уровня относительно фона и прослушать его отдельно.
- [ ] **Правый микрофон.** Перенести тот же источник вправо, проверить
  смену более громкого канала и разборчивость речи. Повторить в обратном порядке.
- [ ] **Живая речь.** Дважды записать голос в моно 16 кГц с разными
  парами цифр. Услышать обе фразы без искажений на подключённом динамике.
- [ ] **Одновременная работа.** Во время записи 16 кГц воспроизвести
  ноты 24 кГц при выключенном и включённом звуке колонки. В записи ноты
  должны появиться только во второй пробе.

В протоколе указать результат каждой строки отдельно. Если карта отдаёт
только моно, раздельная работа микрофонов остаётся неподтверждённой.

### Отдельная проверка приложения после сборки

С теми же устройствами ALSA проверить кадры по 80 мс, штатный голосовой
цикл, защиту от эха, остановку и повторный запуск. С реальными моделями
(`nafanya.onnx`, `GigaAM-v3`, `Silero`, `rubert-tiny2` / `Qwen2.5-0.5B`)
отдельно измерить загрузку CPU, потребление RAM и задержки на Raspberry Pi 4B.

## Передача срока ответа

- [x] Для VC-010 добавить `response_deadline` последним полем события
  в `VoiceTypes.h` с инициализатором для совместимости с агрегатами.
  В `offerTurn` скопировать существующий `turn_deadline_` при установке
  `active_turn_` под тем же mutex до `post`. Не менять таймеры VAD.
- [x] В `VoiceTests.cpp` привязать проверку к получению события, проверить
  срок на монотонных часах, пустой ответ без TTS и отклонение позднего.
  Запустить `voice_tests` и [интеграцию runtime](../runtime/plan.md#сервисные-действия).
