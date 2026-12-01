# План реализации модуля storage (Унифицированное завершение и dump)

Статус: требования ST-001–ST-009 выполнены и проверены; расширение ST-010–ST-011
добавлено в план (раздел 5) и ещё не реализовано.
Согласовано со спецификацией [spec.md](spec.md) и [design.md](design.md).
Основание: `specs/storage/spec.md`, `specs/storage/design.md`, `specs/ontology/spec.md`, `AGENTS.md`.

## 1. Соответствие требованиям спецификации

| Требование | Описание | Реализация | Способ проверки |
|---|---|---|---|
| **ST-001..ST-003** | Базовые операции инвентаря (`insert`, `findByPhysicalId`, `getAll`) | Реализации в `InMemoryDeviceStorage` и `SQLiteDeviceStorage` | `StorageTests.cpp`, `SQLStorageTests.cpp` |
| **ST-004..ST-005** | Атомарный `dumpToFile(path)` по 6-этапному протоколу | `storage_detail::dumpToFile` через SQLite backup API, fsync и rename | `SQLiteDumpTests.cpp` |
| **ST-006** | Деструктор как безопасный `noexcept` fallback для автодампа | `~SQLiteDeviceStorage` вызывает `close()` с перехватом исключений и логированием | `SQLiteDumpTests.cpp` (проверка лога и отсутствия исключений) |
| **ST-007** | `dumpToFile(path)` через `IDeviceStorage` (InMemory даёт `logic_error`) | Чисто виртуальный метод в интерфейсе | `SQLiteDumpTests.cpp` |
| **ST-008** | Явный метод `close()`, идемпотентность, проброс ошибок, защита `logic_error` | Метод `close()` в `IDeviceStorage`, `SQLiteDeviceStorage`, `InMemoryDeviceStorage` | `StorageTests.cpp`, `SQLStorageTests.cpp`, `SQLiteDumpTests.cpp` |

## 2. Последовательность работ

- [x] 1. **Обновление спецификаций и технических решений**:
  - Зафиксировать требование ST-008 в [specs/storage/spec.md](spec.md).
  - Сформировать [specs/storage/design.md](design.md) и [specs/storage/plan.md](plan.md).
- [x] 2. **Интерфейс `IDeviceStorage` (`storage/include/storage/interfaces/IDeviceStorage.h`)**:
  - Объявить чисто виртуальный метод:
    ```cpp
    virtual void close() = 0;
    ```
  - Документировать поведение, идемпотентность и исключения на русском языке (Doxygen).
- [x] 3. **Реализация в `InMemoryDeviceStorage`**:
  - Добавить поле `bool closed_ = false;` и приватный `ensureOpen()`.
  - Реализовать метод `close()`: устанавливает `closed_ = true`.
  - Вызывать `ensureOpen()` в `insert`, `findByPhysicalId`, `getAll`, `dumpToFile`
    до проверки аргументов с выбросом `std::logic_error("Storage is closed.")`.
- [x] 4. **Реализация в `SQLiteDeviceStorage`**:
  - Использовать `database == nullptr` как единственный признак закрытого
    состояния; проверять его в приватном `ensureOpen()`.
  - Реализовать метод `close()`:
    - Проверка `if (database == nullptr) return;`.
    - Если `!dump_path.empty()`, выполнить `dumpToFile(dump_path)`.
    - Закрыть соединение `sqlite3_close_v2(database)` с проверкой результата.
    - Сбросить указатель `database = nullptr` только после успеха.
    - При сбое автодампа или закрытия выбросить `std::runtime_error`.
    - При ошибке автодампа оставить соединение доступным для повторного close.
  - Обновить методы `insert`, `findByPhysicalId`, `getAll`, `dumpToFile`:
    вызвать `ensureOpen()` до проверки аргументов и обращения к ресурсам.
  - Обновить деструктор `~SQLiteDeviceStorage()`:
    - Вызвать `close()` в блоке `try-catch`.
    - Ошибки логировать через `logging::log(logging::Level::Error, ...)`.
    - При неудаче резервного close освободить оставшееся соединение.
- [x] 5. **Тестирование**:
  - Добавить проверки `close()` в `tests/StorageTests.cpp` для `InMemoryDeviceStorage`.
  - Добавить проверки `close()` в `tests/SQLStorageTests.cpp` для `SQLiteDeviceStorage`.
  - Добавить проверки автодампа в `close()`, проброса ошибок, идемпотентности и запрета вызовов после закрытия в `tests/SQLiteDumpTests.cpp`.
  - Проверить повторный close после отказов до и после rename, изменившееся
    назначение автодампа, отсутствие логирования явных ошибок, освобождение
    соединения и последнюю попытку деструктора после неудачного явного close.
- [x] 6. **Верификация**:
  - Сборка: `cmake --build build`.
  - Запуск тестов: `ctest --test-dir build -R storage --output-on-failure`.
  - Запуск тестов: `ctest --test-dir build -R sqlite_dump --output-on-failure`.
  - Сборка документации: `cmake --build build --target docs`.

## 3. План верификации

### Автоматизированные тесты
```sh
# Сборка
cmake --build build

# Запуск тестов хранилища
ctest --test-dir build -R '^(storage_tests|sql_storage_tests)$' --output-on-failure
ctest --test-dir build -R '^sqlite_dump' --output-on-failure

# Полный прогон тестов
ctest --test-dir build --output-on-failure

# Документация Doxygen
cmake --build build --target docs
```

## 4. Результат проверки

- `cmake --build build -j2` — успешно.
- `ctest --test-dir build -R '^(storage_tests|sql_storage_tests|sqlite_dump_tests)$' --output-on-failure` — 3/3 успешно.
- `ctest --test-dir build --output-on-failure` — 29/29 успешно.
- `cmake --build build --target docs` — успешно, предупреждений Doxygen нет.
- `git diff --check` — успешно.

Проверки на Raspberry Pi и физическое отключение питания не выполнялись.

## 5. План расширения (ST-010–ST-011)

| Требование | Описание | Реализация | Способ проверки |
|---|---|---|---|
| **ST-010** | `updateName(id, name)` с сохранением ключей и ID | `IDeviceStorage::updateName`, `InMemoryDeviceStorage`, `SQLiteDeviceStorage` | `StorageTests.cpp`, `SQLStorageTests.cpp` |
| **ST-011** | `remove(id)` с сохранением монотонного счётчика ID | `IDeviceStorage::remove`, `InMemoryDeviceStorage`, `SQLiteDeviceStorage` | `StorageTests.cpp`, `SQLStorageTests.cpp` |

### Последовательность работ
- [ ] 5.1. Объявить `updateName` и `remove` в `storage/include/storage/interfaces/IDeviceStorage.h` с русской Doxygen-документацией.
- [ ] 5.2. Реализовать оба метода в `InMemoryDeviceStorage` (без уменьшения `next_local_id`) и `SQLiteDeviceStorage` (параметризованные `UPDATE` / `DELETE`, `ensureOpen()`, запрет `NUL`).
- [ ] 5.3. Добавить проверки в `tests/StorageTests.cpp` и `tests/SQLStorageTests.cpp` (успех, отсутствующий ID, повторный `remove`, кириллица и апострофы, запрет `NUL`, `logic_error` после `close()`).
- [ ] 5.4. Проверить сборку, `ctest --test-dir build -R 'storage|sqlite_dump' --output-on-failure`, `docs`, `clang-format` и `git diff --check`.
