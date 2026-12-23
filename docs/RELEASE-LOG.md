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

## BRP-05 · установщик и первая выдача

`cmake --build --preset brp-release --target package_installer package_portable` сформировала Full и TU-only с единым payload для каждого состава. Inno Setup 6.7.4 получен из [официального выпуска](https://github.com/jrsoftware/issrc/releases/tag/is-6_7_4), SHA-256 инструмента `a549929319f9120716677c685535ca4671e4b937b5fdc87e2585f32d8eb30e8c`. Подпись загрузки проверена через Authenticode, издатель Pyrsys B.V.

В `build/qa/setup-full-9824d6` и `build/qa/setup-tu-6ee05d` сохранены логи тихой установки и удаления. `tests/InstallerSmoke.ps1` проверил оба состава, отказ при удерживаемой блокировке, повторную установку, запуск из ярлыков с системным PATH, побайтовое совпадение общих EXE/DLL с Portable и сохранение профиля и протокола после удаления. Inno записал `Administrative install mode: No`. Более ранней установленной версии и отдельной чистой машины в этом тесте не было.

| Выдача | SHA-256 |
|---|---|
| `dist/installer/BRP-Setup-x64.exe` | `4eb96c84acf5b6506d688e4da9fb02186b6a2dc902c2b44128451531bfa40428` |
| `dist/portable/BRP-Portable-x64.zip` | `ca493a88a638ab40102b647753be9f3ad7b4fe97f81f4c9a92c3ba68226f192c` |
| `dist/installer/BRP-Setup-TU-only-x64.exe` | `877dd273b4d5c8ee53bbf4f52bf9dbb5e700b3d2e7f57797b7cdca239966c8a6` |
| `dist/portable/BRP-Portable-TU-only-x64.zip` | `cafec65dae260b33106ba480be3735fa8e0501dcddb3856aeba43f82cfe09cb8` |

Поставки выпущены локально как контрольные артефакты вехи A. Инструкция в `docs/RELEASE.md`.

## BRP-06 · миграции

Штатный мигратор приложения принимает отдельную папку назначения, сохраняет конфликт профилей и старые правила выпуска, применяет штатный переход JSON 1 → 2, собирает SQLite с WAL в проверенный снимок без внешних sidecar-файлов. Метаданные SQLite проверяются до публикации одного файла. Неизвестная версия оставляет исходник и WAL побайтово прежними.

`tests/PortableMigration.py` пройден из Release Debug на `build/qa/migration-3cef24`. Проверены конфликт YAML, повтор миграции, структура JSON и сохранённая запись SQLite из WAL. Неизвестный YAML не создал маркер успеха. Сценарий переключения программы между версиями относится к BRP-08.

## BRP-07 · подписанный пакет

`package_update` использует тот же payload CMake и выпускает единый ZIP, `manifest.json` и отделённую подпись CMS `.p7s`. Валидатор `brp_update.exe verify` использует Windows Crypt32, сверяет закреплённый SHA-256 сертификата, метаданные, размер и SHA-256 ZIP. Право подписи не берётся из пакета. Раздельные пакеты предыдущего формата отклоняются.

`tests/ReleaseContract.ps1` подтвердил принятие подписанного пакета и отказ для другого канала, состава, старой последовательности, чужого сертификата, изменения манифеста и изменения ZIP. Проверки в `build/qa/release-contract-fba1d0`. Вызов `cmake --build --preset brp-release --target package_update` выпустил и нативно проверил Stable Full с тестовым сертификатом в `build/qa/signed-cmake/updates/stable/Full`. Ключ тестового сертификата удалён, хранилище доверия не менялось. [Windows Crypt32](https://learn.microsoft.com/en-us/windows/win32/api/wincrypt/nf-wincrypt-cryptverifydetachedmessagesignature).

## BRP-08 · применение и восстановление

Нативный клиент выполняет `apply`, `status`, `rollback` и `stable`. Выбор происходит только по указанному каналу; автоматический выбор Experimental отсутствует. После проверки подписи, состава, архива и миграции он выполняет проход приложения без GUI и команд оборудованию. Программа и данные привязаны к одному атомарно переключаемому указателю. Якорь Stable хранится независимо от предыдущей Experimental. Старые экспериментальные данные переносятся в `.brp-recovery`. Лаунчеры меняет отдельный процесс обновлятора под той же блокировкой. Следующий запуск обновлятора передаётся версии из активного runtime.

`NativeUpdateSmoke.ps1` прошёл на Full Portable и Full Setup (`build/qa/native-portable-ccd8b1`, `build/qa/native-installed-96df71`). Проверены S → E1 → E2 → E1 → E2 → S → S2, E2 по локальному HTTP, отказ Experimental без Stable, нерабочий EXE, недоступная сеть, сохранение БД, профиля и протоколов, а также блокировка при прямом запуске и после остановки родительского лаунчера. В начале прогона удалён имитированный остаток прерванной подготовки. Версии и сертификат были тестовыми. Проверка длительного обрыва загрузки и фактического отключения питания машины в эти прогоны не входила.

## REV-01 · обслуживание обновлённой установки

Под общей блокировкой Setup проверяет состав, пятистрочное состояние обновлений и наличие данных у активной, предыдущей и Stable-версии. Для совместимой обновлённой установки он обновляет регистрацию и ярлыки, сохраняя базовый и активный runtime, историю, профиль, БД и протоколы. Обычный Setup без истории обновлений сохраняет прежний способ установки.

`NativeUpdateSmoke.ps1` с `-Setup` и `-ReinstallSetup` прошёл на исходном Setup и исправленном Setup. Сверены хеши при переустановке базовой установки, активной Stable и после возврата с Experimental. Журналы `build/qa/rev01-test.log` и `build/qa/rev01/smoke-61361c/maintenance-*.log`. Локальный Full Setup для этого этапа — `build/qa/rev01/installer/BRP-Setup-x64.exe`, SHA-256 `5cc850b9d34b02a5ba170f243e0ed1415b61a6d5d466c2f0ed98c5126a8d86`.

## REV-02 · независимое восстановление

Базовый `runtime/brp_update.exe` исполняет `stable`, `rollback` и `status` сам. Только `apply` использует клиент активного runtime. В `build/qa/rev02/smoke-c3cb07` пройден S → E1 → E2, клиент E2 заменён негодным файлом, локальный сервер остановлен. Команда `stable` восстановила S с теми же хешами YAML и SQLite, дальнейшее обновление S2 прошло. Лог `build/qa/rev02-test.log`.
