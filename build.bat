@echo off
chcp 65001 >nul
cd /d "%~dp0"
setlocal EnableDelayedExpansion

echo ============================================================
echo  WebView2Bridge 一键编译脚本  (Win32 / 32位)
echo ============================================================
echo.

REM ---------- 1. 查找 Visual Studio C++ 工具集 ----------
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto NO_VS

set "VSPATH="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH goto NO_VS

set "VCVARS=%VSPATH%\VC\Auxiliary\Build\vcvars32.bat"
if not exist "%VCVARS%" goto NO_VS

echo [1/4] 初始化 MSVC x86 环境...
call "%VCVARS%" >nul 2>&1

REM ---------- 2. 下载 WebView2 SDK (NuGet) ----------
if not exist "WebView2SDK\build\native\include\WebView2.h" (
    echo [2/4] 下载 WebView2 SDK...
    if not exist "WebView2SDK" mkdir "WebView2SDK"
    powershell -NoProfile -Command "Invoke-WebRequest -UseBasicParsing -Uri 'https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2' -OutFile 'WebView2SDK\pkg.zip'" 2>nul
    if not exist "WebView2SDK\pkg.zip" (
        echo [错误] WebView2 SDK 下载失败，请检查网络
        pause
        exit /b 1
    )
    powershell -NoProfile -Command "Expand-Archive -Path 'WebView2SDK\pkg.zip' -DestinationPath 'WebView2SDK' -Force" >nul 2>&1
)

set "SDKINC=WebView2SDK\build\native\include"
set "SDKLIB=WebView2SDK\build\native\x86\WebView2Loader.lib"
if not exist "%SDKINC%\WebView2.h" (
    echo [错误] 未找到 WebView2.h: %SDKINC%
    pause
    exit /b 1
)
if not exist "%SDKLIB%" (
    echo [错误] 未找到 WebView2Loader.lib: %SDKLIB%
    pause
    exit /b 1
)

REM ---------- 3. 编译 ----------
echo [3/4] 编译 WebView2Bridge.dll ...
cl /nologo /EHsc /LD /MT /std:c++17 /O2 /W3 ^
   /I"%SDKINC%" ^
   /DWEBVIEW2BRIDGE_EXPORTS /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
   WebView2Bridge.cpp WebView2Bridge.def ^
   /link /OUT:WebView2Bridge.dll ^
   "%SDKLIB%" ole32.lib user32.lib shell32.lib advapi32.lib

if errorlevel 1 (
    echo.
    echo [失败] 编译出错，请把上面的错误信息发给我
    pause
    exit /b 1
)

REM ---------- 4. 拷贝运行时依赖 ----------
echo [4/4] 准备运行时文件...
copy /Y "WebView2SDK\build\native\x86\WebView2Loader.dll" . >nul 2>&1

echo.
echo ============================================================
echo  编译成功！
echo  产物：%~dp0WebView2Bridge.dll
echo  依赖：WebView2Loader.dll (已复制到同目录)
echo.
echo  目标机器还需安装 WebView2 Runtime:
echo    Win11 自带；Win10 装 Evergreen Bootstrapper (约2MB)
echo ============================================================
echo.
pause
exit /b 0

:NO_VS
echo.
echo [缺少编译环境] 未检测到带 C++ 工具集的 Visual Studio
echo.
echo 请先安装 Visual Studio 2022 Build Tools：
echo   1. 下载: https://visualstudio.microsoft.com/downloads/#build-tools-for-visual-studio-2022
echo   2. 安装时勾选 "使用 C++ 的桌面开发" (Desktop development with C++)
echo   3. 安装完成后重新运行本脚本
echo.
pause
exit /b 1
