package main

/*
 * config.go — 极简 INI 配置（与 MiniCPM/config.ini 同一套语法）
 *
 *   [section]
 *   key = value
 *
 * 规则：
 *   - 注释必须独占一行（# 或 ; 开头），值里不解析行内注释
 *   - 值两侧引号会被去掉；空值等同「未配置」，交给内置默认值
 *   - 文件不存在不报错，全部走默认值
 *
 * 优先级：命令行显式参数 > config.ini > 内置默认值。
 * 实现方式：flag.Parse 之前把 INI 值写回各 flag（Value.Set），
 * 之后 Parse 时命令行给出的参数仍然会覆盖它。
 */

import (
	"flag"
	"fmt"
	"os"
	"strings"
)

type iniFile struct {
	path   string
	loaded bool
	vals   map[string]string
}

func loadINI(path string) *iniFile {
	f := &iniFile{path: path, vals: map[string]string{}}
	data, err := os.ReadFile(path)
	if err != nil {
		return f
	}
	f.loaded = true

	section := ""
	for _, raw := range strings.Split(string(data), "\n") {
		line := strings.TrimSpace(raw)
		if line == "" || strings.HasPrefix(line, "#") || strings.HasPrefix(line, ";") {
			continue
		}
		if strings.HasPrefix(line, "[") && strings.HasSuffix(line, "]") {
			section = strings.ToLower(strings.TrimSpace(line[1 : len(line)-1]))
			continue
		}
		k, v, ok := strings.Cut(line, "=")
		if !ok {
			continue
		}
		key := section + "." + strings.ToLower(strings.TrimSpace(k))
		val := strings.Trim(strings.TrimSpace(v), `"'`)
		if val != "" {
			f.vals[key] = val
		}
	}
	return f
}

func (f *iniFile) get(section, key string) string {
	return f.vals[section+"."+key]
}

func (f *iniFile) count() int { return len(f.vals) }

// iniFlagMap — flag 名 → {section, key}
var iniFlagMap = map[string][2]string{
	"api-base":            {"api", "base"},
	"api-token":           {"api", "token"},
	"insecure":            {"api", "insecure"},
	"sse-url":             {"api", "sse_url"},
	"ollama-endpoint":     {"provider", "ollama_endpoint"},
	"ollama-model":        {"provider", "ollama_model"},
	"bridge-endpoint":     {"provider", "bridge_endpoint"},
	"backend":             {"provider", "backend"},
	"transport":           {"call", "transport"},
	"vad-mode":            {"call", "vad_mode"},
	"chunk-bytes":         {"call", "chunk_bytes"},
	"vad-barge-in":        {"call", "barge_in"},
	"barge-in-rms":        {"call", "barge_in_rms"},
	"transfer-dest":       {"call", "transfer_dest"},
	"tts-addr":            {"call", "tts_addr"},
	"call-id":             {"call", "call_id"},
	"history-turns":       {"history", "turns"},
	"history-audio-turns": {"history", "audio_turns"},
	"history-audio-sec":   {"history", "audio_sec"},
	"record-dir":          {"record", "dir"},
	"greeting-text":       {"call", "greeting_text"},
}

func applyINIToFlags(f *iniFile) {
	for name, sk := range iniFlagMap {
		v := f.get(sk[0], sk[1])
		if v == "" {
			continue
		}
		fl := flag.Lookup(name)
		if fl == nil {
			continue
		}
		if err := fl.Value.Set(v); err != nil {
			fmt.Fprintf(stderr, "[config] %s.%s=%q 不适用于 -%s: %v\n", sk[0], sk[1], v, name, err)
			continue
		}
		fl.DefValue = v
	}
}

// preScanConfigPath — 在 flag.Parse 之前拿到 -config 的值（两段式解析）
func preScanConfigPath(def string) string {
	for i, a := range os.Args[1:] {
		switch {
		case a == "-config" || a == "--config":
			if i+2 < len(os.Args) {
				return os.Args[i+2]
			}
		case strings.HasPrefix(a, "-config="), strings.HasPrefix(a, "--config="):
			return a[strings.IndexByte(a, '=')+1:]
		}
	}
	return def
}
