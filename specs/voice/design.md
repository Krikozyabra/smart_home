# Технические решения модуля voice

Статус: решения реализованы в `SmartHome::Voice`.
Основание: [spec.md](spec.md), `AGENTS.md`, контракты `audio`, `oww`, `stt`, `nlu`, `tts`, `events`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), публичный API C++17.

---

## 1. Цели и границы модуля

Модуль `SmartHome::Voice` оркестрирует непрерывный голосовой конвейер на базе существующих независимых библиотек:
- вход звука: `audio::IAudioCapture`;
- ключевое слово: `oww::IOpenWakeWord` (включая `reset()` из `OWW-006`);
- распознавание речи: `stt::ISttRecognizer`;
- понимание запроса: `nlu::INluEngine`;
- синтез и вывод звука: `tts::ITtsSynthesizer` и `audio::IAudioPlayback` (`AM-004`);
- связь с основным циклом: `events::Reactor` и `events::EventBus`.

Модуль **не** владеет `CommandDispatcher`, `DeviceManager`, `IOntologyStorage` и `SaveWorker`. Все решения NLU передаются в основной поток реактора событиями, а `runtime` исполняет команды, формирует итоговый ответ кириллицей и завершает ход через `completeTurn()`.

---

## 2. Структура модуля и зависимости

```text
voice/
  CMakeLists.txt
  include/voice/
    VoiceConfig.h        # Параметры VAD, порогов, тайм-аутов, кэша TTS и validateConfig()
    VoiceTypes.h         # VoiceState, события EventBus, снимок контекста
    VoicePipeline.h      # Публичный контроллер голосового цикла (PIMPL)
  src/
    VoiceConfig.cpp
    VoicePipeline.cpp
    VadStateMachine.h/.cpp
    TtsPhraseCache.h/.cpp
```

- Пространство имён: `smart_home::voice`.
- Статическая библиотека `smart_home_voice` (`SmartHome::Voice`), опция CMake `SMART_HOME_BUILD_VOICE` (по умолчанию `OFF`).
- Зависимости `PUBLIC`: `SmartHome::Audio`, `SmartHome::Oww`, `SmartHome::Stt`, `SmartHome::Nlu`, `SmartHome::Tts`, `SmartHome::Events`.
- Зависимости `PRIVATE`: `SmartHome::Logging`.
- Сторонние типы (ALSA, ONNX Runtime, `sherpa-onnx`, `llama.cpp`) полностью изолированы внутри соответствующих модулей и не попадают в `voice/include/voice/`.

---

## 3. Автомат состояний и временная диаграмма (VAD > 5 с и Clarify)

```mermaid
stateDiagram-v2
    [*] --> Stopped
    Stopped --> ListeningWakeWord : start() + validate formats + cache TTS
    ListeningWakeWord --> WaitingSpeechOnset : OWW >= wake_threshold
    WaitingSpeechOnset --> CapturingSpeech : VAD >= vad_onset_frames (перенос pre-roll)
    WaitingSpeechOnset --> ListeningWakeWord : vad_onset_timeout_ms (речи нет)
    CapturingSpeech --> ProcessingTurn : тишина vad_silence_hangover_ms ИЛИ max_utterance_seconds
    ProcessingTurn --> Speaking : пустой STT (кэш) ИЛИ completeTurn(turn_id, reply != "")
    ProcessingTurn --> ListeningWakeWord : пустой ответ без отмены или тайм-аут
    ProcessingTurn --> WaitingCancelOnset : молчаливая догадка с правом отмены
    Speaking --> WaitingCancelOnset : догадка после ответа и защиты от эха
    WaitingCancelOnset --> CapturingSpeech : начало речи в пределах окна
    WaitingCancelOnset --> ProcessingTurn : окончание окна
    Speaking --> WaitingClarifyOnset : очередь playback пуста && expect_clarification
    Speaking --> ListeningWakeWord : очередь playback пуста && !expect_clarification
    WaitingClarifyOnset --> CapturingSpeech : VAD >= vad_onset_frames (и дальше >5 с до паузы)
    WaitingClarifyOnset --> ListeningWakeWord : clarify_listen_timeout_ms (-> VoiceClarifyTimedOutEvent)
    ListeningWakeWord --> Stopped : stop()
    WaitingSpeechOnset --> Stopped : stop()
    CapturingSpeech --> Stopped : stop()
    ProcessingTurn --> Stopped : stop()
    Speaking --> Stopped : stop()
    WaitingClarifyOnset --> Stopped : stop()
```

### Поведение VAD при длинной речи (> 5 секунд)
1. При переходе в `WaitingSpeechOnset` или `WaitingClarifyOnset` запускается таймер ожидания **начала** речи (`5000` мс по умолчанию).
2. Как только RMS кадра (80 мс, `pcm / 32768.0f`) достигает `vad_energy_threshold` на протяжении `vad_onset_frames` последовательных кадров (по умолчанию 2 кадра = 160 мс для отсечения щелчков), автомат переходит в `CapturingSpeech` и добавляет буфер предзаписи (`240` мс).
3. В состоянии `CapturingSpeech` запись продолжается до `vad_silence_hangover_ms` (`800` мс) непрерывной тишины либо до жёсткого потолка `max_utterance_seconds` (`30` с = 960 000 байт PCM16). Предзапись и запись высказывания используют один буфер.

---

## 4. Многопоточная модель и полудуплексное эхоподавление

```mermaid
sequenceDiagram
    autonumber
    participant Cap as Capture/AI Worker
    participant Bus as Reactor + EventBus (Main)
    participant Play as Playback Worker

    Cap->>Cap: IAudioCapture::snapshot() -> OWW -> VAD -> STT -> NLU
    Cap->>Bus: reactor.post(bus, VoiceTurnCompletedEvent{turn_id, transcript, nlu_result, truncated, response_deadline})
    Note over Cap: Ждёт completeTurn(turn_id) с тайм-аутом turn_response_timeout_ms
    Note over Bus: Main выполняет команды/онтологию,<br/>сохраняет снимок, обновляет HomeContextSnapshot<br/>и формирует ответ кириллицей
    Bus->>Play: completeTurn(turn_id, reply_text, expect_clarification)
    Play->>Cap: setEchoGuard(true) [полудуплекс на всю очередь]
    Play->>Play: Взять из TtsPhraseCache или ITtsSynthesizer::synthesize()
    Play->>Play: IAudioPlayback::play(...)
    Note over Play: Очередь playback пуста
    Play->>Cap: setEchoGuard(false)
    Cap->>Cap: Отбросить кадры кольца и кадры защитной паузы, затем oww.reset()
    alt expect_clarification == true
        Cap->>Cap: Перейти в WaitingClarifyOnset (без OWW)
    else обычный ответ
        Cap->>Cap: Вернуться в ListeningWakeWord
    end
```

- **Поток 1 (`Capture/AI Worker`)**: единственный последовательный потребитель `IAudioCapture::snapshot()`, `IOpenWakeWord`, `ISttRecognizer` и `INluEngine`. Хранит локальную копию `HomeContextSnapshot`, `PendingClarification` и `AmbiguityPolicy`, обновляемые через потокобезопасные слоты из основного потока. Между снимками использует прерываемое ожидание по `condition_variable` с интервалом `frame_duration / 2` и проверяет `capture.rethrowIfFailed()`.
- **Поток 2 (`Playback Worker`)**: единственный последовательный потребитель `ITtsSynthesizer` и `IAudioPlayback`, обслуживающий очередь ответов и `TtsPhraseCache`. `echo_guard` остаётся активным на всём протяжении непустой очереди.
- **Полудуплексный сброс кольца**: пока активен `echo_guard`, поток захвата не подаёт кадры в `IOpenWakeWord::processFrame()` и VAD. Когда очередь воспроизведения пустеет и `echo_guard` снимается, `Capture/AI Worker` делает актуальный `capture.snapshot()`, перематывает ожидаемый `next_sequence` на `last_sequence + 1` (без генерации ошибки пропуска), выдерживает `post_playback_guard_ms` (`160` мс по умолчанию) для затухания эха и вызывает `wake_word.reset()`.
- **Кэш коротких фраз**: при `start()` заранее синтезирует фразы из `VoiceConfig::cached_phrases` (по умолчанию `«Я не рассл+ышал.»`), убирая задержку Silero TTS на частых ответах.
- **Завершение (`stop()`)** вызывает `playback_.stop()` (`AM-004`) и `capture_.stopContinuous()`, будит оба потока через `condition_variable` и выполняет `join()`. Если модель уже выполняет синхронный вызов, `join()` дожидается его возврата.
- Внешнее объявление в полудуплексном режиме сбрасывает текущую запись. Если был задан вопрос уточнения, после объявления и защитной паузы ожидание начала ответа начинается заново. `half_duplex_playback = false` означает, что вызывающий обеспечивает внешний аппаратный AEC.

### Одна карта ReSpeaker для микрофонов и AUX

В [VoiceRuntimeStack](../../src/VoiceRuntimeStack.cpp) захват открывается первым,
затем открывается воспроизведение. Оба PCM живут вместе. При ответе захват
продолжает заполнять кольцо, а `echo_guard` исключает эти кадры из распознавания.
Поэтому аппаратная проверка включает [совместную работу входа и выхода](respeaker-2mic-plan.md).
В [одноразовой демонстрации](../audio/voice-demo.md) микрофон освобождается
до начала ответа, и конфликт двух одновременно открытых PCM там не проявится.

Имена PCM выбирает приложение через `capture-device` и `playback-device`.
Если кодеку требуется общая аппаратная частота, согласование частот и каналов
выполняет явно выбранная конфигурация ALSA. Со стороны `voice` сохраняются
моно PCM16 на 16 кГц для входа и моно PCM16 на частоте TTS для выхода.
Маршрут на гнездо 3,5 мм и усиление задаются на стенде. Имена карты,
контролов микшера и особенности ревизии платы в код модуля не входят.

---

## 5. Публичный API (эскиз C++17)

- `VoiceConfig` + `validateConfig(const VoiceConfig&)`.
- События `EventBus`:
  - `VoiceTurnCompletedEvent { std::uint64_t turn_id; std::string transcript; nlu::NluResult nlu_result; bool truncated_by_max_duration; std::chrono::steady_clock::time_point response_deadline; };`
  - `VoiceClarifyTimedOutEvent { std::uint64_t turn_id; };`
  - `VoiceErrorEvent { std::string stage; std::string message; };`
- Класс `VoicePipeline`:
  - `VoicePipeline(VoiceConfig, audio::IAudioCapture&, audio::IAudioPlayback&, oww::IOpenWakeWord&, stt::ISttRecognizer&, nlu::INluEngine&, tts::ITtsSynthesizer&, events::Reactor&, events::EventBus&);`
  - `void start();`
  - `void stop() noexcept;` (идемпотентно; вызывает `playback_.stop()` и `capture_.stopContinuous()`, будит потоки и выполняет `join()`)
  - `void updateHomeContext(nlu::HomeContextSnapshot snapshot);`
  - `void setPendingClarification(std::optional<nlu::PendingClarification> pending);`
  - `void setAmbiguityPolicy(nlu::AmbiguityPolicy policy);`
  - `void completeTurn(std::uint64_t turn_id, std::string reply_text, bool expect_clarification = false, bool allow_cancel = false);`
  - `void resolveGuess(std::uint64_t turn_id, bool confirmed);`
  - `void speak(std::string text);` (внешнее объявление без входа в `WaitingClarifyOnset`)
  - `VoiceState state() const noexcept;`

---

## 6. Стратегия тестирования

- `tests/VoiceTests.cpp` использует подставные (mock/fake) реализации `IAudioCapture`, `IAudioPlayback`, `IOpenWakeWord`, `ISttRecognizer`, `INluEngine`, `ITtsSynthesizer` и настоящий `events::Reactor` + `events::EventBus`.
- Синхронизация потоков в тестах выполняется через `std::condition_variable`, промисы и `Reactor::step()`, без произвольных `sleep`.
- Проверяются: несовместимость форматов аудио в `start()`, короткая фраза <5 с (раннее завершение по тишине), длинная фраза >5 с (запись до паузы), отсечка по `max_utterance_seconds`, таймаут ожидания речи, `turn_id`-рукопожатие и `turn_response_timeout_ms`, `Clarify` с длинным ответом >5 с, пустым STT и таймаутом отмены (`VoiceClarifyTimedOutEvent`), попадание в кэш TTS, полудуплексный сброс буферизованных кадров и вызов `wake_word.reset()`, проброс ошибок в `VoiceErrorEvent` и быстрый `stop()` с прерыванием воспроизведения.

## 7. Срок ответа на сервисную команду

По VC-010 последнее поле события из раздела 5 содержит
`std::chrono::steady_clock::time_point response_deadline`. Захват вычисляет
срок один раз в `offerTurn`. Срок используется конвейером и приложением
в одном процессе. Сериализация в MQTT и состояние дома не требуется.
Отмена внешних запросов и сбор ответа остаются у runtime.

## 8. Окно отмены

При получении `NluResult::guess` поток захвата запоминает пару из
`turn_id` и ID догадки. Только ответ с `allow_cancel` открывает окно.
Кадры, накопленные до готовности микрофона, отбрасываются обычным
механизмом защиты от эха. Начало окна и его конец разделены ровно пятью
секундами на монотонных часах. Этот срок не зависит от таймера уточнений.

Для кадра с меткой `published_at` момент первого отсчёта оценивается
вычитанием 80 мс. VAD проверяет энергию внутри окна с точностью до
отсчёта и сохраняет для STT весь кадр. Это оценка по времени публикации
с погрешностью задержки аудиотракта. Если источник не предоставляет
метки, используется момент опроса. При своевременном первом звучном
кадре обработка продолжается до конца реплики, даже если VAD подтвердил
начало позже. Без заключительного кадра и при разрыве последовательности
подтверждения обучения нет.

Полное совпадение с «отмени» после нормализации даёт `Cancelled`.
При ошибке или остановке результатом становится `Interrupted`.
Оба исхода отклоняют догадку на рабочем потоке до передачи
`VoiceCancelEvent` реактору. Исход `Elapsed` открывает однократное ожидание
решения `resolveGuess(turn_id, confirmed)` до `decision_deadline`.
Сбой захвата в этот момент отменяет обучение без повторной публикации
события. Вызов `INluEngine::resolveGuess` выполняется на том же потоке,
который интерпретировал исходную фразу.
