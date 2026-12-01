# Технические решения модуля nlu

Статус: проект архитектуры (код модуля ещё не реализован).
Основание: [spec.md](spec.md), `AGENTS.md`, контракты `devices`, `drivers`, `ontology`, `device_management`, `events`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), публичный API C++17.

---

## 1. Цели и концепция двухступенчатого каскада (Way 6A)

Модуль `SmartHome::Nlu` преобразует русскую UTF-8 фразу пользователя и неизменяемый снимок состояния дома `HomeContextSnapshot` в проверенный список типизированных действий `NluAction` и краткий ответ на русском языке.

Чтобы минимизировать задержку ответа на Raspberry Pi 4b (ARM Cortex-A72, без AVX2 и ARMv8.2 dotprod):
1. **Первая ступень (`Stage1FastRouter`)**: лёгкий квантованный ONNX-энкодер (`SmartHome::OnnxRuntime`) + детерминированный разбор русских числительных, цветов, комнат и имён устройств. Однозначные запросы высокой уверенности выполняются за десятки миллисекунд без запуска LLM.
2. **Вторая ступень (`Stage2LlamaFallback`)**: компактная GGUF-модель (например, `Qwen2.5-0.5B-Instruct` `Q4_K_M`) через `llama.cpp` с **динамической GBNF-грамматикой** (исключающей синтаксические ошибки и выдуманные ID на уровне сэмплирования) и **кэшем KV-префикса** системного промпта и `HomeContextSnapshot`.

---

## 2. Границы, зависимости и структура модуля

```text
nlu/
  CMakeLists.txt
  include/nlu/
    NluConfig.h          # Настройки каскада, AmbiguityPolicy и validateConfig()
    NluTypes.h           # HomeContextSnapshot, NluAction, NluResult, PendingClarification
    INluEngine.h         # Публичный интерфейс движка
    CascadeNluEngine.h   # PIMPL-реализация Way 6A
  src/
    NluConfig.cpp
    CascadeNluEngine.cpp
    Stage1FastRouter.h/.cpp
    Stage2LlamaFallback.h/.cpp
    GrammarBuilder.h/.cpp
    ActionValidator.h/.cpp
    RussianTextNorm.h/.cpp
    Testing.h            # Приватные тестовые швы для NluTests
```

- Пространство имён: `smart_home::nlu`.
- Статическая библиотека `smart_home_nlu` (`SmartHome::Nlu`), опция CMake `SMART_HOME_BUILD_NLU` (по умолчанию `OFF`).
- Зависимости:
  - `PUBLIC`: `SmartHome::Common`, `SmartHome::Devices` (типы `DeviceId`, `Value`, `Color`).
  - `PRIVATE`: `SmartHome::OnnxRuntime`, `llama` (через `cmake/LlamaCpp.cmake`), `SmartHome::Drivers` (доступ к `CapabilityCatalog` при валидации), `SmartHome::Logging`.
- Сторонние заголовки `onnxruntime_cxx_api.h` и `llama.h` не выходят в `nlu/include/nlu/`.

---

## 3. Архитектурная схема и поток обработки

```mermaid
flowchart LR
    In["UTF-8 текст + HomeContextSnapshot + PendingClarification"] --> Norm["Нормализация текста и проверка UTF-8"]
    Norm --> Clar{"Есть PendingClarification?"}
    Clar -- Да --> SlotClar["Сопоставление ответа с кандидатами"]
    Clar -- Нет --> S1["Ступень 1: ONNX-энкодер + разбор сущностей/чисел"]
    SlotClar --> S1
    S1 --> Gate{"Уверенность >= threshold и отрыв >= margin и 1 намерение?"}
    Gate -- Да --> Val["ActionValidator + AmbiguityPolicy"]
    Gate -- Нет --> S2["Ступень 2: llama.cpp + GBNF + KV-кэш снимка"]
    S2 --> Val
    Val --> Out["NluResult (NluAction[], spoken_reply, stage, latency_ms)"]
```

---

## 4. Детальное проектирование интерфейсов C++17

### 4.1. Политика неоднозначности и конфигурация (`NluConfig.h`)

```cpp
namespace smart_home::nlu {

enum class AmbiguityPolicy {
    Clarify,      ///< По умолчанию: спросить пользователя без изменения состояния.
    ApplyToGroup, ///< Применить ко всем подходящим устройствам области.
    Reject        ///< Отклонить без изменения состояния.
};

struct NluConfig {
    std::string fast_model_path;
    std::string fast_vocab_path;
    std::string llm_model_path;
    int num_threads = 2;                 ///< 1..4 для Raspberry Pi 4b.
    float fast_path_threshold = 0.78F;   ///< (0.0, 1.0].
    float fast_path_margin = 0.08F;      ///< [0.0, 1.0).
    int context_tokens = 1024;           ///< >= 256.
    int max_output_tokens = 128;         ///< 1..(context_tokens - 1).
    float temperature = 0.0F;            ///< [0.0, 2.0].
    AmbiguityPolicy ambiguity_policy = AmbiguityPolicy::Clarify;
};

void validateConfig(const NluConfig &config);

} // namespace smart_home::nlu
```

### 4.2. Неизменяемый снимок и действия (`NluTypes.h`)

- `HomeContextSnapshot`:
  - `std::uint64_t revision = 0;` — монотонный номер для инвалидации KV-кэша второй ступени;
  - `std::vector<RoomSnapshot> rooms;` (`id`, `name`);
  - `std::vector<DeviceSnapshot> devices;` (`id`, `name`, `room_id`, `ability_ids`, `properties`).
- `NluAction` (`std::variant`):
  - `DeviceOperationAction { DeviceId device_id; std::string operation_id; std::vector<Value> arguments; }`
  - `GroupOperationAction { std::string room_id; std::string ability_id; std::string operation_id; std::vector<Value> arguments; }`
  - `ReadStatusAction { std::optional<DeviceId> device_id; std::string room_id; std::string ability_id; }`
  - `SystemAction { enum class Kind { Scan, Save } kind; }`
  - `SetAmbiguityPolicyAction { AmbiguityPolicy policy; }`
  - `AddOrUpdateRoomAction { std::string room_id; std::string name; }`
  - `DeleteRoomAction { std::string room_id; }`
  - `AssignDeviceRoomAction { DeviceId device_id; std::string room_id; }`
  - `UnassignDeviceRoomAction { DeviceId device_id; }`
  - `RenameDeviceAction { DeviceId device_id; std::string new_name; }`
  - `RemoveDeviceAction { DeviceId device_id; }`
  - `AddDeviceRequestAction { std::string driver_id; std::string physical_id; std::string name; std::vector<std::string> capability_ids; }`
  - `ClarifyAction { std::string question; PendingClarification pending; }`
  - `RejectAction { std::string reason; }`
- `NluResult`: `std::vector<NluAction> actions;`, `std::string spoken_reply;`, `NluStage used_stage;`, `std::uint64_t latency_ms;`.

### 4.3. Интерфейс и PIMPL (`INluEngine.h`, `CascadeNluEngine.h`)

- `INluEngine`:
  - `virtual NluResult interpret(std::string_view user_text, const HomeContextSnapshot &context, const std::optional<PendingClarification> &pending = std::nullopt) = 0;`
  - `virtual void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept = 0;`
  - `virtual AmbiguityPolicy ambiguityPolicy() const noexcept = 0;`
- `CascadeNluEngine final : public INluEngine`:
  - Не копируется, перемещаем (`Impl` в `std::unique_ptr`), деструктор определён в `.cpp`.
  - Конструктор загружает и прогревает обе ступени; при ошибке загрузки/прогрева ресурсы освобождаются RAII.

---

## 5. Ключевые внутренние механизмы

### 5.1. Первая ступень (`Stage1FastRouter`)
- Токенизация UTF-8 (WordPiece / SentencePiece по `fast_vocab_path`) в заранее выделенные буферы.
- Инференс ONNX Runtime на `num_threads`, L2-нормализованный эмбеддинг фразы, косинусное сходство с предвычисленными эталонами намерений (управление, чтение, правки комнат, переименование/удаление/перенос устройств, `scan`/`save`, смена `AmbiguityPolicy`).
- Извлечение слотов из `HomeContextSnapshot`:
  - точное/морфологическое/нечёткое (расстояние Левенштейна) сопоставление с `rooms` и `devices`;
  - разбор русских числительных и чисел (`0..100` для яркости, `0..255` для RGB), ключевых слов цветов и операций;
  - разрешение коротких ответов при наличии `PendingClarification` (*«первую»*, *«обе»*, *«в гостиной»*).
- Эскалация во вторую ступень при уверенности `< fast_path_threshold`, отрыве `< fast_path_margin`, нескольких соединённых действиях или отсутствии распознанного намерения.

### 5.2. Вторая ступень (`Stage2LlamaFallback` + `GrammarBuilder`)
- `GrammarBuilder` генерирует GBNF-грамматику по текущему `HomeContextSnapshot` (если `revision` изменилась): разрешены только реальные `room_id`, `device_id` и допустимые `operation_id`.
- KV-кэш хранит префикс `[system prompt + compact HomeContextSnapshot]` для последней `revision`; новый запрос довычисляет только суффикс пользовательской фразы, резко сокращая время prefill на Raspberry Pi 4b.
- При неоднозначности, которую LLM не разрешила сама, применяется текущая `AmbiguityPolicy`.

### 5.3. Детерминированная проверка (`ActionValidator`)
- Перепроверяет каждое действие обеих ступеней:
  - наличие `device_id` и `room_id` в `HomeContextSnapshot`;
  - наличие целевой возможности у устройства для `DeviceOperationAction`;
  - попадание аргументов в границы `CapabilityCatalog` / `PropertyTag`;
  - непустоту и отсутствие `NUL` в новых именах комнат и устройств.
- При несоответствии действие отклоняется (переводится в `RejectAction` или отбрасывается с диагностикой).

---

## 6. Потокобезопасность и бюджет ресурсов на Raspberry Pi 4b

- `CascadeNluEngine` не потокобезопасен для параллельных `interpret()`; вызовы выполняются последовательно из выделенного рабочего потока (например, в будущем модуле `voice`), а `HomeContextSnapshot` передаётся по значению.
- Оценочное потребление RAM (требует подтверждения замерами `NluModelTests` на плате): ~30–120 МиБ для Stage 1 ONNX + ~350–500 МиБ для Stage 2 (`Qwen2.5-0.5B` `Q4_K_M` + KV-кэш).
- Обработка ошибок: `invalid_argument` для невалидной конфигурации/UTF-8, `runtime_error` для сбоев загрузки/инференса моделей; логирование через `SmartHome::Logging` без сохранения текста пользовательских фраз по умолчанию.
