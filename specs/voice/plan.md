# План реализации модуля voice

Статус: план составлен; реализация ещё не начата.
Основание: [spec.md](spec.md), [design.md](design.md), `AGENTS.md`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), CMake 3.20+, публичный API C++17.

---

## 1. Соответствие требованиям спецификации

| Требование | Реализация | Способ проверки |
|---|---|---|
| **VC-001** | `VoiceConfig` и `validateConfig()` | Юнит-тесты порогов, тайм-аутов, кратности `vad_pre_roll_ms`, `1..30` с |
| **VC-002** | `VoicePipeline` с явной инъекцией зависимостей и `start()`/`stop()` | Тесты повторных `start`/`stop`, отсутствия автозапуска в конструкторе |
| **VC-003** | Цикл чтения `IAudioCapture::snapshot()`, сброс OWW при разрыве/новом сеансе | Тесты смены `session_id`, пропуска `sequence` и переноса pre-roll |
| **VC-004** | `VadStateMachine` (ожидание начала, запись >5 с до тишины, потолок RAM) | Тесты короткой (<5 с), длинной (>5 с) речи и усечения по `max_utterance_seconds` |
| **VC-005** | Последовательный `STT -> NLU` и `Reactor::post(VoiceTurnCompletedEvent)` | Тест пустого STT (пропуск NLU) и доставки результата на поток `Reactor` |
| **VC-006** | `WaitingClarifyOnset` после озвучивания вопроса `Clarify` | Тесты быстрого ответа, ответа >5 с и истечения `clarify_listen_timeout_ms` |
| **VC-007** | `Playback Worker` + `TtsPhraseCache` + `IAudioPlayback` | Тест использования кэша без вызова `ITtsSynthesizer::synthesize()` |
| **VC-008** | Полудуплексный `echo_guard` во время воспроизведения | Тест подавления срабатывания OWW во время активного `IAudioPlayback::play()` |
| **VC-009** | `VoiceErrorEvent`, безопасная остановка `stop()` и `noexcept` деструктор | Тесты отказа захвата/воспроизведения/моделей и остановки без зависания |

---

## 2. Последовательность работ (Work Breakdown Structure)

### Шаг 1: Предварительные зависимости
- [ ] 1.1. Реализовать расширение `audio` (`AM-004`: `IAudioPlayback`, `AlsaAudioPlayback`).
- [ ] 1.2. Реализовать модуль `nlu` (`SmartHome::Nlu`).

### Шаг 2: Каркас модуля `voice` и CMake
- [ ] 2.1. Создать `voice/CMakeLists.txt` (`SmartHome::Voice`, флаг `SMART_HOME_BUILD_VOICE`, C++17, `-Wall -Wextra -Wpedantic`).
- [ ] 2.2. Подключить `voice` в корневой `CMakeLists.txt` и добавить `voice` и `specs/voice` в `cmake/Docs.cmake`.

### Шаг 3: Публичные заголовки и внутренние компоненты
- [ ] 3.1. Создать `voice/include/voice/VoiceConfig.h` и `voice/src/VoiceConfig.cpp`.
- [ ] 3.2. Создать `voice/include/voice/VoiceTypes.h` (состояния и события `EventBus`).
- [ ] 3.3. Создать `voice/include/voice/VoicePipeline.h` с русской Doxygen-документацией.
- [ ] 3.4. Реализовать `VadStateMachine.h/.cpp` (буфер предзаписи, оценка энергии 80 мс кадра, детекция начала речи, счётчик тишины `vad_silence_hangover_ms`, жёсткий лимит `max_utterance_seconds`).
- [ ] 3.5. Реализовать `TtsPhraseCache.h/.cpp` и `VoicePipeline.cpp` (два рабочих потока, полудуплексная блокировка, взаимодействие с `Reactor`/`EventBus`, безопасный `stop()`).

### Шаг 4: Автоматические тесты
- [ ] 4.1. Создать `tests/VoiceTests.cpp` с детерминированными фейковыми реализациями всех зависимостей (`IAudioCapture`, `IAudioPlayback`, `IOpenWakeWord`, `ISttRecognizer`, `INluEngine`, `ITtsSynthesizer`).
- [ ] 4.2. Зарегистрировать `voice_tests` в `tests/CMakeLists.txt` с тайм-аутом CTest.
- [ ] 4.3. Выполнить прогон под ThreadSanitizer и AddressSanitizer/UBSan.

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
