@echo off
setlocal
cd /d "%~dp0"
echo === NightreignFreeCam: compilando a DLL ===
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo ERRO: Visual Studio nao encontrado ^(vswhere.exe ausente^).
  goto :fim
)
set "VSDIR="
if not exist build mkdir build
"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > build\vsdir.txt 2>nul
set /p VSDIR=<build\vsdir.txt
if not defined VSDIR (
  echo ERRO: instale a carga "Desenvolvimento para desktop com C++" no Visual Studio Installer.
  goto :fim
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo ERRO: nao consegui preparar o compilador de 64 bits.
  goto :fim
)
if not exist build mkdir build
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /utf-8 /W3 /Fo"build\\" /Fe"NightreignFreeCam.dll" src\freecam.cpp /link /NOLOGO /IMPLIB:"build\NightreignFreeCam.lib" user32.lib > build\compilar.log 2>&1
set "CLERR=%errorlevel%"
type build\compilar.log
if not "%CLERR%"=="0" (
  echo.
  echo ERRO na compilacao. Copie as mensagens acima e mande para o Claude.
  goto :fim
)
echo.
echo OK: NightreignFreeCam.dll criada nesta pasta.
:fim
echo.
if /i not "%~1"=="nopause" pause
