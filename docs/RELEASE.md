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

Документация инструментов: [развёртывание Qt](https://doc.qt.io/qt-6.8/windows-deployment.html),
[Inno Setup для текущего пользователя](https://jrsoftware.org/inno-setup/documentation/topic_setup_privilegesrequired.htm),
[ключи тихой установки](https://jrsoftware.org/inno-setup/documentation/topic_setupcmdline.htm).
