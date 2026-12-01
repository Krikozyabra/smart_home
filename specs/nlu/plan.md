# План реализации модуля nlu

Статус: план составлен; реализация ещё не начата.
Основание: [spec.md](spec.md), [design.md](design.md), `AGENTS.md`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), CMake 3.20+, публичный API C++17.

---

## 1. Соответствие требованиям спецификации (первая итерация)

| Требование | Реализация | Способ проверки |
|---|---|---|
| **NLU-001** | `NluConfig` (`fast_intents_path`, `context_tokens >= 512`, запас `>= 384`) и `validateConfig()` | Юнит-тесты путей, потоков `1..4`, порогов, размеров контекста |
| **NLU-002** | `HomeContextSnapshot` (`topology_revision`, `state_revision`), `PendingClarification` | Тесты независимого снимка и раздельной инвалидации ревизий |
| **NLU-003** | `RussianTextNorm`, разрешение `PendingClarification`, `Stage1FastRouter` (ONNX, `allow_spinning=0`) + `Stage2LlamaFallback` (`llama.cpp` + GBNF + KV-кэш) | Тесты маршрутизации по порогу/отрыву, удержания KV-кэша при смене только `state_revision` |
| **NLU-004** | Набор `NluAction` первой итерации (устройства, группы, чтение, `scan`/`save`, `AddOrUpdateRoom`, `AssignDeviceRoom`, `AddDeviceRequest` без ID, `Clarify`/`Reject`) | Тесты разбора и валидации каждого варианта действия |
| **NLU-005** | `AmbiguityPolicy` (`Clarify` по умолчанию, `ApplyToGroup`, `Reject`) и безопасное переключение в одном потоке | Тесты переключения политики и поведения при неоднозначной цели |
| **NLU-006** | `ActionValidator` по `HomeContextSnapshot` и `CapabilityCatalog`, запрет сырого Cypher | Негативные тесты с несуществующими ID, пустой группой, неверной связкой `ability_id`/`operation_id` и значениями вне границ |
| **NLU-007** | `NluResult` без финального `spoken_reply` (ответ перенесён в `runtime`), `Reject` на пустом вводе, `invalid_argument` на битом UTF-8 | Тесты пустых/пробельных строк и некорректных UTF-8 байтов |
| **NLU-008** | C++17 заголовки, PIMPL, прогрев в конструкторе, последовательный инференс | Тест отдельного C++17-потребителя, move-состояния и повторных вызовов |
| **NLU-009** | `invalid_argument` / `runtime_error`, диагностика через `SmartHome::Logging` | Негативные тесты сбоев моделей и инференса |

---

## 2. Последовательность работ (Work Breakdown Structure)

### Шаг 1: Инфраструктура сборки и SDK
- [ ] 1.1. Создать `cmake/LlamaCpp.cmake` (поиск установленного SDK через `SMART_HOME_LLAMA_DIR` либо опциональная сборка `FetchContent` при `SMART_HOME_FETCH_LLAMA_CPP=ON`, без сети по умолчанию; явное отключение GPU-бэкендов `GGML_CUDA=OFF`/`GGML_VULKAN=OFF`/`GGML_METAL=OFF` и флаги для ARM Cortex-A72 на RPi 4b).
- [ ] 1.2. Создать каталог `nlu/` (`include/nlu/`, `src/`, `CMakeLists.txt`).
- [ ] 1.3. Настроить таргет `smart_home_nlu` (`SmartHome::Nlu`) под флагом `SMART_HOME_BUILD_NLU` (по умолчанию `OFF`), C++17 и `-Wall -Wextra -Wpedantic`, с `PRIVATE` зависимостями `SmartHome::OnnxRuntime`, `llama`, `SmartHome::Drivers`, `SmartHome::Logging`.
- [ ] 1.4. Подключить `nlu` в корневой `CMakeLists.txt` и добавить `nlu` и `specs/nlu` в `cmake/Docs.cmake`.

### Шаг 2: Публичные контракты C++17
- [ ] 2.1. Реализовать `NluConfig.h` и `NluConfig.cpp` (`AmbiguityPolicy`, `NluConfig`, `validateConfig()`).
- [ ] 2.2. Реализовать `NluTypes.h` (`HomeContextSnapshot` с `topology_revision`/`state_revision`, `PendingClarification`, `NluAction`, `NluResult`).
- [ ] 2.3. Реализовать `INluEngine.h` и `CascadeNluEngine.h` с полной русской Doxygen-документацией.

### Шаг 3: Внутренняя реализация Way 6A
- [ ] 3.1. Реализовать `RussianTextNorm.h/.cpp` (проверка UTF-8, снятие ведущего обращения «нафаня» и вводных, числительные, цвета, нечёткое сопоставление).
- [ ] 3.2. Реализовать `Stage1FastRouter.h/.cpp` (WordPiece-токенизация + ONNX Runtime сессия с `allow_spinning=0` + косинусное ранжирование по `fast_intents_path` и извлечение слотов).
- [ ] 3.3. Реализовать `GrammarBuilder.h/.cpp` (генерация компактной GBNF по `topology_revision`).
- [ ] 3.4. Реализовать `Stage2LlamaFallback.h/.cpp` (`llama.cpp` PIMPL, KV-кэш префикса по `topology_revision`, grammar-constrained сэмплирование).
- [ ] 3.5. Реализовать `ActionValidator.h/.cpp` и `CascadeNluEngine.cpp` (разрешение `PendingClarification` до классификации, сборка каскада, `AmbiguityPolicy`, `Testing.h` швы для тестов).

### Шаг 4: Тестирование и документация
- [ ] 4.1. Создать `tests/NluTests.cpp` (без реальных весов и сети: валидация, каскад Stage 1 / Stage 2 через `Testing.h`, раздельная инвалидация `topology_revision`/`state_revision`, GBNF, `ActionValidator`, политики неоднозначности, `AddOrUpdateRoom`/`AssignDeviceRoom`/`AddDeviceRequest`, разрешение `PendingClarification`, битый UTF-8).
- [ ] 4.2. Создать opt-in бенчмарк `tests/NluModelTests.cpp` (замер hit-rate Stage 1 vs Stage 2, точности, задержки и пикового RSS на реальных моделях).
- [ ] 4.3. Зарегистрировать цели в `tests/CMakeLists.txt`.

### Вторая итерация (вне текущего объёма)
- Расширение `NluAction` операциями удаления/переименования устройств и удаления/отвязки комнат после реализации `ST-010`/`ST-011`, `DM-007`/`DM-008`, `DeviceRegistry::remove()` и ослабления `validateGraph()` в `src/main.cpp`.

---

## 3. План верификации

```sh
cmake -B build -S . -DSMART_HOME_BUILD_NLU=ON
cmake --build build -j 4
ctest --test-dir build --output-on-failure
cmake --build build --target docs
clang-format --dry-run --Werror nlu/include/nlu/*.h nlu/src/*.h nlu/src/*.cpp tests/NluTests.cpp
git diff --check
```

- Дополнительно выполнить проверку `NluTests` с AddressSanitizer и UndefinedBehaviorSanitizer.
- Замеры реального времени Stage 1/Stage 2 и потребления RAM на Raspberry Pi 4b провести отдельно через `NluModelTests` и явно зафиксировать как аппаратную проверку.
