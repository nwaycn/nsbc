# =====================================================================
# MiniCPM — 编译 Rust 桥，并把二进制复制到本目录（和 Models/ 同级）
# =====================================================================
#   make          编译 + 复制（默认）
#   make build    只编（cargo build --release）
#   make cp       只复制 rust/target/release/minicpm-omni-bridge[.exe] → ./
#   make run      用 config.ini 起 serve
#   make clean    删除本目录二进制 + cargo clean
#
# 配置：config.ini（本目录），命令行参数优先级更高
# 变量：CARGO=cargo
# =====================================================================

CARGO    ?= cargo
RUST_DIR := rust
RUST_BIN := $(RUST_DIR)/target/release/minicpm-omni-bridge

ifeq ($(OS),Windows_NT)
BIN      := minicpm-omni-bridge.exe
RUN_BIN  := .\$(BIN)
# cmd.exe 没有 cp；这里用 PowerShell 做等价复制（Git Bash / WSL 下可用 make COPY=cp）
COPY_BIN = powershell -NoProfile -Command "Copy-Item -Force '$(RUST_BIN).exe' './$(BIN)'"
DEL_BIN  := powershell -NoProfile -Command "Remove-Item -Force -ErrorAction SilentlyContinue '$(BIN)'"
else
BIN      := minicpm-omni-bridge
RUN_BIN  := ./$(BIN)
COPY_BIN = cp -f $(RUST_BIN) ./$(BIN)
DEL_BIN  := rm -f $(BIN)
endif

.PHONY: all build cp run clean

all: build cp

build:
	$(CARGO) build --release --manifest-path $(RUST_DIR)/Cargo.toml

cp:
	$(COPY_BIN)
	@echo 已复制: $(BIN)

run: all
	$(RUN_BIN) serve --config config.ini

clean:
	-$(DEL_BIN)
	$(CARGO) clean --manifest-path $(RUST_DIR)/Cargo.toml
