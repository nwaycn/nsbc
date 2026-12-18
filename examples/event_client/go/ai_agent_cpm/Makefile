# =====================================================================
# ai_agent_cpm — 一键编译 Go Agent + Rust 桥（minicpm-omni-bridge）
# =====================================================================
#   make              默认目标：Go agent + Rust 桥，两个都编
#   make go           只编 Go：ai_agent_cpm[.exe]
#   make rust         编 Rust 桥，并复制到 MiniCPM/minicpm-omni-bridge[.exe]（交给 MiniCPM/Makefile）
#   make check        gofmt 报告 + go vet + cargo fmt --check + cargo test
#   make models-check 用 Rust 桥核对 MiniCPM/Models 下 9 个 GGUF（不启动引擎）
#   make run-bridge   按 MiniCPM/config.ini 起 Rust 桥
#   make fmt          格式化 Go + Rust 源码
#   make clean        删除 Go 产物 + cargo clean
#
# 配置：本目录 config.ini（Go agent，-config 可改）+ MiniCPM/config.ini（Rust 桥）
#       两边都是「命令行参数 > config.ini > 内置默认值」
#
# 变量（命令行可覆盖，例如 make MODELS=D:/Models NGL=0）：
#   GO / CARGO / MODELS / ENGINE / BRIDGE_LISTEN / NGL / NCTX / LDFLAGS
#
# 路径说明：Go 的 go.mod 在上一级目录（examples/event_client/go），本目录只是包目录，
#           所以 go build 必须在本目录执行；Rust 用 --manifest-path 定位 MiniCPM/rust。
# =====================================================================

GO      ?= go
CARGO   ?= cargo
MAKE    ?= make

GO_PKG        := .
RUST_DIR      := MiniCPM/rust
RUST_MANIFEST := $(RUST_DIR)/Cargo.toml

# 仅 models-check 用；其余（engine/ngl/nctx/listen）都在 MiniCPM/config.ini
MODELS        ?= MiniCPM/Models
LDFLAGS       ?= -s -w

ifeq ($(OS),Windows_NT)
BIN      := ai_agent_cpm.exe
RUST_BIN := MiniCPM/minicpm-omni-bridge.exe
# 路径要放进 -Command 字符串里，否则 powershell 只会把它当自己的参数丢掉
DEL_BIN  := powershell -NoProfile -Command "Remove-Item -Force -ErrorAction SilentlyContinue '$(BIN)'"
else
BIN      := ai_agent_cpm
RUST_BIN := MiniCPM/minicpm-omni-bridge
DEL_BIN  := rm -f $(BIN)
endif

# gofmt -l 在 CWD 递归，不依赖 shell 通配符，cmd / sh 下都能跑
GOFMT_BAD := $(shell gofmt -l .)

.PHONY: all go rust check fmt models-check run-bridge clean

all: go rust
	@echo 构建完成：
	@echo   Go   agent : $(BIN)
	@echo   Rust 桥    : $(RUST_BIN)

go:
	$(GO) build -trimpath -ldflags "$(LDFLAGS)" -o $(BIN) $(GO_PKG)

rust:
	$(MAKE) -C MiniCPM

check:
	@echo gofmt : $(if $(strip $(GOFMT_BAD)),需要格式化 -> $(GOFMT_BAD),OK)
	$(GO) vet ./...
	$(CARGO) fmt --manifest-path $(RUST_MANIFEST) --check
	$(CARGO) test --manifest-path $(RUST_MANIFEST)

fmt:
	gofmt -w .
	$(CARGO) fmt --manifest-path $(RUST_MANIFEST)

models-check:
	$(CARGO) run --quiet --release --manifest-path $(RUST_MANIFEST) -- check --models $(MODELS)

run-bridge:
	$(MAKE) -C MiniCPM run

clean:
	-$(DEL_BIN)
	$(CARGO) clean --manifest-path $(RUST_MANIFEST)
