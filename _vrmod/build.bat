@echo off
rem Builds xinput1_3.dll (x86) and deploys it to ..\BinariesVR
setlocal
set ROOT=%~dp0
set TOOLS=%ROOT%..\_vrmod_tools
set MH=%TOOLS%\minhook\minhook-1.3.4
set XR=%TOOLS%\openxr
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  /I"%MH%\include" /I"%XR%\include" ^
  "%ROOT%src\main.cpp" "%ROOT%src\xinput_proxy.cpp" "%ROOT%src\game.cpp" "%ROOT%src\engine.cpp" "%ROOT%src\net.cpp" "%ROOT%src\bossmode.cpp" "%ROOT%src\vr.cpp" "%ROOT%src\menuroom.cpp" "%ROOT%src\sound.cpp" "%ROOT%src\debug.cpp" "%ROOT%src\focus.cpp" "%ROOT%src\camera.cpp" "%ROOT%src\registry.cpp" "%ROOT%src\d3d9modes.cpp" "%ROOT%src\d3dtrace.cpp" "%ROOT%src\ik.cpp" "%ROOT%src\weapons.cpp" "%ROOT%src\inputblock.cpp" "%ROOT%src\pull.cpp" "%ROOT%src\hints.cpp" "%ROOT%src\grenades.cpp" "%ROOT%src\melee.cpp" "%ROOT%src\gfx.cpp" "%ROOT%src\netui.cpp" "%ROOT%src\serverbrowser.cpp" "%ROOT%src\sdk.cpp" "%ROOT%src\sdk_render.cpp" ^
  "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde32.c" ^
  /Fe:xinput1_3.dll /link /MAP /DEF:"%ROOT%src\exports.def" "%XR%\Win32\lib\openxr_loader.lib" d3d11.lib dxgi.lib user32.lib gdi32.lib ole32.lib windowscodecs.lib dxguid.lib ws2_32.lib winmm.lib
set ERR=%ERRORLEVEL%
if "%ERR%"=="0" cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  "%ROOT%src\steam_bridge.cpp" /Fe:twfcvr_steam_bridge.exe /link user32.lib ws2_32.lib advapi32.lib
if not "%ERRORLEVEL%"=="0" set ERR=%ERRORLEVEL%
popd
if not "%ERR%"=="0" exit /b %ERR%
copy /y "%ROOT%build\xinput1_3.dll" "%ROOT%..\BinariesVR\" >nul || (echo DEPLOY FAILED - game running? & exit /b 1)
copy /y "%XR%\Win32\bin\openxr_loader.dll" "%ROOT%..\BinariesVR\" >nul
if not exist "%ROOT%..\BinariesVR\steam_bridge" mkdir "%ROOT%..\BinariesVR\steam_bridge"
copy /y "%ROOT%build\twfcvr_steam_bridge.exe" "%ROOT%..\BinariesVR\steam_bridge\" >nul || (echo BRIDGE DEPLOY FAILED & exit /b 1)
copy /y "%ROOT%installer\files\Steam_api.dll" "%ROOT%..\BinariesVR\steam_bridge\" >nul || (echo STEAM_API DEPLOY FAILED & exit /b 1)
if not exist "%ROOT%..\BinariesVR\steam_bridge\steam_appid.txt" (echo 480>"%ROOT%..\BinariesVR\steam_bridge\steam_appid.txt")
echo BUILD OK



