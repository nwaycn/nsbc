// config.ini 极简解析（与 Go 侧 ai_agent_cpm/config.go 同一套语法）
//
//   [section]
//   key = value
//
// 规则：
//   - 注释必须独占一行（以 # 或 ; 开头），值里不解析行内注释
//   - 值两侧的引号会被去掉；空值等同「未配置」，交给内置默认值
//   - 文件不存在不报错（loaded=false），全部走默认值

use anyhow::{Context, Result};
use std::collections::HashMap;
use std::path::{Path, PathBuf};

#[derive(Debug, Default)]
pub struct Ini {
    pub path: PathBuf,
    pub loaded: bool,
    vals: HashMap<String, String>,
}

impl Ini {
    pub fn load(path: &Path) -> Result<Self> {
        let mut ini = Ini {
            path: path.to_path_buf(),
            loaded: false,
            vals: HashMap::new(),
        };
        let text = match std::fs::read_to_string(path) {
            Ok(t) => t,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(ini),
            Err(e) => return Err(e).with_context(|| format!("读配置 {}", path.display())),
        };
        ini.loaded = true;

        let mut section = String::new();
        for raw in text.lines() {
            let line = raw.trim();
            if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
                continue;
            }
            if let Some(rest) = line.strip_prefix('[').and_then(|s| s.strip_suffix(']')) {
                section = rest.trim().to_ascii_lowercase();
                continue;
            }
            let Some((k, v)) = line.split_once('=') else {
                continue;
            };
            let key = format!("{}.{}", section, k.trim().to_ascii_lowercase());
            let val = v
                .trim()
                .trim_matches(|c| c == '"' || c == '\'')
                .trim()
                .to_string();
            if !val.is_empty() {
                ini.vals.insert(key, val);
            }
        }
        Ok(ini)
    }

    pub fn len(&self) -> usize {
        self.vals.len()
    }

    /// 取字符串；空值视为未配置（load 阶段已过滤）
    pub fn s(&self, section: &str, key: &str) -> Option<&str> {
        self.vals
            .get(&format!("{}.{}", section, key))
            .map(String::as_str)
    }

    pub fn path(&self, section: &str, key: &str) -> Option<PathBuf> {
        self.s(section, key).map(PathBuf::from)
    }

    pub fn i32(&self, section: &str, key: &str) -> Option<i32> {
        self.s(section, key)?.parse().ok()
    }

    pub fn u32(&self, section: &str, key: &str) -> Option<u32> {
        self.s(section, key)?.parse().ok()
    }
}
