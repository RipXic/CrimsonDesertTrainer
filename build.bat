@echo off
rem Crimson Desert Trainer - build. Output: bin\native.dll (the trainer) and bin\xinput1_4.dll (the loader).
rem Needs Visual Studio 2022 or newer with "Desktop development with C++". Run from any prompt.
setlocal
set ROOT=%~dp0
set TP=%ROOT%third_party
set IMGUI=%TP%\imgui-1.91.9b
set MH=%TP%\minhook-master
set OUT=%ROOT%bin
set OBJ=%ROOT%obj
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"

if not defined VCINSTALLDIR (
  for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%I
)
if not defined VCINSTALLDIR (
  if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
  call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || (echo vcvars64 failed & exit /b 1)
)

set INC=/I"%ROOT%src" /I"%TP%" /I"%IMGUI%" /I"%IMGUI%\backends" /I"%MH%\include"
set FLAGS=/nologo /O2 /MT /EHsc /std:c++17 /utf-8 /W3 /DNDEBUG /DNOMINMAX /wd4996 /wd4244 /wd4267 /DWB_PUBLIC=1

echo === third-party (Dear ImGui, MinHook)
cl %FLAGS% %INC% /c /Fo"%OBJ%\\" "%IMGUI%\imgui.cpp" "%IMGUI%\imgui_draw.cpp" "%IMGUI%\imgui_tables.cpp" "%IMGUI%\imgui_widgets.cpp" "%IMGUI%\backends\imgui_impl_win32.cpp" "%IMGUI%\backends\imgui_impl_dx12.cpp" "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde64.c" || exit /b 1

echo === trainer
cl %FLAGS% %INC% /c /Fo"%OBJ%\\" "%ROOT%src\*.cpp" || exit /b 1

echo === engine layer (ported from Trinity, MIT - src\trinity)
cl %FLAGS% %INC% /wd4005 /wd4100 /wd4189 /c /Fo"%OBJ%\\" "%ROOT%src\trinity\core\*.cpp" "%ROOT%src\trinity\mem\*.cpp" "%ROOT%src\trinity\hooks\*.cpp" "%ROOT%src\trinity\game\*.cpp" "%ROOT%src\trinity\gui\*.cpp" || exit /b 1

echo === link native.dll
rc /nologo /fo "%OBJ%\trainer.res" "%ROOT%res\trainer.rc" || exit /b 1
link /nologo /DLL /OUT:"%OUT%\native.dll" "%OBJ%\*.obj" "%OBJ%\trainer.res" user32.lib gdi32.lib psapi.lib ws2_32.lib d3d12.lib dxgi.lib dwmapi.lib imm32.lib version.lib d3dcompiler.lib xinput9_1_0.lib hid.lib setupapi.lib ole32.lib windowscodecs.lib advapi32.lib shell32.lib || exit /b 1

echo === loader xinput1_4.dll
if not exist "%OBJ%\proxy" mkdir "%OBJ%\proxy"
rc /nologo /fo "%OBJ%\proxy\proxy.res" "%ROOT%proxy\proxy.rc" || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /DWB_PUBLIC=1 /c /Fo"%OBJ%\proxy\xinput_proxy.obj" "%ROOT%proxy\xinput_proxy.cpp" || exit /b 1
link /nologo /DLL /DEF:"%ROOT%proxy\xinput1_4.def" /OUT:"%OUT%\xinput1_4.dll" "%OBJ%\proxy\xinput_proxy.obj" "%OBJ%\proxy\proxy.res" kernel32.lib || exit /b 1

echo BUILD OK - bin\native.dll and bin\xinput1_4.dll
endlocal
exit /b 0
