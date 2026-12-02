cmake_minimum_required(VERSION 3.16)
project(WebView2Bridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ============================================================
# 依赖：Microsoft.Web.WebView2 SDK（NuGet 或手动下载）
#   NuGet 包名：Microsoft.Web.WebView2
#   头文件位置：packages/Microsoft.Web.WebView2.*/build/native/include
#   x86 库位置：packages/Microsoft.Web.WebView2.*/build/native/x86/Win32/WebView2Loader.lib
# ============================================================
set(WEBVIEW2_SDK_ROOT "" CACHE PATH "WebView2 SDK build/native 目录")

if(WEBVIEW2_SDK_ROOT)
    include_directories("${WEBVIEW2_SDK_ROOT}/include")
    link_directories("${WEBVIEW2_SDK_ROOT}/${CMAKE_VS_PLATFORM_NAME}/${CMAKE_CFG_INTDIR}")
endif()

add_library(WebView2Bridge SHARED
    WebView2Bridge.cpp
    WebView2Bridge.h
    WebView2Bridge.def
)

target_compile_definitions(WebView2Bridge PRIVATE
    WEBVIEW2BRIDGE_EXPORTS
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(WebView2Bridge PRIVATE
    ole32
    user32
    shell32
    advapi32
    WebView2Loader
)

# 静态 CRT，避免易语言进程缺少运行库
if(MSVC)
    foreach(flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE)
        if(${flag_var} MATCHES "/MD")
            string(REGEX REPLACE "/MD" "/MT" ${flag_var} "${${flag_var}}")
        endif()
    endforeach()
endif()
