# Сборка и установка БРП

Для выпуска на Windows x64 нужны Git, CMake с поддержкой пресетов версии 3,
Ninja, Qt 6.8.0 MinGW x64 с Qt SerialPort, GCC 13.1.0 и Inno Setup 6.
Параметры поставки проверяет `brp_prepare_payload`. Qt и MSVC runtime
распространяются по своим лицензиям. RTL2 SDK и драйверный runtime берутся из
разрешённых локальных комплектов. Заголовки SDK и импортная библиотека в
поставку не входят. Установку системных драйверов приборов и VISA выполняет
служба стенда отдельно.

## Сборка

Актуализируйте подмодуль, добавьте Qt и MinGW в PATH и задайте корень Qt через
`CMAKE_PREFIX_PATH` при настройке CMake. Для RTL2 и MSVC доступны одноимённые
кэш-переменные `RTL2_ROOT`, `RTL2_BRIDGE_DIR`, `RTL2_FTD2XX_DLL`,
`BRP_VC_RUNTIME_DLL` либо переменные среды с префиксом `BRP_`.
Храните SDK вне каталогов с апострофом: MinGW и Ninja не согласуют
такие пути в списке зависимостей. Для компилятора Inno укажите `BRP_ISCC`
или добавьте каталог `ISCC.exe` в PATH.

```powershell
git submodule update --init --recursive
cmake --preset brp-release -DBRP_ENABLE_MB2620=ON
cmake --build --preset brp-release --target package_installer package_portable
cmake --build --preset brp-release
ctest --test-dir build/release --output-on-failure
```

Для TU-only повторите настройку с `-DBRP_TU_ONLY=ON`. Для возврата Full
используйте `-DBRP_TU_ONLY=OFF`. Дополнительные пресеты — `brp-debug`,
`brp-relwithdebinfo` и `brp-minsizerel`. Исходный режим диагностики с
передатчиком ПК доступен как `engineering-debug-manual-counter`.

| Файл | Состав |
|---|---|
| `dist/installer/BRP-Setup-x64.exe` | Full |
| `dist/portable/BRP-Portable-x64.zip` | Full |
| `dist/installer/BRP-Setup-TU-only-x64.exe` | Только ТУ |
| `dist/portable/BRP-Portable-TU-only-x64.zip` | Только ТУ |

У каждого файла рядом контрольная сумма `.sha256`. Папка
`dist/portable/BRP` соответствует последнему собранному Portable.
Компонент `brp_payload` и развёрнутый Qt runtime сохраняются в
`build/release/delivery/Release/<состав>/BRP`.

## Установка и данные

Setup устанавливает программу для текущего пользователя в
`%LOCALAPPDATA%\Programs\BRP`, ярлыки находятся в группе «БРП» меню «Пуск».
Рабочие настройки — `%LOCALAPPDATA%\BRP\data`, отчёты — `%LOCALAPPDATA%\BRP\reports`.
Тихий запуск поддерживает `/VERYSILENT /SUPPRESSMSGBOXES /NORESTART`.
Папку данных можно указать при первой установке через `/BRPDATA="..."`.
Повторная установка оставляет существующие данные. Деинсталлятор удаляет
программу и ярлыки, рабочая папка данных сохраняется.

Для Portable распакуйте архив в доступную на запись папку. Запускайте
`brp_tu.exe` или `brp_debug.exe` из корня. Рабочий профиль в
`data/stand_brp.yaml`, каталог `runtime` переносится вместе с запускателями.

## Данные при переходе на новый выпуск

| Файлы | Владелец и правило переноса |
|---|---|
| `stand_brp.yaml` | Профиль стенда. В Portable до обновления корневая копия приоритетна. Схема 1 сохраняется побайтово. Отличающаяся внутренняя копия сохраняется в `.brp-preserved/stand_brp.previous-runtime.yaml`. |
| `frame_checks.yaml`, `yagr_wiring.yaml` | Определения поставки. Новая версия использует свои определения. Отличающиеся прежние файлы сохраняются в `.brp-preserved` для сопоставления. |
| `brp_addresses.json`, `e2010_monitor.json` | Пользовательские наборы. Схема 1 мигрирует в 2 через штатную модель, схема 2 сохраняется в исходном виде. |
| `parameters.db` | База инженерной редакции. В снимке учитываются журнал или WAL, выполняется `quick_check`, `user_version` 0 повышается до 1. |
| `reports/` | Протоколы и файлы восстановления. Переустановка и обычное удаление программы сохраняют их. |

Приложение мигрирует данные только в отдельную папку. При ошибке служебный
маркер завершения отсутствует, исходная версия и её данные остаются доступными.

## Обновление и возврат

`runtime/brp_update.exe` — клиент Windows. Выберите канал явно и укажите
манифест в проверенном источнике и SHA-256 сертификата, полученный отдельно.
Пакет исходной поставки остается работоспособным без сети. Для
Experimental требуется уже проверенная версия Stable, совпадающая с
`baseStableRevision` в манифесте.

```powershell
.\runtime\brp_update.exe apply --channel stable --manifest $stableManifest --pin $stablePublisher
.\runtime\brp_update.exe apply --channel experimental --manifest $experimentalManifest --pin $experimentalPublisher
.\runtime\brp_update.exe status
.\runtime\brp_update.exe rollback
.\runtime\brp_update.exe stable
```

При использовании `--feeds <локальный JSON>` ключи `stable` и `experimental`
хранят `pin` и один из URL: `manifest` либо `releaseApi`. Укажите эндпоинт
Gitea для Stable и явный prerelease GitHub для Experimental. Выбирайте
эндпоинты, относящиеся к установленному составу. Подписанные метаданные
проверяются по каналу и составу. По умолчанию выбирается только Stable.
Ошибка загрузки Stable не вызывает обращение к Experimental. Клиент
использует системный Windows `tar.exe` для распаковки подписанного ZIP,
приложения можно запускать при недоступной сети.

Проверка без установки: `runtime/brp_update.exe check --feeds <файл>`.
Для фоновой проверки Stable поместите тот же JSON в `.brp/feeds.json` в
корне Portable либо в рабочей папке данных Setup. Запускатель открывает
БРП сразу. Если найден подписанный Stable, отдельное уведомление предлагает
установить его после закрытия приложения. Experimental запускается только
явной командой с `--channel experimental`.

Запускатель и непосредственно запущенное приложение удерживают одну
блокировку. Обновлятор мигрирует данные и проверяет готовность EXE без
обращения к оборудованию. Активная версия меняется после этих проверок.
Программа предыдущей версии и проверенная Stable остаются доступны
локально. При очистке неактивных версий их данные остаются в
`.brp-recovery/<идентификатор>` в рабочей папке данных. Для возврата на
Stable сеть не требуется.

Из старых раздельных ZIP переходите через перенос пользовательских данных
в новый Full или TU-only. Новый клиент отвергает их формат обновления.

## Локальный CI и публикация

На сборочном Windows-ПК используйте PowerShell 7.4 и ту же конфигурацию
инструментов, что для ручной сборки. `-WatchInterval 30` проверяет выбранную
ветку каждые 30 секунд и запускает CI на чистой ревизии. `-IfChanged`
проверяет ревизию, базовый Stable, состав, последовательность, размер
и SHA-256 каждого файла. Последовательность относится к каналу
и составу. `BRP_SIGNER_THUMBPRINT` указывает на сертификат в
`CurrentUser/My`, `BRP_PUBLISHER_SHA256` задаёт независимый отпечаток.

```powershell
.\release\Invoke-BrpRelease.ps1 -Channel stable -Sequence $stableSequence -IfChanged
.\release\Invoke-BrpRelease.ps1 -Channel experimental -Sequence $experimentalSequence -BaseStableRevision $acceptedStable -IfChanged
.\release\Publish-BrpRelease.ps1 -Candidate $candidate -Verifier $verifier -PublisherSha256 $pin
```

Последняя команда проверяет локального кандидата без сети. Явное
`-Publish` требует целевого `-Repository`. Для Stable укажите также
`-Gitea` и `-StableApproval`. Подтверждение содержит `accepted: true`,
`revision`, `candidateSha256` и `innoLicenseConfirmed: true` для
конкретного кандидата. Компилятор локального прогона выводит
`Non-commercial use only`. Перед рабочим распространением организация
подтверждает подходящую лицензию Inno Setup и право на распространение
включённых библиотек. [Условия лицензирования Inno Setup](https://jrsoftware.org/inno-setup/purchase/terms).

Токен Gitea
читается из `GITEA_TOKEN`; GitHub использует авторизацию `gh`.
Перед активацией скрипт загружает файлы черновика обратно и сравнивает
их SHA-256 с протоколом. Experimental публикует только пакет обновления.
Установщик Stable публикуется в Gitea после подтверждения. Повторный
вызов с тем же кандидатом добавляет недостающие файлы в существующий
черновик, сохраняя уже загруженные файлы.

[GitHub CLI](https://cli.github.com/manual/gh_release_create) ·
[Gitea Releases](https://docs.gitea.com/api/operations/repo-edit-release/)

## Проверка в Docker

Для Linux-сборки в Docker Desktop включите Linux containers. Из корня
репозитория в PowerShell выполните:

```powershell
docker build -t brp-qt-ci:6.8.3 release/docker
docker run --rm --mount "type=bind,source=$($PWD.Path),target=/src,readonly" brp-qt-ci:6.8.3 sh -ec 'cmake -S /src -B /tmp/brp -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON && cmake --build /tmp/brp --parallel 3 && ctest --test-dir /tmp/brp --output-on-failure --parallel 2'
```

Этот прогон предназначен для переносимой части C++/Qt. Windows Setup,
нативный обновлятор, зависимости RTL2 и физический стенд проверяются отдельно.

Документация инструментов: [развёртывание Qt](https://doc.qt.io/qt-6.8/windows-deployment.html),
[Inno Setup для текущего пользователя](https://jrsoftware.org/inno-setup/documentation/topic_setup_privilegesrequired.htm),
[ключи тихой установки](https://jrsoftware.org/inno-setup/documentation/topic_setupcmdline.htm).
