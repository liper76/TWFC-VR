@echo off
rem Builds the mod setups in ..\dist\ (run ..\build.bat first for xinput1_3.dll):
rem   1) TWFC-VR-Setup.exe             (Standard / Retail VR + Multiplayer)
rem   2) TWFC-VR-Setup-Steam.exe       (Steam DRM VR + Multiplayer)
rem   3) TWFC-VR-Multiplayer-Setup.exe (Flatscreen Multiplayer Companion for non-VR PC players)
rem Needs only the .NET Framework 4 compiler that ships with Windows.
setlocal
set HERE=%~dp0
set GAME=%HERE%..\..\
set CSC=%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe
set STAGE=%HERE%..\build\setup
if not exist "%STAGE%" mkdir "%STAGE%"
if not exist "%HERE%..\dist" mkdir "%HERE%..\dist"

rem the controller layout pictures (also kept in _vrmod\docs for the README)
"%CSC%" /nologo /codepage:65001 /target:exe /r:System.Drawing.dll /out:"%STAGE%\ControlsImage.exe" "%HERE%ControlsImage.cs" || exit /b 1
"%STAGE%\ControlsImage.exe" "%HERE%..\docs" "%HERE%..\docs\controllers_photo.png" || exit /b 1

copy /y "%HERE%..\build\xinput1_3.dll" "%STAGE%\xinput1_3.dll" >nul || exit /b 1
copy /y "%HERE%files\Steam_api.dll" "%STAGE%\Steam_api.dll" >nul || exit /b 1
copy /y "%HERE%..\build\twfcvr_steam_bridge.exe" "%STAGE%\twfcvr_steam_bridge.exe" >nul || exit /b 1
copy /y "%HERE%..\..\_vrmod_tools\openxr\Win32\bin\openxr_loader.dll" "%STAGE%\openxr_loader.dll" >nul || exit /b 1
copy /y "%GAME%BinariesVR\D3D9.dll" "%STAGE%\D3D9.dll" >nul || exit /b 1
copy /y "%GAME%BinariesVR\dgVoodoo.conf" "%STAGE%\dgVoodoo.conf" >nul || exit /b 1
copy /y "%HERE%files\dgVoodoo_mp.conf" "%STAGE%\dgVoodoo_mp.conf" >nul || exit /b 1
copy /y "%HERE%files\twfcvr_mp.ini" "%STAGE%\twfcvr_mp.ini" >nul || exit /b 1
copy /y "%GAME%Launch VR.bat" "%STAGE%\launch_en.bat" >nul || exit /b 1
copy /y "%GAME%Launch VR.bat" "%STAGE%\launch_ru.bat" >nul || exit /b 1
copy /y "%HERE%files\Launch Multiplayer.bat" "%STAGE%\launch_mp.bat" >nul || exit /b 1
copy /y "%GAME%VR mod - instructions.txt" "%STAGE%\readme_en.txt" >nul || exit /b 1
copy /y /b "%GAME%VR-*.txt" "%STAGE%\readme_ru.txt" >nul || exit /b 1
copy /y "%HERE%files\readme_mp_en.txt" "%STAGE%\readme_mp_en.txt" >nul || exit /b 1
copy /y "%HERE%files\readme_mp_ru.txt" "%STAGE%\readme_mp_ru.txt" >nul || exit /b 1

set R=
for %%f in (xinput1_3.dll twfcvr_steam_bridge.exe Steam_api.dll openxr_loader.dll D3D9.dll dgVoodoo.conf launch_en.bat launch_ru.bat readme_en.txt readme_ru.txt) do call set R=%%R%% /resource:"%STAGE%\%%f",%%f
set R=%R% /resource:"%HERE%..\docs\controls_en.png",controls_en.png /resource:"%HERE%..\docs\controls_ru.png",controls_ru.png /resource:"%HERE%..\docs\wfc_cybertron.jpg",wfc_cybertron.jpg
"%CSC%" /nologo /codepage:65001 /target:winexe /optimize+ /r:System.Windows.Forms.dll /r:System.Drawing.dll %R% /out:"%HERE%..\dist\TWFC-VR-Setup.exe" "%HERE%Installer.cs" || exit /b 1
rem the same setup for the Steam version (always writes BinariesVR\steam_appid.txt, no version warning)
"%CSC%" /nologo /codepage:65001 /target:winexe /optimize+ /define:STEAM /r:System.Windows.Forms.dll /r:System.Drawing.dll %R% /out:"%HERE%..\dist\TWFC-VR-Setup-Steam.exe" "%HERE%Installer.cs" || exit /b 1
rem Multiplayer Companion (Flatscreen Non-VR PC) Installer
set R_MP=
for %%f in (xinput1_3.dll twfcvr_steam_bridge.exe Steam_api.dll openxr_loader.dll D3D9.dll dgVoodoo_mp.conf twfcvr_mp.ini launch_mp.bat readme_mp_en.txt readme_mp_ru.txt) do call set R_MP=%%R_MP%% /resource:"%STAGE%\%%f",%%f
"%CSC%" /nologo /codepage:65001 /target:winexe /optimize+ /define:MP_ONLY /r:System.Windows.Forms.dll /r:System.Drawing.dll %R_MP% /out:"%HERE%..\dist\TWFC-VR-Multiplayer-Setup.exe" "%HERE%Installer.cs" || exit /b 1
echo SETUP OK: _vrmod\dist\TWFC-VR-Setup.exe, _vrmod\dist\TWFC-VR-Setup-Steam.exe, _vrmod\dist\TWFC-VR-Multiplayer-Setup.exe
