# Технические решения модуля nlu

Статус — архитектура реализованной первой итерации.
Основание: [spec.md](spec.md), `AGENTS.md`, контракты `devices`, `drivers`, `ontology`, `device_management`, `events`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), публичный API C++17.

---

## 1. Цели и концепция двухступенчатого каскада (Way 6A)

Модуль `SmartHome::Nlu` преобразует русскую UTF-8 фразу пользователя и неизменяемый снимок состояния дома `HomeContextSnapshot` в проверенный список типизированных действий `NluAction`. Итоговую фразу для озвучивания по результатам выполнения действий формирует `runtime`; сам модуль `nlu` генерирует текст только внутри `ClarifyAction::question` и `RejectAction::reason`.

Чтобы минимизировать задержку ответа на Raspberry Pi 4b (ARM Cortex-A72, без AVX2 и ARMv8.2 dotprod):
1. **Первая ступень (`Stage1FastRouter`)**: лёгкий квантованный ONNX-энкодер (`SmartHome::OnnxRuntime`) + детерминированный разбор русских числительных, цветов, комнат и имён устройств. Однозначные запросы высокой уверенности выполняются за миллисекунды без запуска LLM.
2. **Вторая ступень (`Stage2LlamaFallback`)**: компактная GGUF-модель (например, `Qwen2.5-0.5B-Instruct` `Q4_K_M`) через `llama.cpp` с **динамической GBNF-грамматикой** (исключающей синтаксические ошибки и выдуманные ID на уровне сэмплирования) и **кэшем KV-префикса** системного промпта и топологии `HomeContextSnapshot`.

---

## 2. Границы, зависимости и структура модуля

```text
nlu/
  CMakeLists.txt
  include/nlu/
    NluConfig.h          # Настройки каскада, AmbiguityPolicy и validateConfig()
    NluTypes.h           # HomeContextSnapshot, NluAction, NluResult, PendingClarification
    ActionPlan.h         # Декодирование и проверка плана без запуска моделей
    INluEngine.h         # Публичный интерфейс движка
    CascadeNluEngine.h   # PIMPL-реализация Way 6A
  src/
    NluConfig.cpp
    CascadeNluEngine.cpp
    Stage1FastRouter.h/.cpp
    Stage2LlamaFallback.h/.cpp
    GrammarBuilder.h/.cpp
    ActionValidator.h/.cpp
    Clarification.h/.cpp
    ServiceExamples.h/.cpp
    FastActions.cpp
    RussianTextNorm.h/.cpp
    Testing.h            # Приватные тестовые швы для NluTests
  models/intents.tsv     # Стартовые эталонные фразы
```

- Пространство имён: `smart_home::nlu`.
- Статическая библиотека `smart_home_nlu` (`SmartHome::Nlu`), опция CMake `SMART_HOME_BUILD_NLU` (по умолчанию `OFF`).
- Зависимости:
  - `PUBLIC`: `SmartHome::Common`, `SmartHome::Devices` (типы `DeviceId`, `Value`, `Color`), `SmartHome::Actions` (каталог и `ServiceAction`).
  - `PRIVATE`: `SmartHome::OnnxRuntime`, `SmartHome::LlamaCpp` (через `cmake/LlamaCpp.cmake`), `SmartHome::Drivers` (доступ к `CapabilityCatalog` при валидации), `SmartHome::Logging` и `SmartHome::ActionJson` для обработки JSON через json-c.
- Сторонние заголовки `onnxruntime_cxx_api.h` и `llama.h` не выходят в `nlu/include/nlu/`.

---

## 3. Архитектурная схема и поток обработки

```mermaid
flowchart LR
    In["UTF-8 текст + HomeContextSnapshot + PendingClarification"] --> Norm["Проверка UTF-8 + RussianTextNorm"]
    Norm --> Clar{"Есть PendingClarification?"}
    Clar -- Да --> SlotClar["Сопоставление ответа с кандидатами"]
    SlotClar -- Совпало --> Val["ActionValidator + AmbiguityPolicy"]
    SlotClar -- Смена темы --> Exact{"Совпала вся фраза сервиса без обязательных параметров?"}
    Clar -- Нет --> Exact
    Exact -- Да --> Val
    Exact -- Нет --> S1["Ступень 1: ONNX-энкодер + разбор сущностей/чисел"]
    S1 --> Gate{"Уверенность >= threshold и отрыв >= margin и 1 намерение?"}
    Gate -- Да --> Val
    Gate -- Нет --> S2["Ступень 2: llama.cpp + GBNF + KV-кэш topology_revision"]
    S2 --> Val
    Val --> Out["NluResult (NluAction[], stage, latency_ms)"]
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
    std::string fast_model_path;         ///< Квантованный ONNX-энкодер.
    std::string fast_vocab_path;         ///< WordPiece vocab.txt.
    std::string fast_intents_path;       ///< Файл эталонных фраз/прототипов намерений.
    std::string llm_model_path;          ///< GGUF-модель для второй ступени.
    int num_threads = 2;                 ///< 1..4 для Raspberry Pi 4b.
    float fast_path_threshold = 0.78F;   ///< (0.0, 1.0].
    float fast_path_margin = 0.08F;      ///< [0.0, 1.0).
    int context_tokens = 1024;           ///< >= 512.
    int max_output_tokens = 128;         ///< >= 1 и context_tokens - max_output_tokens >= 384.
    float temperature = 0.0F;            ///< [0.0, 2.0].
    AmbiguityPolicy ambiguity_policy = AmbiguityPolicy::Clarify;
};

void validateConfig(const NluConfig &config);

} // namespace smart_home::nlu
```

### 4.2. Неизменяемый снимок, уточнение и действия (`NluTypes.h`)

- `HomeContextSnapshot`:
  - `std::uint64_t topology_revision = 0;` — монотонный номер структуры (комнаты, устройства, имена, привязки `room_id`, `ability_ids`); инвалидирует GBNF и KV-префикс второй ступени;
  - `std::uint64_t state_revision = 0;` — монотонный номер значений свойств (`properties`); не сбрасывает KV-кэш топологии;
  - `std::vector<RoomSnapshot> rooms;` (`id`, `name`);
  - `std::vector<DeviceSnapshot> devices;` (`id`, `name`, `room_id`, `ability_ids`, `properties`).
- `PendingClarification`:
  - `std::uint64_t clarification_id = 0;`
  - `enum class Kind { TargetDevice, TargetRoom, OperationValue } kind = Kind::TargetDevice;`
  - `std::string ability_id;`
  - `std::string operation_id;`
  - `std::vector<Value> arguments;`
  - `std::vector<DeviceId> candidate_device_ids;`
  - `std::vector<std::string> candidate_room_ids;`
  - `purpose`, `device_id`, `room_id`, `name`, `brightness_delta` и `group` сохраняют вид запроса и уже заполненные параметры при уточнении.
- `NluAction` (`std::variant`, состав первой итерации):
  - `DeviceOperationAction { DeviceId device_id; std::string operation_id; std::vector<Value> arguments; }`
  - `GroupOperationAction { std::string room_id; std::string ability_id; std::string operation_id; std::vector<Value> arguments; }` (`room_id.empty()` означает все комнаты с подходящими устройствами)
  - `ReadStatusAction { std::optional<DeviceId> device_id; std::string room_id; std::string ability_id; }` (`ability_id.empty()` — все возможности; `device_id == nullopt && room_id.empty()` — сводка по дому)
  - `SystemAction { enum class Kind { Scan, Save } kind; }`
  - `SetAmbiguityPolicyAction { AmbiguityPolicy policy; }`
  - `AddOrUpdateRoomAction { std::string room_id; std::string name; }`
  - `AssignDeviceRoomAction { DeviceId device_id; std::string room_id; }`
  - `AddDeviceRequestAction { std::optional<std::string> preferred_room_id; std::optional<std::string> preferred_name; }` (запрос запуска сканирования для поиска и добавления нового устройства без указания `physical_id`/`driver_id`)
  - `ClarifyAction { std::string question; PendingClarification pending; }`
  - `RejectAction { std::string reason; }`
  - `ServiceAction` из [библиотеки действий](../actions/design.md), включая ссылки на сценарии.
  - *(Отложено на 2-ю итерацию после `DM-007`/`DM-008` и `ST-010`/`ST-011`)*: `DeleteRoomAction`, `UnassignDeviceRoomAction`, `RenameDeviceAction`, `RemoveDeviceAction`.
- `NluResult`: `std::vector<NluAction> actions;`, `NluStage used_stage;`, `std::uint64_t latency_ms;`.

### 4.3. Интерфейс и PIMPL (`INluEngine.h`, `CascadeNluEngine.h`)

- `INluEngine`:
  - `virtual NluResult interpret(std::string_view user_text, const HomeContextSnapshot &context, const std::optional<PendingClarification> &pending = std::nullopt) = 0;`
  - `virtual void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept = 0;`
  - `virtual AmbiguityPolicy ambiguityPolicy() const noexcept = 0;`
- `CascadeNluEngine final : public INluEngine`:
  - Не копируется, перемещаем (`Impl` в `std::unique_ptr`), деструктор определён в `.cpp`; обращение к перемещённому объекту безопасно (не падает в `ambiguityPolicy()` / `setAmbiguityPolicy()`).
  - Конструктор загружает и прогревает обе ступени; при ошибке загрузки/прогрева ресурсы освобождаются RAII.

---

## 5. Ключевые внутренние механизмы

### 5.1. Нормализация (`RussianTextNorm`) и первая ступень (`Stage1FastRouter`)
- `RussianTextNorm`:
  - строгая проверка UTF-8 и приведение к нижнему регистру;
  - удаление необязательного ведущего обращения к ассистенту (*«нафаня»*) и вводных слов (*«пожалуйста»*), которые часто попадают в начало записи через pre-roll VAD;
  - незакрытая кавычка трактуется как обычный разделитель и не помечает остаток фразы как цитируемый;
  - разбор русских числительных прописью (*«семьдесят пять»* → `75`) и названий цветов в `Color` (включая творительный падеж *«синим»*, *«зелёным цветом»*).
- Токенизация UTF-8 по WordPiece (`fast_vocab_path`) в заранее выделенные буферы.
- Сессия ONNX Runtime использует `allow_spinning = "0"` для `intra_op` и `inter_op`, `num_threads` потоков, L2-нормализованный эмбеддинг фразы и косинусное сходство с предвычисленными при загрузке эталонами из `fast_intents_path`.
- Извлечение слотов из `HomeContextSnapshot`:
  - точное/морфологическое/нечёткое (расстояние Левенштейна) сопоставление с `rooms` и `devices`; при поиске ключевых слов правки комнат цитируемые слова игнорируются;
  - поддержка простых относительных команд яркости (например, *«ярче»* / *«тише»*) на основе текущего значения из `HomeContextSnapshot.devices[].properties`;
  - прямое разрешение коротких ответов при наличии `PendingClarification` (*«первую»*, *«обе»*, *«в гостиной»*) до запуска классификатора; при свободном ответе с именем новой комнаты или устройства (`AddOrUpdateRoom`, `AddDeviceRequest`) ведущие предлоги (*«в»*, *«во»*, *«на»*) сохраняются; при несовпадении с кандидатами запрос передаётся в обычный каскад.
- Эскалация во вторую ступень при уверенности `< fast_path_threshold`, отрыве `< fast_path_margin`, нескольких соединённых действиях или отсутствии распознанного намерения.

### 5.2. Вторая ступень (`Stage2LlamaFallback` + `GrammarBuilder`)
- `GrammarBuilder` генерирует компактную JSON-GBNF грамматику по `HomeContextSnapshot` (только при изменении `topology_revision`): разрешены только реальные `room_id`, `device_id` и допустимые `operation_id`, а для `AddOrUpdateRoomAction` и `AddDeviceRequestAction::preferred_name` допускаются безопасные непустые UTF-8 строки.
- KV-кэш хранит префикс `[system prompt + compact topology]` для последней `topology_revision`; при каждом запросе довычисляется суффикс (актуальные значения `properties` при необходимости + фраза пользователя), что исключает полный prefill при частых обновлениях датчиков на Raspberry Pi 4b.
- При неоднозначности, которую LLM не разрешила сама, применяется текущая `AmbiguityPolicy`.
- Перед первой инициализацией бэкенда NLU устанавливает общий для процесса callback через `llama_log_set`. Он передаёт предупреждения и ошибки `llama.cpp` в `SmartHome::Logging` с компонентом `nlu.llama`.

### 5.3. Детерминированная проверка (`ActionValidator`)
- Перепроверяет каждое действие обеих ступеней (включая результат разрешения `PendingClarification`) по текущему `HomeContextSnapshot` и `CapabilityCatalog`:
  - `DeviceOperationAction`: существование `device_id`, наличие операции у устройства и попадание аргументов в `PropertyTag`;
  - `GroupOperationAction`: существование непустого `room_id` (или пустой `room_id` для всех комнат), соответствие `operation_id` указанной `ability_id`, наличие хотя бы одного устройства с `ability_id` в области, корректность аргументов;
  - `ReadStatusAction`: существование `device_id`/`room_id` (если заданы), существование непустой `ability_id` в `CapabilityCatalog` и наличие подходящих целей;
  - `AddOrUpdateRoomAction`: непустые `room_id` и `name` без `NUL` (новый `room_id` не обязан существовать в снимке);
  - `AssignDeviceRoomAction`: существование обоих концов (`device_id` и `room_id`) в снимке (при отсутствии комнат в снимке формируется явный отказ);
  - `AddDeviceRequestAction`: при заданном `preferred_room_id` — существование комнаты; при заданном `preferred_name` — непустая строка без `NUL`;
  - `ClarifyAction`: для `Kind::OperationValue` и `Purpose::Operation` список `arguments` должен быть пустым.
- При несоответствии весь план переводится в `RejectAction` с объяснением причины на русском языке.
- Групповое действие применяется, если кандидаты совпадают со всей выбранной областью для указанной возможности. Для подмножества создаются отдельные действия по кандидатам. Относительное изменение яркости рассчитывается отдельно для каждого устройства по актуальному `brightness.level`. Шаг без указанного значения равен десяти процентным пунктам, результат ограничивается диапазоном свойства.

---

## 6. Потокобезопасность и бюджет ресурсов на Raspberry Pi 4b

- `CascadeNluEngine` не потокобезопасен для параллельных вызовов `interpret()` и `setAmbiguityPolicy()`; все обращения сериализуются в рабочем потоке `Capture/AI Worker` модуля `voice`. `SetAmbiguityPolicyAction` применяется через потокобезопасный слот `VoicePipeline` без прямой гонки с `Reactor`.
- Оценочное потребление RAM (требует подтверждения замерами `NluModelTests` на плате): ~30–120 МиБ для Stage 1 ONNX + ~350–500 МиБ для Stage 2 (`Qwen2.5-0.5B` `Q4_K_M` + KV-кэш).
- Обработка ошибок: `invalid_argument` для невалидной конфигурации/UTF-8, `runtime_error` для сбоев загрузки/инференса моделей; логирование через `SmartHome::Logging` без сохранения текста пользовательских фраз по умолчанию.

## 7. Модели и измерения

ONNX-энкодер принимает `input_ids`, `attention_mask` и необязательный
`token_type_ids` как `int64`-тензоры с двумя осями. Для динамической длины
используется 128 токенов. Выход `sentence_embedding` имеет форму `[1, D]`
или `[1, T, D]`, как и `last_hidden_state` или `token_embeddings`. При
наличии только одного подходящего выхода допустимо другое имя. Для
последовательности `[1, T, D]` берётся среднее по позициям с единицей в
маске. Все эмбеддинги L2-нормализуются. Сходство намерения равно максимуму
по его эталонам; отрыв считается до другого намерения.

WordPiece `vocab.txt` содержит один токен на строку в порядке его ID,
включая `[PAD]`, `[UNK]`, `[CLS]`, `[SEP]` и продолжения с `##`. Текст
приводится к нижнему регистру с заменой `ё` на `е`. `intents.tsv` содержит
метку намерения, одну табуляцию и русскую эталонную фразу. Допустимы
несколько строк на метку, пустые строки и комментарии с `#` в начале.
Список меток и стартовые фразы даны в [intents.tsv](../../nlu/models/intents.tsv).
Подберите эталоны и проверьте пороги с выбранным энкодером и реальными фразами.

Резервная модель GGUF должна поддерживать частичное удаление KV-кэша и иметь
встроенный шаблон чата со стабильным системным префиксом, например ChatML.
LLM получает топологию в системном префиксе и актуальные свойства и текст
в суффиксе. При нехватке места суффикс пробуется без значений свойств. Фраза
пользователя сохраняется полностью. GBNF ограничивает поля JSON и набор
допустимых идентификаторов. Проверка `CapabilityCatalog` сверяет пары ID,
цели и типы аргументов после декодирования.

`nlu_tests` использует маленький граф ONNX и приватные точки тестирования
каскада. Для замеров с обученными моделями передайте четыре локальных файла.

```sh
cmake -B build -S . -DSMART_HOME_BUILD_NLU=ON \
  -DSMART_HOME_LLAMA_DIR=/path/to/llama-sdk \
  -DSMART_HOME_NLU_TEST_ENCODER=/path/to/encoder.onnx \
  -DSMART_HOME_NLU_TEST_VOCAB=/path/to/vocab.txt \
  -DSMART_HOME_NLU_TEST_INTENTS="$PWD/nlu/models/intents.tsv" \
  -DSMART_HOME_NLU_TEST_GGUF=/path/to/instruct.gguf
cmake --build build --target nlu_model_tests -j 4
ctest --test-dir build -R '^nlu_model_tests$' -V
```

Замер выводит число обращений и точных совпадений на каждую ступень,
задержки p50 и p95, время загрузки и прогрева и пиковый RSS процесса.
`SMART_HOME_NLU_TEST_MIN_ACCURACY` задаёт минимальную долю совпадений от
нуля до единицы. По умолчанию тест только измеряет точность.

## Сервисные действия

Типы, правила владения и имена определены в
[контракте actions](../actions/design.md). Добавить в конец `NluConfig`
поле `actions::ActionCatalog service_actions{}`, в `NluTypes.h` псевдоним
`using ServiceAction = actions::ServiceAction` и вариант в `NluAction`.
Реализация движка хранит независимую копию каталога. Для точной фразы
использовать ту же нормализацию, что для входа с обращением. Если примера
без обязательных аргументов нет, сохраняется каскад ONNX и llama.cpp.
Для параметризованных запросов допустима передача разбора второй ступени.
Файл `intents.tsv` продолжает описывать встроенные намерения.

В каждой ветви GBNF задать конкретный ID и объект аргументов в порядке схемы.
Необязательные ключи пропускаются вместе с соответствующей запятой.
Проверка после декодирования не зависит от порядка ключей. Валидация ID,
типов и обязательности делегируется `ActionCatalog::accepts`.
Описание, примеры и схема в префиксе передаются как экранированные данные.
Не помещать в контекст содержимое сценариев, ответы функций и адреса.
Ограничение контекста NLU-007 остаётся в силе.

Для сценариев предоставить `nlu/include/nlu/ActionPlan.h` со свободными
функциями в `smart_home::nlu` (доступны без создания движка).

```cpp
std::vector<NluAction> decodeActionPlan(std::string_view json);
bool validActionPlan(const std::vector<NluAction>& plan,
                     const HomeContextSnapshot& home,
                     const actions::ActionCatalog& services);
```

Декодер настроек использует общий строгий синтаксис JSON, запрещает пустой
план, вопросы и отказы. Проверка возвращает false для неисполняемого плана,
включая вопрос или отказ, не подменяет ошибки ресурсов. Runtime дополнительно
ограничивает состав сценария по RT-019.
