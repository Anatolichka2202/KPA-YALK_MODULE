# Журнал выпуска БРП

Входной план — `BRP-Release-Plan.md` от 22.12.2026. Рабочая ветка `tu_brp_minimal`, исходный HEAD и `origin/tu_brp_minimal` совпали на [5933ae11](https://github.com/Anatolichka2202/KPA-YALK_MODULE/commit/5933ae11d1d71fdf0c19bd846ba685c8d4fd4398). Git не показывал изменений, подмодуль yaml-cpp — `f7320141` (0.8.0). [Исходный CI](https://github.com/Anatolichka2202/KPA-YALK_MODULE/actions/runs/51082666469) завершился успешно.

## BRP-01 · исходное состояние

| Компонент | Факт и ограничение |
|---|---|
| `CMakeLists.txt`, `CMakePresets.json` | Один EXE за конфигурацию, флаг `BRP_ENABLE_MANUAL_TESTS` влияет на UI, Qt SQL, ресурсы, миграции, тесты и данные. Старые пресеты и вызовы CI сохраняются для совместимости. |
| `app/windows/`, `app/portable_state.cpp` | Нативный запускатель и наследуемая блокировка уже есть. PS-обновлятор работает с раздельными ZIP и одной предыдущей версией. Переносить рабочую миграцию до замены её контрактов. |
| Соседний `package-builder/` | Ручной и графический входы, подготовка снимка исходников, раздельные сборки и старый C#-запускатель для самораспаковки. Содержит QA старого обновления, локальные SDK RTL2, bridge, FTDI и MSVC runtime. Удаление допустимо после проверенной замены. |
| `build/`, `dist/` | Сборки и инструменты остаются в `build`, QA в `build/qa`, выдача в `dist`; загруженные SDK, профили и протоколы в Git не идут. |

Исходный `БРП-alpha-0.1-20261221-144746` в рабочем дереве и текущих каталогах выпуска не найден. Ближайший доступный эталон — локальная раздельная поставка `BRP-Native-Update-Validated`. SHA-256 для ТУ — `204C7E0EEB656FB5AC7F84800344E14D8C00AD8B8C14419047F0E1CAE91F117C`, для Debug — `14825325FABE6FB8B064900E4CB158BAA1056763263A7A8370D0FDE0B2B8CE4D`. Точные значения получены через `Get-FileHash` от двух ZIP в каталоге сессии `releases`.

Команды исходной проверки: `cmake --build build/native-tu --parallel 5`, `cmake --build build/native-debug --parallel 5` и `ctest --test-dir <каталог> --output-on-failure --parallel 3`. ТУ 10/10, Debug 11/12. Исходный сценарий Debug остановился на «Не удалось открыть сохранённый прогон» при параллельном запуске. Логи `build/qa/baseline-tu.log` и `build/qa/baseline-debug.log`. Изолированный повтор сохранён в `build/qa/baseline-debug-retry.log`.

Проверяемые изменения первого этапа: общие цели CMake, разделённые выходы двух редакций, сборка зависимостей в одном чистом промежуточном каталоге, два формата поверх него. Методики и стендовые данные в этой работе не меняются.

## BRP-02 · единая конфигурация

`CMakeLists.txt` выделяет общие библиотеки и отдельные цели для двух UI, EXE, значков и данных. `CMakePresets.json` добавляет Release, RelWithDebInfo, MinSizeRel и Debug. Выходы размещаются в `build/<профиль>/editions/<редакция>/<конфигурация>`. Старый явный переключатель `BRP_ENABLE_MANUAL_TESTS` оставлен для CI, Qt Creator и прежнего сборщика.

В `build/release` выполнен цикл `cmake --preset brp-release -DBRP_TU_ONLY=OFF`, `ON`, `OFF`. После каждого шага выполнены `cmake --build --preset brp-release` и `cmake --install build/release --config Release --component brp_payload --prefix <QA>`. Получено 4, 2 и 4 EXE, включая точки входа. Два Full-комплекта и TU-only лежат в `build/qa/install-*`. Изолированный повтор исходного сценария Debug прошёл 1/1. Приёмка готовой поставки и проверка оставшихся конфигураций ведутся отдельно.
