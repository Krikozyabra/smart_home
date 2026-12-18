# Устройство сервисных действий

Реализация AC-001…008. Общие типы используются в библиотеке,
каскаде NLU и приложении. [План интеграции](plan.md).

## Зависимости и публичные типы

Статическая библиотека `SmartHome::Actions` собирается независимо от голосовых
SDK. Публичный C++17, пространство имён `smart_home::actions`. Заголовки
ниже находятся в `actions/include/actions/`. Все поля структур перечислены
в порядке агрегатной инициализации.

| Заголовок | Контракт |
|---|---|
| `ActionTypes.h` | `enum class ArgumentType { String, Integer, Boolean }`, `ArgumentDescriptor { std::string name, ArgumentType type, bool required = true }` |
| `ActionTypes.h` | `ActionDescriptor { std::string id, std::string description, std::vector<std::string> examples, std::vector<ArgumentDescriptor> arguments }` |
| `ActionTypes.h` | `ServiceAction { std::string id, std::map<std::string, Value> arguments }`, общий `smart_home::Value` из devices |
| `ActionTypes.h` | `ActionResult { enum class Status { Success, Accepted, Failed }, Status status, std::optional<std::string> reply }` |
| `ActionTypes.h` | `ActionContext { std::chrono::steady_clock::time_point deadline, const std::atomic_bool& cancelled }`, метод `bool expired() const noexcept` учитывает оба условия |
| `ActionCatalog.h` | Копируемый `ActionCatalog` с `add(ActionDescriptor)`, `const ActionDescriptor* find(std::string_view) const`, `const std::vector<ActionDescriptor>& entries() const`, `bool accepts(const ServiceAction&) const` |
| `ActionRegistry.h` | `IAction::execute(const ServiceAction&, const ActionContext&) -> ActionResult`, виртуальный деструктор. `ActionRegistry::add(ActionDescriptor, std::unique_ptr<IAction>)` и перегрузка с `std::function` той же сигнатуры |
| `ActionRegistry.h` | `const ActionCatalog& catalog() const`, `ActionResult execute(const ServiceAction&, const ActionContext&) const` |
| `BuiltinActions.h` | `void registerBuiltinActions(ActionRegistry&)`, возможность подменить часы в тесте |
| `MqttActions.h` | `MqttActionConfig { mqtt::MqttConfig broker, std::string weather_topic, std::string music_topic }`, `validateConfig(const MqttActionConfig&)`, `registerMqttActions(ActionRegistry&, const MqttActionConfig&)` |

Каждый дескриптор содержит хотя бы один пример, хотя бы одна часть ID
на каждую сторону точки. Ссылки и указатели на описания действуют до следующего
изменения или уничтожения владельца. Уровень NLU дополнительно обнаруживает
коллизии нормализованных фраз. Функции принадлежат реестру, захваченные
по ссылке сервисы остаются у приложения. Для регистрации сценария runtime
добавляет описание в копию каталога NLU и раскрывает сценарий до обращения
к реестру. Фиктивный обработчик сценария не нужен.

Провайдеры, декодер NLU и парсер настроек используют внутреннюю библиотеку
`SmartHome::ActionJson`. Она проверяет UTF-8, границы чисел, экранирование,
повторные ключи и конец документа, затем оставляет проверку схемы вызывающему
коду. Заголовки json-c доступны только внутри этих реализаций.

## Обмен с приложением

1. `RuntimeConfig` собирает каталог из стандартных действий, явно включённых
   привязок, пользовательских реплик и сценариев. Проверка завершается до
   создания голосового стека. Каталог на весь срок жизни движка постоянен.
2. Каскад получает только описания через `NluConfig::service_actions`.
   Он выдаёт `nlu::ServiceAction` (псевдоним типа из actions).
   Локальный реестр при выполнении проверяет тот же ID и аргументы.
3. Поток реактора последовательно передаёт обычные операции устройствам
   и ставит сервисные вызовы в очередь. Внутри одного запроса соблюдается
   порядок передачи. Последующая операция не ждёт внешнего подтверждения
   предыдущей. Сервис получает только собственные данные и контекст отмены.
4. Итоги возвращаются событиями по значению. Ответ собирается в порядке
   исходного плана. Таймер, позднее событие и остановка конкурируют только
   на потоке реактора. См. [оркестрацию](../runtime/design.md#13-сервисные-действия).

## Привязки MQTT

Открывать клиент только внутри фонового вызова. Короткое отдельное соединение
на запрос упрощает изоляцию токенов и задержавшихся ответов. Использовать
чистую сессию со сгенерированным ID, подписку на одну точную тему, ограничение
полезной нагрузки и проверку SUBACK или PUBACK. Пустая тема выключает
соответствующую функцию. Хотя бы одна тема обязательна. Исключить подстановки
`+`, `#`, NUL и совпадение тем чтения и записи. Для JSON использовать json-c
со строгой проверкой типа, UTF-8 и конца ввода. Запрос для плеера сериализуется
как данные. Обработчик не интерпретирует текст как командную строку.

Ожидания ограничены сроком хода. Внутри ожиданий проверять отмену короткими
интервалами. Системные DNS, TLS и выход из библиотеки MQTT могут задержать
присоединение потока. Срок ответа ограничивает пригодность результата для
речи, жёсткой гарантии времени завершения системного вызова нет.
