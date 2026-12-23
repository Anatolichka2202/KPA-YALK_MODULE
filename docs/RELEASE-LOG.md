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

## REV-03 · журнал замены точек входа

До замены двух EXE сохраняются их копии и идентификатор назначения. Маркер активной версии записывается после замены обоих файлов. Если активная версия не поменялась, журнал возвращает исходные EXE. После успешной записи он очищается. `rollback` и `stable` проходят через ту же транзакцию. Запускатель с незаконченной транзакцией передаёт восстановление базовому клиенту.

`NativeUpdateSmoke.ps1 -CheckLauncherTransaction` прошёл в `build/qa/rev03/smoke-924df1`. Блокировка второго EXE и блокировка `.brp-active` отказали после подготовки новой версии, пара запускателей и активный маркер сохранили прежние хеши. Команда `repair` восстановила имитированное состояние после прерывания. Сверены разные пары EXE при E2 → E1, E1 → E2 и E2 → S. Лог `build/qa/rev03-test.log`.

## Клиентский сценарий после ревью

Нативный запускатель при наличии локальной политики запускает отдельную проверку Stable. Уведомление ждёт согласия на установку, а применение — закрытия приложения и освобождения общей блокировки. Ручная команда `check` проверяет подписанное предложение из прямого источника или API Releases. Непосредственный запуск неактивной версии блокируется перед открытием окна испытаний.

В `build/qa/review-client/smoke-462228` проверены выбор Stable по умолчанию и явный Experimental через локальный HTTP API, неизменность состояния при `check` и повторно полный сценарий отката. Лог `build/qa/client-test.log`. Реальные API Gitea и GitHub и интерактивное подтверждение уведомления этим прогоном не проверялись.

## Проверка данных после ревью

`checkReleaseData()` проверяет фактический маркер схемы, YAML, правила кадров, инженерные наборы, карту реле и SQLite в режиме чтения. Рабочая БД должна иметь известную схему, обязательные таблицы и успешный `quick_check`. `PortableMigration.py` отверг пять вариантов повреждённых файлов и подтвердил повтор миграции, восстановление из WAL и сохранение источника. Лог `build/qa/review-migration.log`, стендовая копия отсутствует. При переходе базового Setup на TU-only удаляются только известные программные DLL и шаблоны Debug, пользовательская БД остаётся в рабочей папке.

## Приёмка инфраструктуры после ревью

Пакеты собраны из `41e4abc5e86c4014ef07818955a9e1fe3d874b8b`, версия приложения `0.1.0`. Для Full упаковщики Setup, Portable и Signed Update использовали общий Release payload. Метаданные в `dist/portable/BRP/.brp/build.json` фиксируют Ninja, MinGW GCC 13.1.0, Qt 6.8.0 и RTL2 SDK 5.6. Последующие изменения тестов и документации бинарники не меняют.

| Задача | Результат | Доказательство |
|---|---|---|
| BRP-01 · аудит | Карта исходников и прежней инфраструктуры сохранена | Начало этого журнала и `docs/RELEASE.md` |
| BRP-02 · CMake | Release упакован. Debug, RelWithDebInfo и MinSizeRel инкрементально пересобраны | `build/qa/review-watch.log`, `build/qa/final-brp-debug.log`, `build/qa/final-brp-relwithdebinfo.log`, `build/qa/final-brp-minsizerel.log` |
| BRP-03 · зависимости | EXE обеих редакций запущены с системным PATH. Чистая Windows ожидает отдельной проверки | `build/qa/final-full-smoke.log`, `build/qa/final-tu-smoke.log` |
| BRP-04 · Portable | Full и TU-only выпущены. Общие EXE и DLL сверены с Setup | Те же smoke-логи и контрольные суммы ниже |
| BRP-05 · Setup | Тихая установка, повтор, блокировка, ярлыки, удаление и сохранение данных. Переход Full → TU-only → Full сохранил инженерную БД | `build/qa/final-full-0fd9db`, `build/qa/final-tu-fd8d36`, REV-01 |
| BRP-06 · миграции | YAML, JSON, SQLite WAL, неизвестная схема, отказ при повреждении БД, данные и протоколы при откате | `c695daed`, `build/qa/review-migration.log`, `build/qa/final-update-installed.log` |
| BRP-07 · подпись | CMS-кандидат проверен временным сертификатом. Повреждённая подпись и ZIP отвергнуты | `build/qa/final-contract.log`, `build/ci/artifacts/updates/stable/Full/candidate.json` |
| BRP-08 · обновление | S → E1 → E2 → E1 → E2 → S → S2 прошёл для Portable и Setup. Выбор канала проверен на локальном HTTP API | `fb2c3275`, `build/qa/final-update-portable.log`, `build/qa/final-update-installed.log` |
| BRP-09 · CI/CD | Наблюдатель ветки сам запустил полный CI. Кандидат проверен локально. Изменение одного байта в копии CMS привело к отказу от кэша | `1a9a8c4e`, `build/qa/review-watch.log`, `build/qa/review-cache-tamper.log` |
| BRP-10 · приёмка | CTest 14 из 14 за 252,93 секунды. Прерваны частичная загрузка и процесс обновлятора. Отказ миграции и очистка после повторного запуска проверены | `41e4abc5`, `build/qa/review-watch.log`, `build/qa/final-update-portable.log`, `build/qa/final-update-installed.log` |
| REV-01 · обслуживание | Совместимая переустановка сохраняет активную версию, данные и точку восстановления | `d6e79b39`, `build/qa/rev01-test.log` |
| REV-02 · Stable | Повреждённый клиент E2 и остановленный сервер не мешают возврату S с исходными данными | `3ed4b94f`, `build/qa/rev02-test.log`, оба финальных лога обновления |
| REV-03 · запускатели | Восстановлены обе точки входа после отказа записи. Откат проверен на разных хешах EXE | `e69e0cf2`, `build/qa/rev03-test.log`, оба финальных лога обновления |

Проверка после зависания измерила 15,12 секунды в Portable и Setup,
округлено из `15.1175233` и `15.1221913` в `build/qa/final-stall.log`
и `build/qa/final-stall-installed.log`. Тест добавлен в `f77d8250`.
Локальный HTTP-сервер удерживает незавершённый ответ 40 секунд.
Тест требует, чтобы клиент освободил временные файлы и сохранил активную
версию раньше. Второй лог также подтверждает переустановку базовой,
активной Stable и восстановленной Stable одним и тем же текущим Setup.
В сценариях Windows использованы копии поставки, временные каталоги и
тестовые профили. Серверы каналов, повреждения файлов, остановка сервера
обновлений и аппаратные сценарии CTest воспроизводились программно.
Исходный полный результат восстановлен из `build/qa/local-ci.log`: 14 из 14
за 258,07 секунды. Это отдельный прогон предыдущей ревизии.

Отдельный прогон Docker Desktop в режиме Linux собрал обе редакции с
Qt 6.8.3 на Ubuntu 24.04. CTest прошёл 14 из 14 за 105,13 секунды,
включая программный сценарий ЯСМ. В `build/qa/docker-build.log` сохранён
тайм-аут загрузки Qt Wayland при первой попытке. В итоговом образе
устанавливаются только Qt Base, ICU, SerialPort и системные зависимости
Qt. Сборка образа подтверждена в `build/qa/docker-build-runtime-retry.log`,
компиляция и тесты в `build/qa/docker-ctest-final.log`. Digest образа из
журнала сборки `sha256:dba0e4bdeee889bb681ca1265e9b5b3a2a81c62137eecb586bd882e2845af55b`.

| Локальный артефакт | SHA-256 по `Get-FileHash` |
|---|---|
| `dist/installer/BRP-Setup-x64.exe` | `0bf9e4abe2a3a4bc133356a869e5837fcd9ddb11325b51dd042eee8641de96da` |
| `dist/portable/BRP-Portable-x64.zip` | `6ad637c4e73fa8fbefffd9f497262f072da51b07ee70a516c825b74460b3b1b1` |
| `dist/installer/BRP-Setup-TU-only-x64.exe` | `6ba17c8ef6d5026611257557b831f0e3128acba4c6a7ab5b076f4dc4c2cc7cf7` |
| `dist/portable/BRP-Portable-TU-only-x64.zip` | `7212143b6b42aa87ff332695a1c21d74fab705e32b43729d78ad9668166af0ff` |

Кандидат Stable Full `brp-stable-0.1.0-102` локально прошёл проверку
`Publish-BrpRelease.ps1` с SHA-256 метаданных
`0db0a7be3afa59b3d424f832269236df72a0112fc550952ac388e8fb3e15460b`.
Тестовый сертификат удалён, удалённый выпуск не создан. Код возобновления
черновика и загрузка размещённых файлов с реальных Gitea и GitHub ожидают
доступов и авторизованных тестовых целей.

Команды контрольного прогона из корня проекта. Для сборки кандидата требуются
собственный тестовый сертификат и заданные в `docs/RELEASE.md` параметры.

```powershell
cmake --build --preset brp-debug
cmake --build --preset brp-relwithdebinfo
cmake --build --preset brp-minsizerel
.\release\Invoke-BrpRelease.ps1 -Channel stable -Sequence 102 -WatchInterval 2
.\tests\InstallerSmoke.ps1 -Setup dist/installer/BRP-Setup-x64.exe -Archive dist/portable/BRP-Portable-x64.zip -TuOnlySetup dist/installer/BRP-Setup-TU-only-x64.exe -Scratch build/qa/installer-next
.\tests\NativeUpdateSmoke.ps1 -Archive dist/portable/BRP-Portable-x64.zip -Setup dist/installer/BRP-Setup-x64.exe -ReinstallSetup dist/installer/BRP-Setup-x64.exe -CheckFaults -CheckLauncherTransaction -CheckDiscovery -Scratch build/qa/updates-next
```

### Оставшиеся проверки

- На чистой Windows x64 провести Setup и Portable из отдельного профиля, подтвердить запуск без SDK и нативное подтверждение фонового обновления. Windows Sandbox в текущей сессии недоступен, а `Get-VM` требует прав, которых нет у этой сессии.
- На отдельном ограниченном томе проверить исчерпание места при распаковке, миграции и резервировании. Испытание с реальным исчерпанием места и отключением питания в этот прогон не входило.
- На согласованных тестовых Gitea и GitHub проверить продолжение черновика и загрузку из опубликованного релиза. Для рабочего Stable нужны сертификат выпуска, явное подтверждение приёмки и подтверждение лицензий. В `build/qa/review-watch.log` компилятор Inno Setup 6.7.4 вывел `Non-commercial use only`. [Условия Inno Setup](https://jrsoftware.org/inno-setup/purchase/terms).
- После разрешения подключить макет с MB26.20/RTL2 и оформить актуальный подписанный протокол. Прежний протокол ЯСМ от 21.12.2026 хранится в агентском архиве `reports/2026-12-22/yasm/TU_BRP_20261221_124646_705_7d42d249.txt`.
- Старый сборщик, его зависимости MB26.20 и архивные протоколы сохранены до отдельной проверки полного функционального соответствия. Карта агентского репозитория обновлена коммитом `563d29c`.
