@echo off
rem Windows build of the recompiled game (secondary to the Android port).
rem usage: windows\play.bat "<game folder>" [chs "<unpacked chs folder>"]
rem Needs tools\prepare.sh to have generated the project(s); builds them on first run.
rem Creates WinRecomp\local\farthest\root(_chs) with junctions to the game's HD, CD and res
rem folders (the game folder itself is never written); saves go to root(_chs)\WinRecompUser.
setlocal
set GAME=%~1
if "%GAME%"=="" (echo usage: windows\play.bat "game folder" [chs "chs folder"] & exit /b 1)
cd /d "%~dp0..\WinRecomp\local\farthest"
set ROOT=root& set PROJECT=project& set EXE=Farthest2015.exe& set EXTRA=
if /i "%~2"=="chs" (set ROOT=root_chs& set PROJECT=project_chs& set EXE=Farthest2015_chs.exe& set EXTRA=--text-cp 936 --file-overlay chs --file-overlay chs/cd --crc-bypass 0x4a7be0 --png-overlay 0x4afac0:chs/pics)
if not exist %ROOT% mkdir %ROOT%
for %%d in (HD CD res) do if not exist %ROOT%\%%d mklink /J %ROOT%\%%d "%GAME%\%%d" >nul
if /i "%~2"=="chs" if not exist %ROOT%\chs mklink /J %ROOT%\chs "%~3" >nul
if not exist %PROJECT%\build\recompiled_program.exe (cmake -S %PROJECT% -B %PROJECT%\build -G Ninja -DCMAKE_BUILD_TYPE=Release -DWINRECOMP_SOURCE="%CD%\..\.." -DCMAKE_EXE_LINKER_FLAGS="-static -static-libgcc -static-libstdc++" && cmake --build %PROJECT%\build) || exit /b 1
%PROJECT%\build\recompiled_program.exe %EXE% --root %ROOT% --allow-write --ansi-cp 932 --soft-ddraw --dialog-skip 170 %EXTRA% --budget 9000000000000000000 --report %ROOT%\report.json
