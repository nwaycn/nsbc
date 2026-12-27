# ============================================================
# nsbc-web (Rust sidecar) build Makefile
#
# Copyright 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司
# Contact: 1354608370@qq.com
# Licensed under the Apache License, Version 2.0. See LICENSE in project root.
# ============================================================
#
# Usage:
#   make fetch         online dep fetch (disable vendor -> rebuild lockfile -> fetch)
#   make vendor        online vendor (fetch + cargo vendor)
#   make build         default build WITH acme feature (public ACME; run `make vendor` first)
#   make build FEATURES=   pure intranet build (no acme, zero extra crates, offline)
#   make run           start with acme feature
#   make clean         cargo clean
#
# Note:
#   - cargo fetch / generate-lockfile does not support --features
#     lockfile always contains all deps in Cargo.toml (including optional certon)
#     only build/check/run decides whether to include based on --features
#   - --features goes AFTER the cargo subcommand name:
#     ✅ cargo build --features acme
#     ❌ cargo --features acme build
#
# ============================================================

CARGO       := cargo
RELEASE_DIR := target/release
BINARY      := $(RELEASE_DIR)/nsbc-web
# 默认启用 acme 特性（公网 ACME）；如只需内网精简构建：
#   make build FEATURES=
FEATURES    ?= acme
# WITH_WEBUI=1 时顺带构建新版前端 UI2（没装 Node/Docker 只警告不阻断 Rust 编译）
WITH_WEBUI ?= 1
# 仅当存在 vendor/ 目录或显式传 OFFLINE=1 时启用 --offline，避免未 vendor 时报错
OFFLINE    ?= $(if $(wildcard vendor),1,0)
CARGO_LOCK_FLAGS := --locked $(if $(filter 1,$(OFFLINE)),--offline)
# 仅有 FEATURES 非空时追加 --features，FEATURES= 可显式关闭
ACME_FLAG   := $(if $(FEATURES),--features $(FEATURES))

# 裸 `make` 默认构建（本文件第一个规则是 fetch，若不指定会误跑 fetch）
.DEFAULT_GOAL := build

# auto-detect whether .cargo/config.toml has vendor config
VENDOR_CFG  := .cargo/config.toml
VENDOR_BAK  := .cargo/config.toml.bak

# =====================================================================
# Auto-Cargo.lock: if Cargo.lock missing and we're not cleaning,
# generate it so first-time `make` works out of the box.
# =====================================================================
HAVE_LOCK := $(wildcard Cargo.lock)

ifneq ($(filter clean fetch fetch-refresh vendor,$(MAKECMDGOALS)),clean fetch fetch-refresh vendor)
ifeq ($(HAVE_LOCK),)
$(info [web/Makefile] Cargo.lock not found — running cargo generate-lockfile ...)
_lock_rc := $(shell $(CARGO) generate-lockfile 2>&1; echo $$?)
$(if $(filter 0,$(_lock_rc)),,$(error cargo generate-lockfile failed (exit $(_lock_rc)) — run `make fetch` or check network))
endif
endif

.PHONY: all fetch vendor build build-acme build-lowmem install run run-acme clean check check-acme

# ===== 1. online preparation (first time or after Cargo.toml changes) =====
# cargo generate-lockfile auto-parses all deps in Cargo.toml (including optional certon)
#
# fetch (default): preserve existing Cargo.lock if present, only regenerate when absent.
#   → Keeps reproducible builds; does NOT pull latest versions on every run.
#   → Use make fetch-refresh after editing Cargo.toml / bumping deps to force a fresh resolve.
fetch:
	@echo "=== temporarily disable vendor config (online mode) ==="
	@if [ -f $(VENDOR_CFG) ]; then \
		cp $(VENDOR_CFG) $(VENDOR_BAK); \
		rm -f $(VENDOR_CFG); \
		echo "  saved → $(VENDOR_BAK)"; \
	else \
		echo "  no $(VENDOR_CFG) — skip"; \
	fi
	@if [ -f Cargo.lock ]; then \
		echo "=== Cargo.lock present — skip generate-lockfile, cargo fetch only ==="; \
	else \
		echo "=== no Cargo.lock — running cargo generate-lockfile ==="; \
		$(CARGO) generate-lockfile; \
	fi
	$(CARGO) fetch
	@echo "=== restore vendor config ==="
	@if [ -f $(VENDOR_BAK) ]; then \
		mv $(VENDOR_BAK) $(VENDOR_CFG); \
		echo "  restored $(VENDOR_CFG)"; \
	fi
	@echo "✅ fetch done (Cargo.lock preserved)"

# Force-fetch: delete Cargo.lock + fully regenerate (use after Cargo.toml edits)
fetch-refresh:
	@echo "=== FORCE rebuild Cargo.lock ==="
	rm -f Cargo.lock
	@$(MAKE) fetch

vendor: fetch
	@echo "=== clear old vendor ==="
	rm -rf vendor
	@echo "=== cargo vendor ==="
	$(CARGO) vendor vendor --versioned-dirs
	@echo "✅ vendor done (vendor/ directory generated)"

# ===== 2. compile =====
all: build

# build: 编译 + 便捷 cp 到项目根（开发模式快速 ./nsbc-web 直接跑）
# 注意: 正式部署请用 `make install` （由根 Makefile 调 web install）
build:
	@if [ "$(WITH_WEBUI)" = "1" ] && [ -x ../scripts/build/build-webui.sh ]; then \
		bash ../scripts/build/build-webui.sh --optional; \
	fi
	@echo "=== cargo build --release (features: $(if $(FEATURES),$(FEATURES),none)) ==="
	$(CARGO) build --release $(CARGO_LOCK_FLAGS) $(ACME_FLAG)
	@echo "✅ build done → $(BINARY)"
	@echo "=== cp to parent directory (dev convenience) ==="
	cp -f target/release/nsbc-web ../.
	rm -rf ../static && cp -a static ../.
	@echo "✅ local copy done (nsbc-web + static → project root)"

build-acme:
	@if [ "$(WITH_WEBUI)" = "1" ] && [ -x ../scripts/build/build-webui.sh ]; then \
		bash ../scripts/build/build-webui.sh --optional; \
	fi
	@echo "=== cargo build --release --features acme (public ACME) ==="
	$(CARGO) build --release $(CARGO_LOCK_FLAGS) --features acme
	@echo "=== cp to parent directory (dev convenience) ==="
	cp -f target/release/nsbc-web ../.
	rm -rf ../static && cp -a static ../.
	@echo "✅ local copy done (nsbc-web + static → project root)"

# =====================================================================
# build-lowmem: 2G 小云 / OOM-prone 构建专用
#
#   为什么需要:
#     2core 2G 云上默认 `make build-acme` 必被 OOM Killer 杀——
#     release profile 的 thin LTO + codegen-units=8 在 axum+sqlx+rustls
#     全量编译时峰值内存 ~3GB。
#
#   怎么工作:
#     1. --profile release-lowmem  (Cargo.toml 里: lto=off, codegen-units=16)
#     2. CARGO_BUILD_JOBS=1         强制 cargo 同一时刻只跑 1 个 rustc
#                                   —— 单进程峰值 ~500MB，2G 稳稳编完
#     3. 同 build-acme 一样先构建 Vue 前端（WITH_WEBUI=1 时）
#        产出 static/ 后再串行编 Rust —— 不需要手工单独构建前端
#
#   代价:
#     - 编译时间长 3-5 倍（串行），但不会 OOM
#     - 二进制比 release 略大 5-10%（无 LTO），运行性能差异 <2%
#     - 适合: 云上测试 / 2G 内存小机器 / 一次性部署
# =====================================================================
build-lowmem:
	@if [ "$(WITH_WEBUI)" = "1" ] && [ -x ../scripts/build/build-webui.sh ]; then \
		bash ../scripts/build/build-webui.sh --optional; \
	fi
	@echo "=== [lowmem] 2G 小云专用构建（前端 + 串行编译） ==="
	@echo "=== [lowmem] CARGO_BUILD_JOBS=1 — 强制单 rustc 进程，峰值 ~500MB ==="
	CARGO_BUILD_JOBS=1 $(CARGO) build --profile release-lowmem $(CARGO_LOCK_FLAGS) --features acme
	@echo "=== cp to parent directory ==="
	cp -f target/release-lowmem/nsbc-web ../.
	rm -rf ../static && cp -a static ../.
	@echo "✅ lowmem build done → target/release-lowmem/nsbc-web (单 rustc 串行编译)"

# install: 正式部署安装（由根 Makefile install 调，或单独调）
# PREFIX / DESTDIR 从父 Makefile 或环境继承；默认 /usr/local/web
# 装 $(PREFIX)/web/nsbc-web + $(PREFIX)/web/static/
PREFIX   ?= /usr/local
DESTDIR  ?=
WEB_INSTALL_DIR := $(DESTDIR)$(PREFIX)/web

install:
	@echo "=== web install → $(WEB_INSTALL_DIR) ==="
	@mkdir -p $(WEB_INSTALL_DIR)
	install -m 0755 target/release/nsbc-web $(WEB_INSTALL_DIR)/nsbc-web
	cp -rf static $(WEB_INSTALL_DIR)/static
	@echo "✅ web install done:"
	@echo "   $(WEB_INSTALL_DIR)/nsbc-web"
	@echo "   $(WEB_INSTALL_DIR)/static/"

# ===== 3. quick check (no binary output) =====
check:
	$(CARGO) check --release $(CARGO_LOCK_FLAGS) $(ACME_FLAG)

check-acme:
	$(CARGO) check --release $(CARGO_LOCK_FLAGS) --features acme

# ===== 4. run =====
run: build
	@echo "=== start nsbc-web (features: $(if $(FEATURES),$(FEATURES),none)) ==="
	./$(BINARY)

run-acme: build-acme
	@echo "=== start nsbc-web (public ACME TLS-ALPN-01) ==="
	./$(BINARY)

# ===== 5. clean =====
clean:
	$(CARGO) clean
	@echo "✅ cargo clean done"
