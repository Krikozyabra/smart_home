# План реализации модуля nlu

Статус: план составлен; реализация ещё не начата.
Основание: [spec.md](spec.md), [design.md](design.md), `AGENTS.md`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), CMake 3.20+, публичный API C++17.

---

## 1. Соответствие требованиям спецификации

| Требование | Реализация | Способ проверки |
|---|---|---|
| **NLU-001** | `NluConfig` и `validateConfig()` | Юнит-тесты путей, потоков `1..4`, порогов, размеров контекста |
| **NLU-002** | `HomeContextSnapshot`, `PendingClarification`, отсутствие ссылок на живые хранилища | Тесты независимого снимка и смены ревизии |
| **NLU-003** | `Stage1FastRouter` (ONNX) + `Stage2LlamaFallback` (`llama.cpp` + GBNF + KV-кэш) | Тесты маршрутизации по порогу/отрыву и эскалации через `Testing.h` |
| **NLU-004** | Полный набор `NluAction` (устройства, группы, чтение, `scan`/`save`, правки онтологии, `Clarify`/`Reject`) | Тесты разбора и сериализации каждого варианта действия |
| **NLU-005** | `AmbiguityPolicy` (`Clarify` по умолчанию, `ApplyToGroup`, `Reject`) и смена во время работы | Тесты переключения политики и поведения при неоднозначной цели |
| **NLU-006** | `ActionValidator` по `HomeContextSnapshot` и `CapabilityCatalog`, запрет сырого Cypher | Негативные тесты с несуществующими ID, неверной операцией и значениями вне границ |
| **NLU-007** | `NluResult` собственными копиями, отказ на пустом вводе, `invalid_argument` на битом UTF-8 | Тесты пустых/пробельных строк и некорректных UTF-8 байтов |
| **NLU-008** | C++17 заголовки, PIMPL, прогрев в конструкторе, последовательный инференс | Тест отдельного C++17-потребителя и повторных вызовов |
| **NLU-009** | `invalid_argument` / `runtime_error`, диагностика через `SmartHome::Logging` | Негативные тесты сбоев моделей и инференса |

---

## 2. Последовательность работ (Work Breakdown Structure)

### Шаг 1: Инфраструктура сборки и SDK
- [ ] 1.1. Создать `cmake/LlamaCpp.cmake` (поиск установленного SDK через `SMART_HOME_LLAMA_DIR` либо опциональная сборка `FetchContent` при `SMART_HOME_FETCH_LLAMA_CPP=ON`, без сети по умолчанию).
- [ ] 1.2. Создать каталог `nlu/` (`include/nlu/`, `src/`, `CMakeLists.txt`).
- [ ] 1.3. Настроить таргет `smart_home_nlu` (`SmartHome::Nlu`) под флагом `SMART_HOME_BUILD_NLU` (по умолчанию `OFF`), C++17 и `-Wall -Wextra -Wpedantic`, с `PRIVATE` зависимостями `SmartHome::OnnxRuntime`, `llama`, `SmartHome::Drivers`, `SmartHome::Logging`.
- [ ] 1.4. Подключить `nlu` в корневой `CMakeLists.txt` и добавить `nlu` и `specs/nlu` в `cmake/Docs.cmake`.

### Шаг 2: Публичные контракты C++17
- [ ] 2.1. Реализовать `NluConfig.h` и `NluConfig.cpp` (`AmbiguityPolicy`, `NluConfig`, `validateConfig()`).
- [ ] 2.2. Реализовать `NluTypes.h` (`HomeContextSnapshot`, `NluAction`, `PendingClarification`, `NluResult`).
- [ ] 2.3. Реализовать `INluEngine.h` и `CascadeNluEngine.h` с полной русской Doxygen-документацией.

### Шаг 3: Внутренняя реализация Way 6A
- [ ] 3.1. Реализовать `RussianTextNorm.h/.cpp` (нормализация UTF-8, числительные, цвета, нечёткое сопоставление).
- [ ] 3.2. Реализовать `Stage1FastRouter.h/.cpp` (токенизация + ONNX Runtime сессия + косинусное ранжирование и извлечение слотов).
- [ ] 3.3. Реализовать `GrammarBuilder.h/.cpp` (генерация GBNF из `HomeContextSnapshot`).
- [ ] 3.4. Реализовать `Stage2LlamaFallback.h/.cpp` (`llama.cpp` PIMPL, KV-кэш префикса по `revision`, grammar-constrained сэмплирование).
- [ ] 3.5. Реализовать `ActionValidator.h/.cpp` и `CascadeNluEngine.cpp` (сборка обеих ступеней, `AmbiguityPolicy`, обработка `PendingClarification`, `Testing.h` швы для тестов).

### Шаг 4: Тестирование и документация
- [ ] 4.1. Создать `tests/NluTests.cpp` (без реальных весов и сети: валидация, каскад Stage 1 / Stage 2 через `Testing.h`, GBNF, `ActionValidator`, политики неоднозначности, правки онтологии, разрешение `PendingClarification`, битый UTF-8).
- [ ] 4.2. Создать opt-in бенчмарк `tests/NluModelTests.cpp` (замер hit-rate Stage 1 vs Stage 2, точности, задержки и пикового RSS на реальных моделях).
- [ ] 4.3. Зарегистрировать цели в `tests/CMakeLists.txt`.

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
