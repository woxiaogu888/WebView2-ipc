# Ubuntu 上交叉编译 32 位 WebView2Bridge.dll
# 用法：
#   make sdk      # 下载并修复 WebView2 SDK（首次）
#   make          # 编译
#   make clean

CXX := i686-w64-mingw32-g++
SDK := webview2-sdk/build/native
INCLUDE := $(SDK)/include
CXXFLAGS := -std=c++17 -O2 -Wall -Wno-unknown-pragmas \
            -I$(INCLUDE) \
            -DWEBVIEW2BRIDGE_EXPORTS -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX
LDFLAGS := -shared -static-libgcc -static-libstdc++
LIBS := -lole32 -luser32 -lshell32 -ladvapi32

TARGET := WebView2Bridge.dll
SRC := WebView2Bridge_mingw.cpp
DEF := ../WebView2Bridge.def

.PHONY: all sdk clean check-tools

all: check-tools $(TARGET)
	@echo ""
	@echo "编译完成：$(TARGET)"
	@echo "请同时复制 WebView2Loader.dll："
	@echo "  cp $(SDK)/x86/WebView2Loader.dll ."
	@cp $(SDK)/x86/WebView2Loader.dll . 2>/dev/null || true

check-tools:
	@which $(CXX) >/dev/null || (echo "缺少交叉编译器，请先：sudo apt install -y mingw-w64" && exit 1)
	@test -f $(INCLUDE)/WebView2.h || (echo "缺少 SDK，请先：make sdk" && exit 1)

sdk:
	@echo "下载 WebView2 SDK..."
	curl -L https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2151.40 -o webview2-sdk.zip
	rm -rf webview2-sdk
	unzip -q webview2-sdk.zip -d webview2-sdk
	@echo "修复大小写敏感问题（Linux 专有）..."
	sed -i 's/EventToken.h/eventtoken.h/g' $(INCLUDE)/WebView2.h
	@echo "SDK 就绪：$(INCLUDE)"

$(TARGET): $(SRC) $(DEF) ../WebView2Bridge.h
	$(CXX) $(CXXFLAGS) $(SRC) $(DEF) $(LDFLAGS) $(LIBS) -o $(TARGET)

clean:
	rm -f $(TARGET) WebView2Loader.dll
