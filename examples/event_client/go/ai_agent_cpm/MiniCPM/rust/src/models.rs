// 模型目录自检：对齐 llama.cpp-omni 的目录约定，逐个核对 arch。
//
// 约定来自 llama.cpp-omni README 的 "Model Files" 一节：
//   <root>/MiniCPM-o-4_5-Q4_K_M.gguf
//   <root>/audio/MiniCPM-o-4_5-audio-F16.gguf
//   <root>/tts/MiniCPM-o-4_5-tts-F16.gguf
//   <root>/tts/MiniCPM-o-4_5-projector-F16.gguf
//   <root>/token2wav-gguf/{encoder,flow_matching,flow_extra,hifigan2,prompt_cache}.gguf
// 目录名或文件名错一个字符，`llama-omni-cli -m` 的自动探测就会失败。

use crate::gguf;
use anyhow::Result;
use std::path::{Path, PathBuf};

pub struct ModelFile {
    /// 展示用名称
    pub label: &'static str,
    /// 相对 root 的路径
    pub rel: &'static str,
    /// 期望的 general.architecture；None 表示不校验
    pub expect_arch: Option<&'static str>,
    /// 缺了是否致命
    pub required: bool,
}

pub const LAYOUT: &[ModelFile] = &[
    ModelFile {
        label: "LLM 主权重",
        rel: "MiniCPM-o-4_5-Q4_K_M.gguf",
        expect_arch: Some("qwen3"),
        required: true,
    },
    ModelFile {
        label: "音频编码器 APM",
        rel: "audio/MiniCPM-o-4_5-audio-F16.gguf",
        expect_arch: Some("whisper"),
        required: true,
    },
    ModelFile {
        label: "TTS 主模型",
        rel: "tts/MiniCPM-o-4_5-tts-F16.gguf",
        expect_arch: Some("llama"),
        required: true,
    },
    ModelFile {
        label: "TTS 语义投影",
        rel: "tts/MiniCPM-o-4_5-projector-F16.gguf",
        expect_arch: Some("projector"),
        required: true,
    },
    ModelFile {
        label: "Token2Wav 编码器",
        rel: "token2wav-gguf/encoder.gguf",
        expect_arch: Some("upsample_encoder_v2"),
        required: true,
    },
    ModelFile {
        label: "Token2Wav flow",
        rel: "token2wav-gguf/flow_matching.gguf",
        expect_arch: Some("flow_matching"),
        required: true,
    },
    ModelFile {
        label: "Token2Wav flow 附加",
        rel: "token2wav-gguf/flow_extra.gguf",
        expect_arch: Some("flow_extra"),
        required: true,
    },
    ModelFile {
        label: "Token2Wav HiFiGAN",
        rel: "token2wav-gguf/hifigan2.gguf",
        expect_arch: Some("hifigan2"),
        required: true,
    },
    ModelFile {
        label: "Token2Wav prompt cache",
        rel: "token2wav-gguf/prompt_cache.gguf",
        expect_arch: None,
        required: true,
    },
];

pub struct Row {
    pub label: &'static str,
    pub path: PathBuf,
    pub exists: bool,
    pub size_mb: f64,
    pub actual_arch: Option<String>,
    pub expect_arch: Option<&'static str>,
    pub ok: bool,
    pub note: String,
}

pub struct Report {
    pub root: PathBuf,
    pub rows: Vec<Row>,
}

impl Report {
    pub fn all_ok(&self) -> bool {
        self.rows.iter().all(|r| r.ok)
    }
}

pub fn check(root: &Path) -> Report {
    let mut rows = Vec::with_capacity(LAYOUT.len());
    for m in LAYOUT {
        let path = root.join(m.rel);
        if !path.exists() {
            rows.push(Row {
                label: m.label,
                path,
                exists: false,
                size_mb: 0.0,
                actual_arch: None,
                expect_arch: m.expect_arch,
                ok: false,
                note: if m.required {
                    "缺失".into()
                } else {
                    "可选，缺失".into()
                },
            });
            continue;
        }
        match gguf::probe(&path) {
            Ok(info) => {
                let arch = info.arch().to_string();
                let ok = m.expect_arch.map(|e| e == arch).unwrap_or(true);
                let note = if ok {
                    String::new()
                } else {
                    format!("arch 期望 {}", m.expect_arch.unwrap_or("-"))
                };
                rows.push(Row {
                    label: m.label,
                    path,
                    exists: true,
                    size_mb: info.size_mb(),
                    actual_arch: Some(arch),
                    expect_arch: m.expect_arch,
                    ok,
                    note,
                });
            }
            Err(e) => rows.push(Row {
                label: m.label,
                path,
                exists: true,
                size_mb: 0.0,
                actual_arch: None,
                expect_arch: m.expect_arch,
                ok: false,
                note: format!("解析失败: {e}"),
            }),
        }
    }
    Report {
        root: root.to_path_buf(),
        rows,
    }
}

/// 用自检通过的目录拼出 llama-omni-server 需要的路径参数。
pub struct EnginePaths {
    pub llm: PathBuf,
    pub audio: PathBuf,
    pub tts: PathBuf,
    pub projector: PathBuf,
    pub token2wav_dir: PathBuf,
}

impl EnginePaths {
    pub fn from_root(root: &Path) -> Result<Self> {
        let llm = root.join("MiniCPM-o-4_5-Q4_K_M.gguf");
        let audio = root.join("audio/MiniCPM-o-4_5-audio-F16.gguf");
        let tts = root.join("tts/MiniCPM-o-4_5-tts-F16.gguf");
        let projector = root.join("tts/MiniCPM-o-4_5-projector-F16.gguf");
        let token2wav_dir = root.join("token2wav-gguf");
        for p in [&llm, &audio, &tts, &projector, &token2wav_dir] {
            if !p.exists() {
                anyhow::bail!(
                    "缺少引擎输入: {}（先跑 `check` 子命令看完整清单）",
                    p.display()
                );
            }
        }
        Ok(Self {
            llm,
            audio,
            tts,
            projector,
            token2wav_dir,
        })
    }
}

/// 校验路径可以安全地作为进程参数（Windows 下空格/中文都会让 Command 拼串出问题，
/// 这里只做提示，实际传参用 OsStr 不受影响）。
pub fn warn_non_ascii(root: &Path) -> Option<String> {
    let s = root.to_string_lossy();
    if !s.is_ascii() {
        Some(format!(
            "模型路径含非 ASCII 字符，个别 C++ 工具可能打不开: {s}"
        ))
    } else if s.contains(' ') {
        Some(format!("模型路径含空格，建议移到无空格目录: {s}"))
    } else {
        None
    }
}
