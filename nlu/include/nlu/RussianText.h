/** @file RussianText.h
 *  @brief Нормализация коротких русскоязычных реплик.
 */
#pragma once

#include <string>
#include <string_view>

namespace smart_home::nlu {

/** @brief Возвращает слова реплики в нижнем регистре через пробел.
 *  @param text Входной UTF-8, действительный до возврата.
 *  @return Нормализованные слова без удаления обращения или слов-паразитов.
 *  Пустой текст и текст только из разделителей дают пустую строку.
 *  @throws std::invalid_argument Некорректный UTF-8.
 */
std::string normalizeRussianText(std::string_view text);

} // namespace smart_home::nlu
