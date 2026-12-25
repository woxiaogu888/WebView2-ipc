@echo off
rem ==== x64 build shim: redirect the existing x86 cl invocation to the x64 toolchain ====
rem No source / header / def / workflow changes; removed after the x64 artifact is produced.
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
  echo [x64 shim] Visual Studio not found
  exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
set "ARGS=%*"
set "ARGS=%ARGS:WebView2Bridge.def=%"
set "ARGS=%ARGS:x86\WebView2Loader.dll.lib=x64\WebView2Loader.dll.lib%"
echo [x64 shim] VCToolsInstallDir=%VCToolsInstallDir%
echo [x64 shim] cl %ARGS%
"%VCToolsInstallDir%bin\Hostx64\x64\cl.exe" %ARGS%
set "RC=%errorlevel%"
if "%RC%"=="0" copy /Y "WebView2SDK\build\native\x64\WebView2Loader.dll" . >nul
exit /b %RC%
