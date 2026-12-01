# План реализации модуля voice

Статус: реализация готова к отдельной аппаратной проверке.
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

- Проверка на реальном микрофоне, динамике, моделях (`nafanya.onnx`, `GigaAM-v3`, `Silero`, `rubert-tiny2` / `Qwen2.5-0.5B`) и измерение CPU/RAM/задержек на Raspberry Pi 4b выполняются отдельно после сборки.

В сборке с Voice, STT, NLU и TTS прошли все 42 теста CTest. `voice_tests`
и `audio_playback_tests` прошли по 12 повторных запусков и прогоны под
ASan/UBSan и TSan. Цель `docs`, проверка форматирования и `git diff --check`
завершились успешно.
