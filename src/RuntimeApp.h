/** @file RuntimeApp.h
 * @brief Основной цикл приложения и упорядоченное завершение.
 */
#pragma once

namespace smart_home::runtime {
struct RuntimeConfig;
/** @brief Обслуживает консоль и события до exit, EOF или сигнала.
 * @param config Проверенные настройки, заимствованные на время вызова.
 * @pre Вызывается из основного потока с доступным stdin.
 * @return 0 после успешного финального сохранения и закрытия графа, иначе 1.
 * @throws std::exception При ошибке запуска служб или работы реактора.
 */
int runRuntime(const RuntimeConfig &config);
} // namespace smart_home::runtime
