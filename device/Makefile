# rv-cap 有两个采集后端，setup.sh 按设备当前的桌面挑一个编（依赖也由它检查、补齐）：
#   rv-cap-x11：X11 会话（Kylin、UOS、deepin 20 等），头文件来自 libx11-dev libxext-dev libxfixes-dev
#   rv-cap-wlr：treeland（deepin 25 + Mali GPU，比如 L540），头文件来自 libwayland-dev libdrm-dev，还要 wayland-scanner
# 公共：gcc、make、libx264 运行库（装了 ffmpeg 一般就有）。
# 可选：libva（VA-API 硬件 H.264 编码，AMD/Intel 显卡），有就编进去，rv-cap 运行时优先用，开不了退回 x264。
#
# 缺头文件时 setup.sh 会不用 sudo 把开发包 apt-get download 下来解到 deps/root（见 fetch-dev.sh），这里自动用上。
# 链接一律按 soname（-l:libX11.so.6 这种），只要有运行库就行，不需要开发包里的 .so 链接。

CC      ?= gcc
CFLAGS  ?= -O3 -Wall -Wno-unused-result
TRIPLET := $(shell $(CC) -dumpmachine 2>/dev/null)
DEPS    := deps/root/usr

# x264：头文件里的 X264_BUILD 必须和运行库 libx264.so.N 的 N 一致（API 符号名带着版本号）
X264_INC := $(if $(wildcard /usr/include/x264.h),/usr/include,$(DEPS)/include)
X264_HDR := $(X264_INC)/x264.h
# 下面几个用 = 延迟求值：头文件可能要等 deps 规则下载完才有
X264_BUILD = $(shell awk '$$2 == "X264_BUILD" { print $$3; exit }' $(X264_HDR) 2>/dev/null)
X264_SO = $(firstword $(wildcard /usr/lib/$(TRIPLET)/libx264.so.$(X264_BUILD) /usr/lib64/libx264.so.$(X264_BUILD) /usr/lib/libx264.so.$(X264_BUILD)))
X264_CHECK = @test -n "$(X264_SO)" || { echo "找不到 libx264.so.$(X264_BUILD)（和 x264.h 的版本对应）。现有：$(notdir $(wildcard /usr/lib/*/libx264.so.* /usr/lib*/libx264.so.*))；装上 libx264-dev 再试"; exit 1; }

# 系统里的头文件优先，deps 里的补缺
CPPFLAGS += -I. $(if $(wildcard $(DEPS)/include),-idirafter $(DEPS)/include -idirafter $(DEPS)/include/$(TRIPLET))
COMMON   := rv-enc.c rv-enc.h

# VA-API 硬件编码（可选）：有 va/va_drm.h 和 libva.so.2、libva-drm.so.2 就编进去，运行时开不了再退回 x264。
# 头文件同样可以由 setup.sh 用 fetch-dev.sh 取到 deps 里。
LIBDIRS   := /usr/lib/$(TRIPLET) /lib/$(TRIPLET) /usr/lib64 /usr/lib
VA_HDR     = $(firstword $(wildcard /usr/include/va/va_drm.h $(DEPS)/include/va/va_drm.h))
VA_LIBS   := $(and $(wildcard $(LIBDIRS:%=%/libva.so.2)),$(wildcard $(LIBDIRS:%=%/libva-drm.so.2)))
VA_ON      = $(and $(VA_HDR),$(VA_LIBS))
VA_SRC     = $(if $(VA_ON),venc-va.c)
VA_FLAGS   = $(if $(VA_ON),-DHAVE_VAAPI)
VA_LDLIBS  = $(if $(VA_ON),-l:libva.so.2 -l:libva-drm.so.2)
COMMON    += venc-va.c venc-va.h

all:
	@echo "用法：make rv-cap-x11 或 make rv-cap-wlr（setup.sh 会按当前桌面自动选）"

rv-cap-x11: cap-x11.c $(COMMON) $(X264_HDR)
	$(X264_CHECK)
	$(CC) $(CFLAGS) -fopenmp -pthread $(CPPFLAGS) $(VA_FLAGS) -o $@ cap-x11.c rv-enc.c $(VA_SRC) \
		-l:libX11.so.6 -l:libXext.so.6 -l:libXfixes.so.3 -l:$(notdir $(X264_SO)) $(VA_LDLIBS) -lm

PROTOS  := wlr-screencopy-unstable-v1 linux-dmabuf-unstable-v1
PROTO_H := $(PROTOS:%=%-client-protocol.h)
PROTO_C := $(PROTOS:%=%-protocol.c)
SCANNER := $(firstword $(wildcard /usr/bin/wayland-scanner $(DEPS)/bin/wayland-scanner) wayland-scanner)
# libmali（gpu-conv.c 运行时 dlopen）要从主程序解析这三个符号，见 gpu-conv.c
MALI_SYMS := wl_proxy_ref wl_proxy_unref wl_proxy_get_refcount

rv-cap-wlr: cap-wlr.c gpu-conv.c gpu-conv.h $(COMMON) $(PROTO_C) $(PROTO_H) $(X264_HDR)
	$(X264_CHECK)
	$(CC) $(CFLAGS) -fopenmp -pthread $(CPPFLAGS) $(VA_FLAGS) -I/usr/include/libdrm -idirafter $(DEPS)/include/libdrm \
		-o $@ cap-wlr.c rv-enc.c gpu-conv.c $(VA_SRC) $(PROTO_C) \
		$(MALI_SYMS:%=-Wl,--export-dynamic-symbol=%) \
		-l:libwayland-client.so.0 -l:libdrm.so.2 -l:$(notdir $(X264_SO)) $(VA_LDLIBS) -lm -ldl

%-client-protocol.h: protocols/%.xml
	$(SCANNER) client-header $< $@

%-protocol.c: protocols/%.xml
	$(SCANNER) private-code $< $@

$(DEPS)/include/x264.h:
	sh fetch-dev.sh libx264-dev

clean:
	rm -f rv-cap-x11 rv-cap-wlr va-bench $(PROTO_H) $(PROTO_C)

# 单独测 VA-API 编码器：./va-bench 宽 高 帧数 qp 输出.h264 [IDR间隔]
va-bench: venc-va.c venc-va.h
	$(CC) -O2 -Wall -Wextra $(CPPFLAGS) -DVENC_BENCH -o $@ venc-va.c -l:libva.so.2 -l:libva-drm.so.2

.PHONY: all clean
