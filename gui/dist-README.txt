# Zapret GUI 2.0 (build 2.0.0) — краткая инструкция

## Установка

Архив уже полный: ZapretGUI.exe лежит рядом с service.bat, bin\ (winws2.exe,
WinDivert), lua\, lists\, utils\, .service\ и стратегиями general*.bat.
Достаточно распаковать его в любую папку (лучше без кириллицы и пробелов
в пути, например C:\zapret) и запустить ZapretGUI.exe — программа сама
запросит права администратора.

    C:\zapret\
    +-- ZapretGUI.exe
    +-- service.bat
    +-- general.bat, general (ALT).bat, ...
    +-- bin\        (winws2.exe, WinDivert64.sys, *.bin, win7\)
    +-- lua\        (скрипты zapret2)
    +-- lists\
    +-- utils\
    +-- .service\

Если ZapretGUI.exe запущен отдельно от этих файлов, появится окно
«Файлы zapret не найдены»: нажмите «Указать папку zapret…» и выберите
папку, где лежит bin\winws2.exe. Выбор запоминается в
%APPDATA%\ZapretGUI\settings.ini.

## YouTube WS

Новый режим из оригинального проекта 2.0.0 (service.bat → YouTube WS).
В GUI он выбирается в строке «YouTube WS»: disabled / ws-fake /
ws-disorder / ws-disorder2. Настройка хранится в
utils\youtube_ws.enabled, поэтому GUI и service.bat взаимозаменяемы.
После смены режима перезапустите обход или переустановите службу.

## Windows 7 x64

Для Windows 7 в папке bin\win7\ лежит драйвер WinDivert 2.2.0-C
(cross-signed). GUI и service.bat при запуске на Windows 7
автоматически подменяют им bin\WinDivert.dll и bin\WinDivert64.sys,
поэтому отдельно ничего копировать не нужно.

## Игровой фильтр

Режим выбирается списком, кнопка с шестерёнкой рядом открывает настройку
диапазонов портов TCP и UDP (по умолчанию 1024-65535). Формат:
порты и диапазоны через запятую без пробелов, например 1024-1934,1936-65535.

## Подробности

См. README-GUI.md в исходниках (папка gui\ репозитория).
