// GGUF 头部解析（只读 metadata，不碰张量）。
//
// 用途：在 Windows 上没有 llama.cpp 工具链时，也能确认每个 .gguf 到底是什么模块。
// 只关心少量关键字段，其余 KV 一律 skip —— 主权重的 tokenizer 词表有 15 万个字符串，
// 全量读进来会吃掉几百 MB 内存。

use anyhow::{bail, Context, Result};
use std::collections::BTreeMap;
use std::fs::File;
use std::io::{BufReader, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

/// GGUF 里我们关心的字段（其余全部跳过）。
const WANTED: &[&str] = &[
    "general.architecture",
    "general.name",
    "general.size_label",
    "general.description",
    "general.type",
    "mtmd.prompt_cache.chunk_total",
    "mtmd.prompt_cache.chunk_main",
    "mtmd.prompt_cache.up_rate",
];

#[derive(Debug, Clone)]
#[allow(dead_code)]
pub struct GgufInfo {
    pub path: PathBuf,
    pub version: u32,
    pub tensors: u64,
    pub kv: BTreeMap<String, String>,
}

impl GgufInfo {
    pub fn arch(&self) -> &str {
        self.kv
            .get("general.architecture")
            .map(String::as_str)
            .unwrap_or("<none>")
    }

    pub fn size_mb(&self) -> f64 {
        std::fs::metadata(&self.path)
            .map(|m| m.len() as f64 / 1048576.0)
            .unwrap_or(0.0)
    }
}

pub fn probe(path: &Path) -> Result<GgufInfo> {
    let f = File::open(path).with_context(|| format!("打开失败: {}", path.display()))?;
    let mut r = BufReader::new(f);

    let mut magic = [0u8; 4];
    r.read_exact(&mut magic)
        .with_context(|| format!("读取头部失败: {}", path.display()))?;
    if &magic != b"GGUF" {
        bail!("不是 GGUF 文件（magic={:?}）: {}", magic, path.display());
    }

    let version = read_u32(&mut r)?;
    let tensors = read_u64(&mut r)?;
    let kv_count = read_u64(&mut r)?;

    let mut kv = BTreeMap::new();
    for _ in 0..kv_count {
        let key = read_string(&mut r)?;
        let vtype = read_u32(&mut r)?;
        if WANTED.contains(&key.as_str()) {
            let v = read_value_as_string(&mut r, vtype)?;
            kv.insert(key, v);
        } else {
            skip_value(&mut r, vtype)?;
        }
    }

    Ok(GgufInfo {
        path: path.to_path_buf(),
        version,
        tensors,
        kv,
    })
}

// ---------------------------------------------------------------------------
// 基础读取
// ---------------------------------------------------------------------------

fn read_u32<R: Read>(r: &mut R) -> Result<u32> {
    let mut b = [0u8; 4];
    r.read_exact(&mut b)?;
    Ok(u32::from_le_bytes(b))
}

fn read_u64<R: Read>(r: &mut R) -> Result<u64> {
    let mut b = [0u8; 8];
    r.read_exact(&mut b)?;
    Ok(u64::from_le_bytes(b))
}

fn read_string<R: Read>(r: &mut R) -> Result<String> {
    let len = read_u64(r)?;
    let mut buf = vec![0u8; len as usize];
    r.read_exact(&mut buf)?;
    Ok(String::from_utf8_lossy(&buf).into_owned())
}

/// GGUF 标量类型的字节数；数组/字符串返回 None。
fn scalar_size(t: u32) -> Option<usize> {
    match t {
        0 | 1 | 7 => Some(1),
        2 | 3 => Some(2),
        4 | 5 | 6 => Some(4),
        10 | 11 | 12 => Some(8),
        _ => None,
    }
}

fn skip_value<R: Read + Seek>(r: &mut R, t: u32) -> Result<()> {
    if let Some(sz) = scalar_size(t) {
        r.seek(SeekFrom::Current(sz as i64))?;
        return Ok(());
    }
    match t {
        8 => {
            let len = read_u64(r)?;
            r.seek(SeekFrom::Current(len as i64))?;
            Ok(())
        }
        9 => {
            let elem = read_u32(r)?;
            let n = read_u64(r)?;
            if elem == 8 {
                // 字符串数组只能逐个跳（每个长度前缀不同）
                for _ in 0..n {
                    let len = read_u64(r)?;
                    r.seek(SeekFrom::Current(len as i64))?;
                }
            } else if let Some(sz) = scalar_size(elem) {
                r.seek(SeekFrom::Current((n as i64) * (sz as i64)))?;
            } else {
                bail!("未知数组元素类型 {elem}");
            }
            Ok(())
        }
        other => bail!("未知 GGUF 值类型 {other}"),
    }
}

fn read_value_as_string<R: Read + Seek>(r: &mut R, t: u32) -> Result<String> {
    match t {
        8 => read_string(r),
        9 => {
            let elem = read_u32(r)?;
            let n = read_u64(r)?;
            if elem == 8 {
                for _ in 0..n {
                    let len = read_u64(r)?;
                    r.seek(SeekFrom::Current(len as i64))?;
                }
            } else if let Some(sz) = scalar_size(elem) {
                r.seek(SeekFrom::Current((n as i64) * (sz as i64)))?;
            }
            Ok(format!("<{n} items of type {elem}>"))
        }
        _ => {
            let sz = scalar_size(t).context("非法标量类型")?;
            let mut buf = vec![0u8; sz];
            r.read_exact(&mut buf)?;
            let s = match t {
                0 => buf[0].to_string(),
                1 => (buf[0] as i8).to_string(),
                2 => u16::from_le_bytes([buf[0], buf[1]]).to_string(),
                3 => i16::from_le_bytes([buf[0], buf[1]]).to_string(),
                4 => u32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]).to_string(),
                5 => i32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]).to_string(),
                6 => f32::from_le_bytes([buf[0], buf[1], buf[2], buf[3]]).to_string(),
                7 => (buf[0] != 0).to_string(),
                10 => u64::from_le_bytes(buf[..8].try_into()?).to_string(),
                11 => i64::from_le_bytes(buf[..8].try_into()?).to_string(),
                12 => f64::from_le_bytes(buf[..8].try_into()?).to_string(),
                _ => "<scalar>".to_string(),
            };
            Ok(s)
        }
    }
}
