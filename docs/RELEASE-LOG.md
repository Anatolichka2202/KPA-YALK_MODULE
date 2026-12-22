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

## BRP-03 · общий каталог поставки

`brp_prepare_payload` запускает `cmake --install` для одной Release-сборки, объединяет зависимости через `windeployqt`, проверяет PE AMD64 у EXE, библиотек и обязательных плагинов, записывает версии и SHA-256 в `.brp/build.json`. При отсутствии FTDI или MSVC runtime упаковка останавливается с именем соответствующей настройки. Заголовки закрытого RTL2 SDK берутся из локальной копии. Для MinGW SDK размещён в `build/dependencies/rtl2-sdk`: апостроф в имени исходной папки дробил пути заголовков в зависимостях GCC/Ninja и вызывал пересборку.

`cmake --build --preset brp-release --target brp_prepare_payload` собрал `build/release/delivery/Release/Full/BRP`. Повторный вызов не компилировал и не запускал `windeployqt` (`build/qa/prepare-repeat.log`). Оба EXE запущены из копии в каталоге с кириллицей и пробелами через `tests/ReleaseLaunch.ps1`. PATH ограничен системными каталогами, использован поставляемый `qwindows.dll`. Чистая отдельная Windows и оборудование ещё не проверены. [Правила развёртывания Qt](https://doc.qt.io/qt-6.8/windows-deployment.html).

## BRP-04 · единый Portable

`cmake --build --preset brp-release --target package_portable` берет общий payload. Выдача — `dist/portable/BRP` и `dist/portable/BRP-Portable-x64.zip`. Для `BRP_TU_ONLY=ON` — `BRP-Portable-TU-only-x64.zip`. Перед архивированием сверяются хеши всех шести пар данных Full и трёх пар TU-only. Служебные сведения находятся в `.brp`.

Запустили ТУ и Debug Full и единственный ТУ из TU-only после распаковки и переноса в каталог с кириллицей и пробелами. Отметка в пользовательском YAML дошла из корневого профиля до рабочего, хеши совпали. В TU-only отсутствовал `brp_debug.exe`. `build/qa/portable-OFF.log` и `portable-ON.log` содержат результаты упаковки. Окончательные хеши первой вехи снимаются после сборки установщика.
