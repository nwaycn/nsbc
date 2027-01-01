# NSBC core daemon build (REQ-ENV/LANG: Linux x86_64, GCC 4.8 compatible)
# =====================================================================
# Copyright 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司
# Contact: 1354608370@qq.com
# Licensed under the Apache License, Version 2.0. See LICENSE in project root.
# =====================================================================
# FreeSWITCH-style dual control:
#   build-time  ./configure [--with-modules=a,b,c] [--without-modules=x,y,z]
#           reads conf/modules.conf -> splits into STATIC/DYNAMIC groups
#           generates .config/config.mk + src/core/builtin_modules.gen.inc + build/mod/mod.load
#   runtime  nsbc.yaml modules.enable / modules.disable section
# =====================================================================
#
#   ./configure                    # read default modules.conf + make
#   make                           # build nsbcd + selected .so
#   make check                     # build and run unit tests
#   make install                   # install nsbcd + .so + conf
#   make clean                     # clean build/ (including .so)
#
# Optional flags (passed via ./configure or env vars):
#   NSBC_WITH_OPENSSL=1   SIP TLS + DTLS-SRTP (-lssl -lcrypto)
#   NSBC_WITH_SRTP=1      libsrtp2 media encryption (-lsrtp2)
#   NSBC_WITH_SQLITE=1    SQLite WAL (-lsqlite3)
#   NSBC_WITH_BCG729=1    G.729 Annex B (bcg729 vendored source)
#   NSBC_WITH_DLOPEN=1    dynamic module loading (default on, off skips building mod_*.so)
#   NSBC_WITH_CURL=1      cURL —— real ASR/TTS for ai_dialog (Whisper + ElevenLabs), pkg-config lookup
#                         when libcurl not installed, set 0 for mock mode injecting silent frames

CC      ?= gcc
BUILD   ?= build
CONFIG_DIR ?= .
NPROC   ?= $(shell nproc 2>/dev/null || echo 2)

# enabled by default (./configure also overrides)
NSBC_WITH_OPENSSL ?= 1
NSBC_WITH_SRTP    ?= 1
NSBC_WITH_BCG729  ?= 1
NSBC_WITH_DLOPEN  ?= 1
NSBC_WITH_CURL    ?= 0   # off by default: production ASR/TTS needs libcurl (remote machine needs pkg-config libcurl)
NSBC_WITH_SQLITE  ?= 0   # architectural hard constraint: C core nsbcd does not access DB; SQLite is on Rust Web side
                         # when set to 0, sqlite3 code in dbal/cdr_wal is skipped by #ifdef NSBC_WITH_SQLITE
                         # when set to 1, system must have libsqlite3-dev and LDLIBS must include -lsqlite3

# =====================================================================
# configure artifacts take precedence (-include allows missing file -> fallback to defaults below)
# =====================================================================
# config.mk lives in .config/ (project root); make clean only deletes build/ not .config/.
# stale gen.inc defense: if builtin_modules.gen.inc exists but config.mk is missing
# (configure artifacts out of sync), auto-delete gen.inc so builtin.c falls back to handwritten.
# Otherwise __has_include picks up the stale gen.inc, causing STATIC modules (like oam) not to register.
CONFIG_MK := $(CONFIG_DIR)/config.mk
ifeq ($(wildcard src/core/builtin_modules.gen.inc),)
    # gen.inc doesn't exist -> builtin.c uses handwritten fallback, OK
else ifeq ($(wildcard $(CONFIG_MK)),)
    $(warning [Makefile] src/core/builtin_modules.gen.inc exists but $(CONFIG_MK) missing — stale configure output, deleting gen.inc)
    $(shell rm -f src/core/builtin_modules.gen.inc)
endif

# =====================================================================
# Auto-configure: if config.mk missing and configure script exists, run it.
# Skip for clean / container packaging / webui / verification goals so
# macOS or container-driven packaging never requires host Linux headers.
# =====================================================================
HAVE_CONFIGURE := $(wildcard ./configure)
HAVE_CONFIG_MK := $(wildcard $(CONFIG_MK))
NO_AUTOCONF_GOALS := clean web-clean build-webui dev-webui dev-docker dev-docker-down dev-docker-logs \
                     verify-packaging sync-systemd stage pkg-deb pkg-rpm pkg-tar \
                     pkg-docker pkg-docker-hostfw deb rpm tarball checksums

ifeq ($(filter $(NO_AUTOCONF_GOALS),$(MAKECMDGOALS)),)
ifeq ($(HAVE_CONFIG_MK),)
ifeq ($(HAVE_CONFIGURE),./configure)
$(info [Makefile] $(CONFIG_MK) not found — auto-running bash ./configure ...)
_configure_rc := $(shell mkdir -p $(CONFIG_DIR) && bash ./configure >&2; echo $$?)
$(if $(filter 0,$(_configure_rc)),,$(error ./configure failed (exit $(_configure_rc)) — fix dependencies or run manually))
endif
endif
endif

-include $(CONFIG_MK)

# =====================================================================
# Architectural hard constraints (highest priority — use override keyword, config.mk cannot override)
# =====================================================================
override NSBC_WITH_SQLITE   := 0   # C core does not touch DB (Rust Web sidecar)
override NSBC_WITH_OPENSSL  := 1   # WebRTC / DTLS-SRTP hard dep, must be enabled
override NSBC_WITH_SRTP     := 1   # DTLS-SRTP media encryption, pairing OpenSSL must be enabled

# CPPFLAGS: filter out sqlite3 macros from config.mk, then force append:
#   - NSBC root header path (config.mk cannot override)
#   - -DNSBC_WITH_OPENSSL -DNSBC_WITH_SRTP —— baked directly in override layer,
#     do not depend on whether later ifeq ($(NSBC_WITH_OPENSSL),1) conditional block triggers
override CPPFLAGS := $(strip $(filter-out -DNSBC_WITH_SQLITE,$(CPPFLAGS)))
override CPPFLAGS += -I src/include -I3rd/include
# WebRTC NS（mod_ai_dialog 上行降噪）
override CPPFLAGS += -I3rd/webrtc
override CPPFLAGS += -I3rd/bcg729/include -I3rd/bcg729/src
override CPPFLAGS += -DHAVE_BCG729
override CPPFLAGS += -DNSBC_WITH_OPENSSL -DNSBC_WITH_SRTP
override CPPFLAGS += -DNSBC_NO_DB_MODULE   # architectural hard constraint: C core does not touch DB

# linker libs: override layer ensures base libs are complete, don't recompute to preserve existing libs in L160
override LDLIBS += -lm -lpcre2-8 -lpthread -lrt -latomic
# filter out sqlite3-related (architectural hard constraint), but leave other libs untouched
override LDLIBS := $(strip $(filter-out -lsqlite3 $(SQLITE_LDLIBS),$(LDLIBS)))
override LDLIBS += -lssl -lcrypto
override LDLIBS += $(shell pkg-config --libs libsrtp2 2>/dev/null || echo -lsrtp2)

# ---- diagnostic output (let user see if config.mk loaded, and final values of key vars) ----
$(info ============== NSBC Makefile Config Dump ==============)
$(info CONFIG_MK       = $(CONFIG_MK))
$(info HAS_CONFIG_MK   = $(if $(wildcard $(CONFIG_MK)),YES,NO))
$(info NSBC_WITH_SQLITE= $(NSBC_WITH_SQLITE))
$(info NSBC_WITH_OPENSSL= $(NSBC_WITH_OPENSSL))
$(info NSBC_WITH_SRTP  = $(NSBC_WITH_SRTP))
$(info CPPFLAGS        = $(CPPFLAGS))
$(info LDLIBS          = $(LDLIBS))
$(info LDFLAGS         = $(LDFLAGS))
$(info ========================================================)


# config.mk generated by ./configure, contains POST_BUILD_COPY etc.
# ?= fallback when configure not run: default copies $(BUILD)/mod -> ./mod
# Note: $(BUILD) is set early (L30) to 'build', but at this point in the Makefile
# POST_BUILD_COPY definition must use a value that expands correctly when $(TARGET)
# rule invokes it. Using $(BUILD) works because deferred expansion at recipe time.
POST_BUILD_COPY ?= rm -rf ./mod && if [ -d $(BUILD)/mod ]; then cp -a $(BUILD)/mod ./mod; fi

SRC_DIRS := $(shell find src -type d)

# ---- Makefile default SRCS (used when configure not run) ----
# configure directly sets STATIC_MOD_SRCS to override the ?= line below
# exclusion rules:
#   src/db/*           — architectural hard constraint: C core does not touch DB (exclude even if NSBC_WITH_SQLITE=0, safe)
#   src/media/rec/*     — media recording encoding (optional)
#   src/mod/*           — dynamic module candidates (STATIC module list specified manually in SRCS_MOD_STATIC)
#   src/media/codec/g*  — codec impl files (g711/g729): g711 hard-linked for recorder (added separately in SRCS_BASE),
#                         g729 goes to mod_codecs.so dynamic module; media_codec.c (registry + transcode engine)
#                         must be kept (core/moat_bridge/obs_control hard-depend on codec_registry_*/transcode_*)
#   src/media/playback_engine.c — ghost file (old location)，已删除（2026-12-22）
#   src/media/play/player.c — 旧播放器链已被 src/media/play/snd_file.c 完全替代，排除
#   src/media/mix/video_mixer.c — 依赖 libavcodec/libswscale（主程序不链接 FFmpeg），
#                                 合屏接入后由 av 模块链接，当前排除避免链接失败
SRCS_CORE ?= $(shell find src -name '*.c' ! -name 'nsbc_cli.c' \
              ! -path 'src/mod/*' ! -path 'src/media/rec/*' \
              ! -path 'src/db/*' ! -path 'src/media/codec/g*.c' \
              ! -path 'src/media/playback_engine.c' \
              ! -path 'src/media/mix/video_mixer.c' \
              ! -path 'src/media/play/player.c')
# default hand-picked STATIC modules (fallback when no configure)
# note: intentionally excludes src/mod/codecs/*——codecs go DYNAMIC, g711.c hard-linked separately into main binary
SRCS_MOD_STATIC ?= $(shell (find src/mod/endpoints src/mod/outbound_reg -name '*.c'; \
                           find src/mod/dialplans -name '*.c'; \
                           find src/mod/billing -name '*.c'; \
                           find src/mod/recording -name '*.c'; \
                           find src/mod/callcenter -name '*.c'; \
                           find src/media/rec -name '*.c') | sort | uniq)

# STATIC_MOD_SRCS comes from configure's config.mk; use SRCS_MOD_STATIC when no configure
STATIC_MOD_SRCS ?= $(SRCS_MOD_STATIC)

# ---- SRCS_BASE final assembly with defensive cleanup ----
# config.mk may hardcode source lists (bypassing ?= defaults), so filter-out must be applied after final synthesis:
#   1) src/db/dbal.c            —— C core does not touch DB (architectural constraint), sqlite3 full path with no callers
#   2) src/db/dbal_module.c     —— same as above (config.mk may include dbal as a module)
#   3) src/mod/codecs/*.c      —— codec impl files go DYNAMIC module chain, hard-link causes multiple definition
#   4) src/media/codec/g*.c    —— same as above (g711 hard-linked separately, g729 goes DYNAMIC)
#   5) src/media/playback*     —— ghost 文件（老版本残留，已删除），排掉防重复定义
# ⚠️ note: src/mod/playback/playback_engine.c MUST NOT be excluded —— 硬链进 nsbcd
# （main.c pb_bind_ctx_slots / oam_module.c pb_engine_start / app_registry.c pb_start 等都是 STATIC 调用）
# src/mod/playback/playback.c 是 DYNAMIC 入口（pb_engine_start 注册 Dialplan apps），排掉防重复
STATIC_MOD_SRCS := $(filter-out src/db/%.c src/mod/codecs/%.c src/media/codec/g%.c src/media/playback%,$(STATIC_MOD_SRCS))
SRCS_CORE := $(filter-out src/db/%.c src/media/codec/g%.c src/media/playback%,$(SRCS_CORE))

# recorder.c (main binary) hard-depends on g711_ulaw_decode / g711_alaw_decode,
# but configure puts codecs in DYNAMIC, g711.c only goes into mod_codecs.so —— main binary link loses symbols.
# Force g711.c to be compiled into nsbcd, decoupled from configure layering.
# Pick whichever actually exists (may be src/media/codec/g711.c or src/mod/codecs/g711.c,
# maybe both —— $(firstword $(wildcard ...)) picks the first).
G711_SRC := $(firstword $(wildcard src/media/codec/g711.c) $(wildcard src/mod/codecs/g711.c))

# playback_engine.c (pb_start / pb_stop_if_playing / pb_bind_ctx_slots / pb_engine_start)
# is hard-depended by STATIC modules: main.c (ctx slots), oam_module.c (engine start/stop),
# app_registry.c (pb_start/start_chain/stop_if_playing for dialplan apps).
# Must be compiled into nsbcd — same dual-use pattern as g711.c (also goes into mod_playback.so).
# Pick whichever actually exists: src/mod/playback/playback_engine.c (canonical).
# src/media/playback_engine.c (old ghost) was deleted 2026-12-22; wildcard kept for safety.
PLAYBACK_ENGINE_SRC := $(firstword $(wildcard src/mod/playback/playback_engine.c) $(wildcard src/media/playback_engine.c))

# src/mod/playback/playback.c is DYNAMIC module entry (pb_engine_start registers dialplan apps),
# must NOT be linked into STATIC nsbcd — exclude it explicitly below.
PLAYBACK_DYN_ENTRY := src/mod/playback/playback.c

SRCS_BASE := $(sort $(SRCS_CORE) \
                    $(STATIC_MOD_SRCS) \
                    $(if $(G711_SRC),$(G711_SRC)) \
                    $(if $(PLAYBACK_ENGINE_SRC),$(PLAYBACK_ENGINE_SRC)) \
                    3rd/cjson/cJSON.c)

# ---- final fallback: filter out from SRCS_BASE again ----
# even if filter-out above missed them (config.mk directly sets SRCS_BASE), also exclude db/ here
# cdr_wal.c INTENTIONALLY kept —— billing STATIC module depends on it
# src/media/playback* — ghost file exclusion (remote servers may have old version residue)
# $(PLAYBACK_DYN_ENTRY) — DYNAMIC module entry, prevent accidental STATIC link
SRCS_BASE := $(filter-out src/db/%.c src/media/playback% \
                         src/media/mix/video_mixer.c \
                         $(PLAYBACK_DYN_ENTRY),$(SRCS_BASE))

# vendored bcg729 —— compile into mod_codecs.so, no longer into nsbcd
BCG729_SRCS := $(wildcard 3rd/bcg729/src/*.c)
SRCS := $(SRCS_BASE)

LIB_SRCS := $(filter-out src/core/main.c,$(SRCS))
HDRS     := $(shell find src/include -name '*.h')

CFLAGS  += -std=gnu99 -D_GNU_SOURCE -Wall -Wextra -Werror -Wno-array-bounds \
           -Wno-missing-braces -Wno-missing-field-initializers -O2 -g -pthread \
           -Wformat -Wformat-security
# Linux 生产构建默认开启二进制安全加固（栈金丝雀 / FORTIFY / Full RELRO / 不可执行栈）
UNAME_S := $(shell uname -s 2>/dev/null)
ifeq ($(UNAME_S),Linux)
CFLAGS  += -fstack-protector-strong -Wno-unused-result
LDFLAGS += -Wl,-z,relro,-z,now -Wl,-z,noexecstack
endif
GCC_VER := $(shell $(CC) -dumpfullversion -dumpversion 2>/dev/null | awk -F. '{print $$1*100+$$2}')
ifeq ($(shell test $(GCC_VER) -ge 409 && echo 1),1)
CFLAGS += -Wno-format-truncation
endif
ifeq ($(shell test $(GCC_VER) -ge 800 && echo 1),1)
CFLAGS += -Wno-stringop-truncation -Wno-stringop-overflow -Wno-stringop-overread
endif

CPPFLAGS += -I src/include -I3rd/include
LDLIBS  += -lpthread -lrt -lm -lpcre2-8

# dynamic module loading: main binary needs -export-dynamic for .so to reference nsbc global symbols
ifeq ($(NSBC_WITH_DLOPEN),1)
CPPFLAGS += -DNSBC_WITH_DLOPEN
LDLIBS   += -ldl
LDFLAGS  += -Wl,--export-dynamic
endif

ifeq ($(NSBC_WITH_OPENSSL),1)
CPPFLAGS += -DNSBC_WITH_OPENSSL
LDLIBS   += -lssl -lcrypto
endif
ifeq ($(NSBC_WITH_SRTP),1)
_SRTP_CFLAGS := $(shell pkg-config --cflags libsrtp2 2>/dev/null)
_SRTP_LIBS   := $(shell pkg-config --libs   libsrtp2 2>/dev/null)
_SRTP_LIBDIR := $(shell pkg-config --variable=libdir libsrtp2 2>/dev/null)
CPPFLAGS += -DNSBC_WITH_SRTP $(_SRTP_CFLAGS)
LDLIBS   += $(if $(_SRTP_LIBS),$(_SRTP_LIBS),-lsrtp2)
ifneq ($(_SRTP_LIBDIR),)
LDFLAGS  += -Wl,-rpath,$(_SRTP_LIBDIR)
endif
endif
ifeq ($(NSBC_WITH_SQLITE),1)
CPPFLAGS += -DNSBC_WITH_SQLITE
# SQLITE_LDLIBS in config.mk comes from pkg-config (more precise), fallback to hardcoded -lsqlite3
LDLIBS   += $(if $(SQLITE_LDLIBS),$(SQLITE_LDLIBS),-lsqlite3)
endif
ifeq ($(NSBC_WITH_BCG729),1)
CPPFLAGS += -DHAVE_BCG729 -I3rd/bcg729/include -I3rd/bcg729/src
$(BUILD)/3rd/bcg729/src/%.o: CFLAGS += -Wno-error -Wno-unused-parameter -Wno-maybe-uninitialized
endif

# Linux 生产构建在 CPPFLAGS 末尾统一覆写 _FORTIFY_SOURCE=2，
# 兼容 GCC 13+ 内置 _FORTIFY_SOURCE=3 及 dpkg-buildflags 外部传入的 CPPFLAGS
ifeq ($(UNAME_S),Linux)
override CPPFLAGS += -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
endif

# sanitizer variants
ifeq ($(SANITIZE),asan)
CFLAGS  += -fsanitize=address -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address
else ifeq ($(SANITIZE),tsan)
CFLAGS  += -fsanitize=thread -fno-omit-frame-pointer -fPIE
LDFLAGS += -fsanitize=thread -pie
else ifeq ($(SANITIZE),ubsan)
CFLAGS  += -fsanitize=undefined -fno-sanitize-recover=all -Wno-error
LDFLAGS += -fsanitize=undefined
else ifeq ($(SANITIZE),debug)
# debug: ASan + UBSan + 完整栈帧，用于精确定位 heap 越界/use-after-free
# 只追加 sanitizer flag，不覆盖基础 CFLAGS（-D_GNU_SOURCE -std=gnu99 -pthread 等）。
# -O2 保留：ASan 在 O2 下也能准确定位越界写，无需特意降到 O1。
CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer -fno-optimize-sibling-calls -Wno-error -DNSBC_DEBUG_REACTOR_SLOTS
LDFLAGS += -fsanitize=address,undefined
endif

OBJS     := $(patsubst %.c,$(BUILD)/%.o,$(LIB_SRCS))
MAIN_OBJ := $(BUILD)/src/core/main.o
TEST_SRCS := $(sort $(wildcard tests/unit/t_*.c))
TEST_BINS := $(patsubst tests/unit/%.c,$(BUILD)/tests/unit/%,$(TEST_SRCS))

TARGET := $(BUILD)/nsbcd
CLI_SRC := src/tools/nsbc_cli.c
CLI_OBJ := $(BUILD)/src/tools/nsbc_cli.o
CLI_TARGET := $(BUILD)/nsbc_cli

# dynamic module .so targets (DYNAMIC_MODS comes from configure's config.mk)
ifeq ($(NSBC_WITH_DLOPEN),1)
DYNAMIC_SOS := $(patsubst %,$(BUILD)/mod/mod_%.so,$(DYNAMIC_MODS))
endif

# CLI
NSBC_CLI_NO_EDITLINE ?= 0
ifeq ($(NSBC_CLI_NO_EDITLINE),1)
CLI_CPPFLAGS = -DNSBC_CLI_NO_EDITLINE
CLI_LDLIBS   = -lpthread
else
CLI_CPPFLAGS =
CLI_LDLIBS   = -lpthread -ledit
endif

.PHONY: all check clean asan tsan ubsan debug install cli modules sync-mod \
        web web-acme web-lowmem web-check web-clean build-acme \
        build build-core build-sidecar build-sidecar-lowmem build-webui dev-webui \
        dev-docker dev-docker-down dev-docker-logs \
        verify-packaging sync-systemd stage \
        pkg-deb pkg-rpm pkg-tar pkg-docker pkg-docker-hostfw \
        deb rpm tarball checksums

# mod.load must be generated before .so build — configure always writes it,
# but as a safety net we also add an explicit Make fallback here.
# configure path: build/mod/mod.load (generated at L665-677 of configure)
# nsbcd reads:   exe_dir/mod/mod.load  (exe_dir = dirname(/proc/self/exe))
# install copy:   $(PREFIX)/etc/nsbc/mod/mod.load
ifeq ($(NSBC_WITH_DLOPEN),1)
all: $(TARGET) $(CLI_TARGET) sync-mod
else
all: $(TARGET) $(CLI_TARGET)
endif

# ================================================================
# WebRTC 第三方 DSP 源码（AECM / AGC / NS / VAD）
#
# 统一规则：-fPIC（要链进 .so）+ -fvisibility=hidden + -w（不满足本项目
# -Wall -Wextra -Werror）+ -DNDEBUG（第三方 assert 不进 abort 路径）。
#
# ⚠ 不要编 spl_init.c / min_max_operations.c —— 它们把
#   WebRtcSpl_MaxAbsValueW16 定义成函数指针变量，会导致符号错绑到 BSS 段并 segfault。
# ================================================================
WEBRTC_DSP_DIR := 3rd/webrtc

# ---- 上行降噪/回声/增益 → 编进 mod_ai_dialog.so ----
# aecm.c 只 extern 依赖 WebRtcSpl_DivW32W16 / DivU32U16（division_operations.c 提供）
WEBRTC_DSP_SRC := $(WEBRTC_DSP_DIR)/noise_suppression.c \
                  $(WEBRTC_DSP_DIR)/aecm.c \
                  $(WEBRTC_DSP_DIR)/agc.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/division_operations.c
WEBRTC_DSP_OBJ := $(patsubst $(WEBRTC_DSP_DIR)/%.c,$(BUILD)/3rd/webrtc/%.o,$(WEBRTC_DSP_SRC))

# ---- WebRTC VAD（core vad_engine.c 的二级语音判据）→ 编进 nsbcd ----
# 依赖：5 个 vad 源 + energy/get_scaling_square + division + 48k 重采样三件套
# （WebRtcVad_InitCore 会调 WebRtcSpl_ResetResample48khzTo8khz，必须一起链）
WEBRTC_VAD_SRC := $(WEBRTC_DSP_DIR)/common_audio/vad/webrtc_vad.c \
                  $(WEBRTC_DSP_DIR)/common_audio/vad/vad_core.c \
                  $(WEBRTC_DSP_DIR)/common_audio/vad/vad_filterbank.c \
                  $(WEBRTC_DSP_DIR)/common_audio/vad/vad_gmm.c \
                  $(WEBRTC_DSP_DIR)/common_audio/vad/vad_sp.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/energy.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/get_scaling_square.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/division_operations.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/resample_48khz.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/resample_by_2_internal.c \
                  $(WEBRTC_DSP_DIR)/common_audio/signal_processing/resample_fractional.c
WEBRTC_VAD_OBJ := $(patsubst $(WEBRTC_DSP_DIR)/%.c,$(BUILD)/3rd/webrtc/%.o,$(WEBRTC_VAD_SRC))

$(BUILD)/3rd/webrtc/%.o: $(WEBRTC_DSP_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -fvisibility=hidden -w -DNDEBUG \
	      -I$(WEBRTC_DSP_DIR)/common_audio/signal_processing/include \
	      $(CPPFLAGS) -c -o $@ $<

OBJS += $(WEBRTC_VAD_OBJ)

# ================================================================
# dynamic module build rule: each mod_xxx.so independently built with -shared -fPIC
#
# 关键：pattern rule 里不能用 ifeq ($(MOD_STEM),xxx) —— $* 在解析阶段还没绑定，
# ifeq 永远求值为 false。用 target-specific variable 给每个模块注入额外 flags。
# ================================================================
ifeq ($(NSBC_WITH_DLOPEN),1)

ifeq ($(NSBC_WITH_CURL),1)
AI_DIALOG_LDLIBS   := $(shell pkg-config --libs libcurl 2>/dev/null)
AI_DIALOG_CPPFLAGS := $(shell pkg-config --cflags libcurl 2>/dev/null) -DHAVE_REAL_ASR_TTS
else
AI_DIALOG_LDLIBS   :=
AI_DIALOG_CPPFLAGS :=
endif

# ---- per-module extra flags（target-specific variable）----
$(BUILD)/mod/mod_av.so: MOD_EXTRA_LDLIBS = $(AV_LDLIBS) \
    -Wl,-rpath,$(shell pkg-config --variable=libdir libavcodec 2>/dev/null || echo /usr/lib/x86_64-linux-gnu)
$(BUILD)/mod/mod_ai_dialog.so: MOD_EXTRA_LDLIBS   = $(AI_DIALOG_LDLIBS)
$(BUILD)/mod/mod_ai_dialog.so: MOD_EXTRA_CPPFLAGS = $(AI_DIALOG_CPPFLAGS)

# ---- WebRTC DSP（第三方 AECM / AGC / NS）→ 编进 mod_ai_dialog.so ----
# 源码清单与编译规则在上方（与 VAD 共用），这里只声明模块依赖
MOD_SRC_ai_dialog += $(WEBRTC_DSP_OBJ)
$(BUILD)/mod/mod_codecs.so: MOD_EXTRA_CFLAGS     = -Wno-error -Wno-unused-parameter -Wno-maybe-uninitialized

# ---- defaults ----
$(BUILD)/mod/%.so: MOD_EXTRA_LDLIBS   ?=
$(BUILD)/mod/%.so: MOD_EXTRA_CPPFLAGS ?=
$(BUILD)/mod/%.so: MOD_EXTRA_CFLAGS   ?=

# ---- pattern rule ----
# ★ 每个 .so 必须显式依赖自己的源码：pattern rule 里拿不到 $*，而
#   MOD_SRC_$(...) 只能在 recipe 里展开，导致 .so 一旦存在就永远不重建
#   （改了 ai_dialog.c 却一直在跑旧 .so）。这里在解析期用 foreach+eval
#   为每个动态模块生成显式依赖。
$(foreach m,$(DYNAMIC_MODS),$(eval $(BUILD)/mod/mod_$(m).so: $(MOD_SRC_$(m))))
$(BUILD)/mod/%.so:
	@mkdir -p $(dir $@)
	@echo "  MOD $@"
	$(CC) -shared -fPIC -fvisibility=hidden \
	      $(CFLAGS) $(MOD_EXTRA_CFLAGS) $(CPPFLAGS) $(MOD_EXTRA_CPPFLAGS) \
	      -o $@ \
	      $(MOD_SRC_$(subst mod_,,$*)) \
	      $(LDLIBS) $(MOD_EXTRA_LDLIBS)
endif

modules: $(DYNAMIC_SOS) sync-mod

ifeq ($(NSBC_WITH_DLOPEN),1)
$(TARGET): $(OBJS) $(MAIN_OBJ) | $(DYNAMIC_SOS)
else
$(TARGET): $(OBJS) $(MAIN_OBJ)
endif
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	cp -f $@ .

# ---- sync-mod: phony，每次 make 都跑，把 build/mod/ 同步到 ./mod/ ----
# mod.load 和 .so 是独立产物，生成顺序不保证；sync-mod 作为独立目标
# 不挂在 $(TARGET) recipe 上，即使 nsbcd 已是最新也能确保 ./mod/ 完整。
.PHONY: sync-mod
ifeq ($(NSBC_WITH_DLOPEN),1)
sync-mod: $(DYNAMIC_SOS) $(BUILD)/mod/mod.load
	@rm -rf ./mod
	@cp -a $(BUILD)/mod ./mod
	@echo "  SYNC ./mod ($(words $(DYNAMIC_MODS)) .so + mod.load)"
else
sync-mod:
endif

# Fallback: generate build/mod/mod.load if configure didn't run
# (configure always writes it at $(BUILD)/mod/mod.load; this is just a safety net)
ifeq ($(NSBC_WITH_DLOPEN),1)
$(BUILD)/mod/mod.load:
	@mkdir -p $(dir $@)
	@if [ ! -f $@ ] && [ -n "$(DYNAMIC_MODS)" ]; then \
	  for m in $(DYNAMIC_MODS); do echo "mod_$$m.so" >> $@; done; \
	  echo "  GEN $@ (Make fallback, $(words $(DYNAMIC_MODS)) modules)"; \
	fi
endif

$(CLI_OBJ): $(CLI_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(CLI_CPPFLAGS) -c -o $@ $<

$(CLI_TARGET): $(CLI_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(CLI_LDLIBS)
	cp -f $@ .


$(BUILD)/3rd/cjson/cJSON.o: CPPFLAGS += -I3rd/include/cjson
$(BUILD)/3rd/cjson/cJSON.o: CFLAGS += -Wno-error

$(BUILD)/%.o: %.c $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

# 内部共享头文件不在 src/include/ 下，显式补齐增量构建依赖
$(BUILD)/src/sip/b2b%.o: src/sip/b2b_internal.h
$(BUILD)/tests/unit/t_b2b_split: src/sip/b2b_internal.h
$(BUILD)/src/media/bridge/media_bridge.o: src/media/bridge/bridge_internal.h
$(BUILD)/src/media/bridge/bridge_%.o: src/media/bridge/bridge_internal.h
$(BUILD)/tests/unit/t_media_bridge_split: src/media/bridge/bridge_internal.h
$(BUILD)/src/mod/security/security.o: src/mod/security/sec_internal.h
$(BUILD)/src/mod/security/sec_%.o: src/mod/security/sec_internal.h
$(BUILD)/tests/unit/t_security_split: src/mod/security/sec_internal.h

$(BUILD)/tests/unit/%: tests/unit/%.c tests/unit/test_support.c $(OBJS) $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I src/core $(LDFLAGS) -o $@ $< tests/unit/test_support.c $(OBJS) $(LDLIBS)

check: $(TEST_BINS) $(TARGET)
	@fail=0; for t in $(TEST_BINS); do \
	  echo "== $$t"; timeout 60 stdbuf -oL -eL $$t || fail=1; \
	done; if [ $$fail -ne 0 ]; then echo "UNIT TESTS FAILED"; exit 1; fi
	@echo "ALL UNIT TESTS PASSED"

asan:
	$(MAKE) --no-print-directory SANITIZE=asan BUILD=$(BUILD)-asan -j$(NPROC) check
tsan:
	$(MAKE) --no-print-directory SANITIZE=tsan BUILD=$(BUILD)-tsan -j$(NPROC) check
ubsan:
	$(MAKE) --no-print-directory SANITIZE=ubsan BUILD=$(BUILD)-ubsan -j$(NPROC) check

# debug: ASan + UBSan + 低优化度 + 完整帧指针，只编译不跑测试
#   产物: build-debug/nsbcd, build-debug/nsbc_cli, ./nsbcd
#   运行时建议: ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:strict_string_checks=1:check_initialization_order=1 ./nsbcd
#   作用: 精确定位 heap 越界写 / use-after-free / double-free / 未定义行为
debug:
	@echo "=== [debug] SANITIZE=debug → ASan+UBSan+O1 (BUILD=$(BUILD)-debug) ==="
	$(MAKE) --no-print-directory SANITIZE=debug BUILD=$(BUILD)-debug -j$(NPROC) all
	@echo ""
	@echo "✅ debug build done → ./nsbcd (ASan+UBSan, no tests)"
	@echo "   run:  ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 ./nsbcd"
	@echo "   sipp: 另开终端 CPS=50 跑 60s 压测触发 bug"
	@echo "   clean: rm -rf build-debug"


PREFIX ?= /opt/nsbc
DESTDIR ?=

# WITH_WEB=1 (default)  → install 同时构建安装 nsbc-web (需要 Rust stable toolchain)
# WITH_WEB=0             → install 只装 C core (无 Rust 环境的服务器)
WITH_WEB ?= 1

# ============================================================
# 统一构建体系入口（core / sidecar / webui，统一标准版构建）
#   ARCH       ?= amd64     # amd64 | arm64
#   DISTRO     ?= debian12  # debian12 | el9（stage / pkg-tar 用）
#   WITH_WEBUI ?= 1         # 0 可显式跳过前端构建
# ============================================================
WITH_WEBUI            ?= 1
ARCH                  ?= amd64
DISTRO                ?= el9
DOCKER_TAG            ?= nsbc:local

build-core: all

build-sidecar:
	@echo "=== [sidecar] cargo build --release --locked --bin nsbc-web --features acme ==="
	@cd web && cargo build --release --locked --bin nsbc-web --features acme

# 2G 小云专用：单 rustc 串行编译 + 关闭 LTO，避免 OOM Killer
# 与 web-acme 一致：先构建 Vue 前端，再串行编 Rust，最后同步 static
build-sidecar-lowmem:
	@echo "=== [sidecar-lowmem] 2G 小云专用：前端 + CARGO_BUILD_JOBS=1 + lto=off ==="
	@if [ "$(WITH_WEBUI)" = "1" ]; then bash scripts/build/build-webui.sh --optional; fi
	@cd web && CARGO_BUILD_JOBS=1 cargo build --profile release-lowmem --locked --bin nsbc-web --features acme
	@cp -f web/target/release-lowmem/nsbc-web .
	@rm -rf static && cp -a web/static .
	@echo "✅ sidecar-lowmem done → ./nsbc-web + ./static"

build-webui:
	@bash scripts/build/build-webui.sh
	@echo "=== rm -rf + cp web/static → ./static （确保 ui2 干净覆盖） ==="
	rm -rf static
	cp -a web/static .
	@echo "✅ ./static/ ready（含 ui2 + 旧版 console + 全部资源）"

dev-webui:
	@bash scripts/build/build-webui.sh --dev

build: build-core build-sidecar build-webui
	@echo "=== cp sidecar binary → project root ==="
	cp -f web/target/release/nsbc-web .
	@echo "✅ build done → nsbcd + nsbc-web + static/ui2 → ./"

# 兼容既有开发快捷目标（指向 sidecar；WITH_WEBUI=1 时顺带编 UI2，缺 Node/Docker 仅警告不中断）
web:
	@echo "=== [sidecar] build (acme mode) ==="
	@if [ "$(WITH_WEBUI)" = "1" ]; then bash scripts/build/build-webui.sh --optional; fi
	$(MAKE) -C web build WITH_WEBUI=0
	cp -f web/target/release/nsbc-web .
	rm -rf static && cp -a web/static .
	@echo "✅ nsbc-web + static（含 ui2）→ ./ (和 nsbcd/nsbc_cli 并列)"

web-acme:
	@echo "=== [sidecar] build-acme (public ACME TLS-ALPN-01) ==="
	@if [ "$(WITH_WEBUI)" = "1" ]; then bash scripts/build/build-webui.sh --optional; fi
	$(MAKE) -C web build-acme WITH_WEBUI=0
	cp -f web/target/release/nsbc-web .
	rm -rf static && cp -a web/static .
	@echo "✅ nsbc-web + static（含 ui2）→ ./ (和 nsbcd/nsbc_cli 并列)"

# 2G 小云：web-lowmem 一键构建（前端 + 串行编译，与 web-acme 一致）
web-lowmem:
	@echo "=== [sidecar-lowmem] 2G 小云专用（前端 + 单 rustc 串行） ==="
	@if [ "$(WITH_WEBUI)" = "1" ]; then bash scripts/build/build-webui.sh --optional; fi
	$(MAKE) -C web build-lowmem WITH_WEBUI=0
	cp -f web/target/release-lowmem/nsbc-web .
	rm -rf static && cp -a web/static .
	@echo "✅ nsbc-web (lowmem) + static → ./"

web-check:
	$(MAKE) -C web check

web-clean:
	$(MAKE) -C web clean

build-acme: all web-acme

# install: 与运行期约定一致的同级布局（nsbcd 与 mod/ 同级，默认装入 /opt/nsbc）
# 生产宿主机部署建议直接使用 `make pkg-deb` / `make pkg-rpm` / `make pkg-tar` + install.sh
install: $(TARGET) $(CLI_TARGET)
	install -d $(DESTDIR)$(PREFIX)/conf $(DESTDIR)$(PREFIX)/mod $(DESTDIR)$(PREFIX)/web
	install -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/nsbcd
	install -m 0755 $(CLI_TARGET) $(DESTDIR)$(PREFIX)/nsbc_cli
	@if [ ! -f $(DESTDIR)$(PREFIX)/conf/nsbc.yaml ]; then \
	  install -m 0644 conf/nsbc.yaml $(DESTDIR)$(PREFIX)/conf/nsbc.yaml; \
	fi
ifeq ($(NSBC_WITH_DLOPEN),1)
	@if [ -d $(BUILD)/mod ]; then \
	  for so in $(BUILD)/mod/*.so; do install -m 0644 $$so $(DESTDIR)$(PREFIX)/mod/; done; \
	fi
	@if [ -f $(BUILD)/mod/mod.load ]; then install -m 0644 $(BUILD)/mod/mod.load $(DESTDIR)$(PREFIX)/mod/mod.load; fi
endif
ifeq ($(WITH_WEB),1)
	@echo ""
	@echo "=== WITH_WEB=1 → build + install sidecar & webui ==="
	@if [ "$(WITH_WEBUI)" = "1" ]; then bash scripts/build/build-webui.sh --optional; fi
	$(MAKE) build-sidecar
	install -m 0755 web/target/release/nsbc-web $(DESTDIR)$(PREFIX)/nsbc-web
	rm -rf $(DESTDIR)$(PREFIX)/web/static
	cp -a web/static $(DESTDIR)$(PREFIX)/web/static
	@echo "✅ NSBC 已安装到 $(DESTDIR)$(PREFIX)/ (nsbcd + mod/ + nsbc-web + web/static/)"
else
	@echo "WITH_WEB=0 → 跳过 sidecar。如需安装边车: make build-sidecar"
endif

clean:
	rm -rf build
	$(MAKE) -C web clean

# ============================================================
# 本地开发容器栈（ops/compose）
# ============================================================
dev-docker:
	@bash scripts/dev/docker.sh up

dev-docker-down:
	@bash scripts/dev/docker.sh down

dev-docker-logs:
	@bash scripts/dev/docker.sh logs

# ============================================================
# 打包一致性检查与模板同步
# ============================================================
sync-systemd:
	@bash scripts/build/render-systemd.sh --sync-debian

verify-packaging:
	@bash scripts/release/bump-version.sh --check
	@bash scripts/build/render-systemd.sh --check

# ============================================================
# 全形态构建与打包（产物统一输出到 dist/，不污染源码根目录）
#   make stage        DISTRO=debian12|el9 ARCH=amd64|arm64
#   make pkg-deb      ARCH=amd64|arm64
#   make pkg-rpm      ARCH=amd64|arm64
#   make pkg-tar      DISTRO=debian12|el9 ARCH=amd64|arm64
#   make pkg-docker   DOCKER_TAG=nsbc:local
#   make pkg-docker-hostfw DOCKER_TAG=nsbc:hostfw
#   make checksums
# ============================================================
stage:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/stage.sh --distro "$(DISTRO)" --arch "$(ARCH)"

pkg-deb:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/pkg-deb.sh --arch "$(ARCH)"

pkg-rpm:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/pkg-rpm.sh --arch "$(ARCH)"

pkg-tar:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/pkg-tar.sh --distro "$(DISTRO)" --arch "$(ARCH)"

pkg-docker:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/pkg-docker.sh --target runtime --tag "$(DOCKER_TAG)"

pkg-docker-hostfw:
	@NSBC_WITH_CURL="$(NSBC_WITH_CURL)" \
	  bash scripts/build/pkg-docker.sh --target runtime-hostfw --tag "$(DOCKER_TAG)"

checksums:
	@bash scripts/release/checksums.sh

# 简写别名（兼容历史 `make deb`）
deb: pkg-deb
rpm: pkg-rpm
tarball: pkg-tar

