// 音频格式换算。
//
// 三处采样率各不相同，任何一个错位都会让 ASR 出乱码或让对端听到"快放/慢放"：
//   NSBC 入口 : PCM16 LE 8 kHz 单声道（ai-get-rx / ws/ai-media 固定契约）
//   omni 入口 : f32 16 kHz 单声道（APM 是 Whisper 结构，n_mel=80）
//   omni 出口 : 24 kHz WAV（Token2Wav upsample 后，prompt_cache.up_rate=2）
//   NSBC 出口 : PCM16 LE 8 kHz 单声道（ai-send-tx format=1）

use anyhow::{bail, Context, Result};
use std::io::Cursor;

pub const NSBC_RATE: u32 = 8000;
pub const OMNI_RATE: u32 = 16000;
pub const TTS_RATE: u32 = 24000;

/// PCM16 LE 8 kHz → f32 16 kHz。
///
/// 倍频用相邻样本线性插值，与 Go 侧 `Upsample8kTo16kFloat32` 行为一致：
/// 直接复制样本会在 8 kHz 折叠频率上产生镜像，实测对 ASR 有轻微影响。
pub fn pcm16le_8k_to_f32_16k(pcm: &[u8]) -> Vec<f32> {
    let n = pcm.len() / 2;
    if n == 0 {
        return Vec::new();
    }
    let sample = |i: usize| i16::from_le_bytes([pcm[2 * i], pcm[2 * i + 1]]) as f32 / 32768.0;

    let mut out = Vec::with_capacity(n * 2);
    let mut prev = sample(0);
    out.push(prev);
    for i in 1..n {
        let s = sample(i);
        out.push((prev + s) * 0.5);
        out.push(s);
        prev = s;
    }
    // 尾部补一个样本，保证严格 2 倍长度（下游按 40 ms/640 B 分帧，长度必须可整除）
    out.push(prev);
    out
}

/// 任意采样率单声道 f32 → 目标采样率，线性重采样。
pub fn resample_any(samples: &[f32], src_rate: u32, dst_rate: u32) -> Vec<f32> {
    if src_rate == dst_rate || src_rate == 0 || samples.is_empty() {
        return samples.to_vec();
    }
    let ratio = dst_rate as f64 / src_rate as f64;
    let out_len = ((samples.len() as f64) * ratio).round() as usize;
    let mut out = Vec::with_capacity(out_len);
    for i in 0..out_len {
        let pos = i as f64 / ratio;
        let idx = pos.floor() as usize;
        let frac = (pos - idx as f64) as f32;
        let a = samples.get(idx).copied().unwrap_or(0.0);
        let b = samples.get(idx + 1).copied().unwrap_or(a);
        out.push(a + (b - a) * frac);
    }
    out
}

/// 任意采样率单声道 f32 → 16 kHz。
///
/// 仅供离线调试（`turn-wav`）使用；实时链路走 `pcm16le_8k_to_f32_16k`。
pub fn resample_to_16k(samples: &[f32], src_rate: u32) -> Vec<f32> {
    resample_any(samples, src_rate, OMNI_RATE)
}

/// 任意采样率单声道 f32 → 8 kHz。
pub fn resample_to_8k(samples: &[f32], src_rate: u32) -> Vec<f32> {
    resample_any(samples, src_rate, NSBC_RATE)
}

/// f32 → PCM16 LE。
pub fn f32_to_pcm16le(samples: &[f32]) -> Vec<u8> {
    let mut out = Vec::with_capacity(samples.len() * 2);
    for s in samples {
        let v = (s.clamp(-1.0, 1.0) * 32767.0).round() as i16;
        out.extend_from_slice(&v.to_le_bytes());
    }
    out
}

/// PCM16 LE → f32。
pub fn pcm16le_to_f32(pcm: &[u8]) -> Vec<f32> {
    pcm.chunks_exact(2)
        .map(|c| i16::from_le_bytes([c[0], c[1]]) as f32 / 32768.0)
        .collect()
}

/// 解析 WAV（任意采样率，取单声道）→ f32 16 kHz，供 omni prefill 使用。
pub fn wav_to_f32_16k(wav: &[u8]) -> Result<Vec<f32>> {
    let mut r = hound::WavReader::new(Cursor::new(wav)).context("WAV 头解析失败")?;
    let spec = r.spec();
    if spec.channels != 1 {
        bail!("只支持单声道 WAV，当前 {} 声道", spec.channels);
    }
    let samples: Vec<f32> = match spec.sample_format {
        hound::SampleFormat::Int => {
            let max = (1i64 << (spec.bits_per_sample - 1)) as f32;
            r.samples::<i32>()
                .map(|s| s.map(|v| v as f32 / max))
                .collect::<std::result::Result<Vec<_>, _>>()
                .context("WAV 采样读取失败")?
        }
        hound::SampleFormat::Float => r
            .samples::<f32>()
            .collect::<std::result::Result<Vec<_>, _>>()
            .context("WAV 采样读取失败")?,
    };
    Ok(resample_to_16k(&samples, spec.sample_rate))
}

/// omni 输出的 24 kHz WAV → PCM16 LE 8 kHz（给 `ai-send-tx`）。
/// 实时链路走 omni.rs 的 SSE 累积路径，此处保留给离线工具与单测。
#[allow(dead_code)]
pub fn wav_to_pcm16le_8k(wav: &[u8]) -> Result<Vec<u8>> {
    let mut r = hound::WavReader::new(Cursor::new(wav)).context("TTS WAV 解析失败")?;
    let spec = r.spec();
    if spec.channels != 1 {
        bail!("TTS 输出应为单声道，当前 {} 声道", spec.channels);
    }
    let samples: Vec<f32> = match spec.sample_format {
        hound::SampleFormat::Int => {
            let max = (1i64 << (spec.bits_per_sample - 1)) as f32;
            r.samples::<i32>()
                .map(|s| s.map(|v| v as f32 / max))
                .collect::<std::result::Result<Vec<_>, _>>()
                .context("TTS WAV 采样读取失败")?
        }
        hound::SampleFormat::Float => r
            .samples::<f32>()
            .collect::<std::result::Result<Vec<_>, _>>()
            .context("TTS WAV 采样读取失败")?,
    };
    Ok(f32_to_pcm16le(&resample_to_8k(&samples, spec.sample_rate)))
}

/// f32 单声道 → WAV 字节（16-bit），用于落盘调试。
pub fn f32_to_wav(samples: &[f32], rate: u32) -> Result<Vec<u8>> {
    let spec = hound::WavSpec {
        channels: 1,
        sample_rate: rate,
        bits_per_sample: 16,
        sample_format: hound::SampleFormat::Int,
    };
    let mut buf = Cursor::new(Vec::new());
    {
        let mut w = hound::WavWriter::new(&mut buf, spec)?;
        for s in samples {
            w.write_sample((s.clamp(-1.0, 1.0) * 32767.0).round() as i16)?;
        }
        w.finalize()?;
    }
    Ok(buf.into_inner())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn upsample_doubles_length() {
        let pcm: Vec<i16> = (0..800).map(|i| (i * 40) as i16).collect();
        let mut bytes = Vec::new();
        for s in &pcm {
            bytes.extend_from_slice(&s.to_le_bytes());
        }
        let f = pcm16le_8k_to_f32_16k(&bytes);
        assert_eq!(f.len(), 1600);
        // 第二个点是首尾均值
        let a = pcm[0] as f32 / 32768.0;
        let b = pcm[1] as f32 / 32768.0;
        assert!((f[1] - (a + b) * 0.5).abs() < 1e-6);
    }

    #[test]
    fn resample_24k_to_8k_thirds() {
        let sine: Vec<f32> = (0..2400).map(|i| (i as f32 * 0.05).sin() * 0.5).collect();
        let out = resample_to_8k(&sine, TTS_RATE);
        assert!((out.len() as i64 - 800).abs() <= 1);
    }

    #[test]
    fn pcm_roundtrip() {
        let src: Vec<f32> = vec![0.0, 0.5, -0.5, 0.999];
        let bytes = f32_to_pcm16le(&src);
        let back = pcm16le_to_f32(&bytes);
        for (a, b) in src.iter().zip(back.iter()) {
            assert!((a - b).abs() < 1e-3);
        }
    }

    #[test]
    fn wav_roundtrip_16k() {
        let src: Vec<f32> = (0..1600).map(|i| (i as f32 * 0.01).sin() * 0.3).collect();
        let wav = f32_to_wav(&src, OMNI_RATE).unwrap();
        let back = wav_to_f32_16k(&wav).unwrap();
        assert_eq!(back.len(), src.len());
        assert!((back[10] - src[10]).abs() < 1e-3);
    }

    #[test]
    fn wav_24k_to_pcm8k() {
        let src: Vec<f32> = (0..2400).map(|i| (i as f32 * 0.01).sin() * 0.3).collect();
        let wav = f32_to_wav(&src, TTS_RATE).unwrap();
        let pcm = wav_to_pcm16le_8k(&wav).unwrap();
        assert_eq!(pcm.len() / 2, 800);
    }
}
