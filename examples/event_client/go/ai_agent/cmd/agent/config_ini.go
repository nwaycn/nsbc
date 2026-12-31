// config_ini.go — cmd/agent 的 INI 配置加载
//
// 与 ai_agent_cpm/config.go 同一套极简 INI 语法：
//
//	[section]
//	key = value
//
// 规则：
//   - 注释必须独占一行（# 或 ; 开头），值里不解析行内注释
//   - 值两侧引号会被去掉；空值等同「未配置」，交给内置默认值
//   - 文件不存在不报错，全部走默认值
//
// 优先级：命令行显式参数 > config.ini > agent.yaml(viper) > 代码默认值。
// 实现方式：flag.Parse 之前把 INI 值写回各 flag（Value.Set），
// 之后 Parse 时命令行给出的参数仍然会覆盖它。
package main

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
// 与 cmd/agent/main.go 里定义的 flag 一一对应。
var iniFlagMap = map[string][2]string{
	"pg-dsn":         {"pg", "dsn"},
	"jwt-secret":     {"jwt", "secret"},
	"config-dir":     {"tenant", "config_dir"},
	"http-listen":    {"http", "listen"},
	"nsbc-api-base":  {"nsbc", "api_base"},
	"nsbc-api-token": {"nsbc", "api_token"},
	"nsbc-tenant-id": {"nsbc", "tenant_id"},
	"nsbc-tls-verify": {"nsbc", "tls_verify"},
	"asr":            {"providers", "asr_driver"},
	"asr-addr":       {"providers", "asr_addr"},
	"llm":            {"providers", "llm_driver"},
	"llm-addr":       {"providers", "llm_addr"},
	"llm-model":      {"providers", "llm_model"},
	"llm-api-key":    {"providers", "llm_api_key"},
	"tts":            {"providers", "tts_driver"},
	"tts-addr":       {"providers", "tts_addr"},
	"barge-in-rms":   {"call", "barge_in_rms"},
	"asr-dump-dir":   {"call", "asr_dump_dir"},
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
			fmt.Fprintf(os.Stderr, "[config] %s.%s=%q 不适用于 -%s: %v\n", sk[0], sk[1], v, name, err)
			continue
		}
		fl.DefValue = v
	}
}

// locateINI — 在 flag.Parse 之前定位 config.ini 路径。
// 优先级: -config/-config= 命令行显式指定 > AGENT_CONFIG_INI env >
//
//	exe 同目录 config.ini > cwd config.ini
func locateINI() string {
	// 1) 命令行 -config 显式指定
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
	// 2) AGENT_CONFIG_INI env
	if v := os.Getenv("AGENT_CONFIG_INI"); v != "" {
		return v
	}
	// 3) exe 同目录 config.ini
	if exe, err := os.Executable(); err == nil {
		candidate := filepathJoin(filepathDir(exe), "config.ini")
		if fileExists(candidate) {
			return candidate
		}
	}
	// 4) cwd config.ini
	if fileExists("config.ini") {
		return "config.ini"
	}
	return ""
}

// 小型路径工具，避免在 main.go 之外再引 path/filepath（保持本包自洽）
func filepathDir(p string) string {
	for i := len(p) - 1; i >= 0; i-- {
		if p[i] == '/' || p[i] == '\\' {
			return p[:i]
		}
	}
	return "."
}

func filepathJoin(parts ...string) string {
	if len(parts) == 0 {
		return ""
	}
	out := parts[0]
	for _, p := range parts[1:] {
		if p == "" {
			continue
		}
		if out == "" || out[len(out)-1] == '/' || out[len(out)-1] == '\\' {
			out += p
		} else {
			out += "/" + p
		}
	}
	return out
}

func fileExists(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}
