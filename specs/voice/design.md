# Технические решения модуля voice

Статус: проект архитектуры (код модуля ещё не реализован).
Основание: [spec.md](spec.md), `AGENTS.md`, контракты `audio`, `oww`, `stt`, `nlu`, `tts`, `events`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), публичный API C++17.

---

## 1. Цели и границы модуля

Модуль `SmartHome::Voice` оркестрирует непрерывный голосовой конвейер на базе существующих независимых библиотек:
- вход звука: `audio::IAudioCapture`;
- ключевое слово: `oww::IOpenWakeWord`;
- распознавание речи: `stt::ISttRecognizer`;
- понимание запроса: `nlu::INluEngine`;
- синтез и вывод звука: `tts::ITtsSynthesizer` и `audio::IAudioPlayback`;
- связь с основным циклом: `events::Reactor` и `events::EventBus`.

Модуль **не** владеет `CommandDispatcher`, `DeviceManager`, `IOntologyStorage` и `SaveWorker`. Все решения NLU передаются в основной поток реактора событиями, а приложение возвращает ответы для озвучивания.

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
    Testing.h            # Приватные тестовые точки
```

- Пространство имён: `smart_home::voice`.
- Статическая библиотека `smart_home_voice` (`SmartHome::Voice`), опция `SMART_HOME_BUILD_VOICE` (по умолчанию `OFF`).
- Зависимости `PUBLIC`: `SmartHome::Audio`, `SmartHome::Oww`, `SmartHome::Stt`, `SmartHome::Nlu`, `SmartHome::Tts`, `SmartHome::Events`.
- Зависимости `PRIVATE`: `SmartHome::Logging`.
- Сторонние типы (ALSA, ONNX Runtime, `sherpa-onnx`, `llama.cpp`) полностью изолированы внутри соответствующих модулей и не попадают в `voice/include/voice/`.

---

## 3. Автомат состояний и временная диаграмма (VAD > 5 с и Clarify)

```mermaid
stateDiagram-v2
    [*] --> Stopped
    Stopped --> ListeningWakeWord : start()
    ListeningWakeWord --> WaitingSpeechOnset : OWW >= wake_threshold
    WaitingSpeechOnset --> CapturingSpeech : VAD начало речи (перенос pre-roll)
    WaitingSpeechOnset --> ListeningWakeWord : vad_onset_timeout_ms (речи нет)
    CapturingSpeech --> ProcessingTurn : тишина vad_silence_hangover_ms ИЛИ max_utterance_seconds
    ProcessingTurn --> Speaking : пустой STT (кэш) или reply от Reactor
    ProcessingTurn --> ListeningWakeWord : тихий ход без ответа
    Speaking --> WaitingClarifyOnset : конец playback (expect_clarification == true)
    Speaking --> ListeningWakeWord : конец playback (обычный)
    WaitingClarifyOnset --> CapturingSpeech : VAD начало ответа (и дальше >5 с до паузы)
    WaitingClarifyOnset --> ListeningWakeWord : clarify_listen_timeout_ms (тайм-аут -> ClarifyCancelledEvent)
    ListeningWakeWord --> Stopped : stop()
    WaitingSpeechOnset --> Stopped : stop()
    CapturingSpeech --> Stopped : stop()
    ProcessingTurn --> Stopped : stop()
    Speaking --> Stopped : stop()
    WaitingClarifyOnset --> Stopped : stop()
```

### Поведение VAD при длинной речи (> 5 секунд)
1. При переходе в `WaitingSpeechOnset` или `WaitingClarifyOnset` запускается таймер ожидания **начала** речи (`5000` мс по умолчанию).
2. Как только энергия кадра (80 мс) превышает порог начала речи (с проверкой нескольких последовательных кадров во избежание щелчков), автомат переходит в `CapturingSpeech` и добавляет буфер предзаписи (`240` мс).
3. В состоянии `CapturingSpeech` 5-секундное ограничение **не действует**: запись продолжается, пока пользователь говорит, до наступления `vad_silence_hangover_ms` (`800` мс) непрерывной тишины либо до жёсткого потолка RAM `max_utterance_seconds` (`30` с = `960` КиБ PCM16).

---

## 4. Многопоточная модель и полудуплексное эхоподавление

```mermaid
sequenceDiagram
    autonumber
    participant Cap as Capture/AI Worker
    participant Bus as Reactor + EventBus (Main)
    participant Play as Playback Worker

    Cap->>Cap: IAudioCapture::snapshot() -> OWW -> VAD -> STT -> NLU
    Cap->>Bus: reactor.post(bus, VoiceTurnCompletedEvent{nlu_result, transcript})
    Note over Bus: Main выполняет команды/онтологию,<br/>сохраняет снимок и обновляет HomeContextSnapshot
    Bus->>Play: speak(reply_text, expect_clarification)
    Play->>Cap: setEchoGuard(true) [полудуплекс]
    Play->>Play: Взять из TtsPhraseCache или ITtsSynthesizer::synthesize()
    Play->>Play: IAudioPlayback::play(...)
    Play->>Cap: setEchoGuard(false) + запрос сброса OWW/sequence
    alt expect_clarification == true
        Play->>Cap: Перейти в WaitingClarifyOnset (без OWW)
    else обычный ответ
        Play->>Cap: Вернуться в ListeningWakeWord
    end
```

- **Поток 1 (`Capture/AI Worker`)**: единственный последовательный потребитель `IAudioCapture::snapshot()`, `IOpenWakeWord`, `ISttRecognizer` и `INluEngine`. Хранит локальную копию `HomeContextSnapshot` и `PendingClarification`, обновляемую через потокобезопасный слот из основного потока.
- **Поток 2 (`Playback Worker`)**: единственный последовательный потребитель `ITtsSynthesizer` и `IAudioPlayback`, обслуживающий очередь ответов и `TtsPhraseCache`.
- **Полудуплекс**: пока активен флаг `echo_guard`, поток захвата пропускает поступающие кадры без вызова `IOpenWakeWord::processFrame()` и VAD; по завершении воспроизведения сбрасывает контекст детектора (пересозданием или сбросом состояния) и начинает с актуального номера `sequence`.
- **Кэш коротких фраз**: на `start()` (или при инициализации) заранее синтезирует фразы из `VoiceConfig::cached_phrases` (например, `«Готово.»`, `«Сохранено.»`, `«Я не рассл+ышал.»`), полностью убирая задержку Silero TTS на частых коротких подтверждениях.

---

## 5. Публичный API (эскиз C++17)

- `VoiceConfig` + `validateConfig(const VoiceConfig&)`.
- События `EventBus`:
  - `VoiceTurnCompletedEvent { std::uint64_t turn_id; std::string transcript; nlu::NluResult nlu_result; bool truncated_by_max_duration; };`
  - `VoiceClarifyTimedOutEvent { std::uint64_t turn_id; };`
  - `VoiceErrorEvent { std::string stage; std::string message; };`
- Класс `VoicePipeline`:
  - `VoicePipeline(VoiceConfig, audio::IAudioCapture&, audio::IAudioPlayback&, oww::IOpenWakeWord&, stt::ISttRecognizer&, nlu::INluEngine&, tts::ITtsSynthesizer&, events::Reactor&, events::EventBus&);`
  - `void start();`
  - `void stop() noexcept;` (идемпотентно; будит capture/playback и выполняет `join()`)
  - `void updateHomeContext(nlu::HomeContextSnapshot snapshot);`
  - `void setPendingClarification(std::optional<nlu::PendingClarification> pending);`
  - `void speak(std::string text, bool expect_clarification = false);`
  - `VoiceState state() const noexcept;`

---

## 6. Стратегия тестирования

- `tests/VoiceTests.cpp` использует подставные (mock/fake) реализации `IAudioCapture`, `IAudioPlayback`, `IOpenWakeWord`, `ISttRecognizer`, `INluEngine`, `ITtsSynthesizer` и настоящий `events::Reactor` + `events::EventBus`.
- Синхронизация потоков в тестах выполняется через `std::condition_variable`, промисы и `Reactor::step()`, без произвольных `sleep`.
- Проверяются: короткая фраза <5 с (раннее завершение по тишине), длинная фраза >5 с (запись до паузы), отсечка по `max_utterance_seconds`, таймаут ожидания речи, `Clarify` с длинным ответом >5 с и с таймаутом отмены, попадание в кэш TTS, полудуплексное подавление кадров при воспроизведении, проброс ошибок в `VoiceErrorEvent` и `stop()`.
