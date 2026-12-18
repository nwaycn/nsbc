# 生成 IVR 中文提示音（8kHz / mono / 16bit PCM WAV，nsbcd playback 引擎直接可播）
#
# 用法（Windows PowerShell 5.1）：
#   powershell -ExecutionPolicy Bypass -File scripts\gen_ivr_prompts.ps1
#   可选：-OutDir D:\sounds\ivr   自定义输出目录
#   可选：-Voice  "Microsoft Huihui Desktop"  默认中文女声（系统自带）
#
# 说明：
#   - 使用 Windows SAPI 离线合成，不依赖网络/Node/Python；
#   - 若本机存在 ffmpeg，会做一次 loudnorm 归一化（-18 LUFS），听感更统一；
#   - 生成后把整个目录拷到 nsbcd 工作目录的 prompts/ivr/ 下即可
#     （IVR 节点里 prompt 填 "ivr/welcome.wav" 这类相对路径）。

param(
    [string]$OutDir = "",
    [string]$Voice  = "Microsoft Huihui Desktop"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $root "prompts\ivr"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# ---- 提示音文案（改这里重新生成即可，文案与示例 IVR 菜单一一对应）----
$prompts = @(
    @{ file = "welcome.wav";         text = "您好，欢迎致电宁卫通信。业务咨询请按一，技术支持请按二，转接总机请按三，重听请按星号。" },
    @{ file = "menu_sales.wav";      text = "业务咨询。销售一部请按一，销售二部请按二，返回主菜单请按零。" },
    @{ file = "menu_support.wav";    text = "技术支持。一线支持请按一，二线支持请按二，返回主菜单请按零。" },
    @{ file = "menu_operator.wav";   text = "总机服务。查号请按一，转前台请按二，返回主菜单请按零。" },
    @{ file = "invalid.wav";         text = "输入有误，请重新输入。" },
    @{ file = "timeout.wav";         text = "未检测到您的输入，请重新输入。" },
    @{ file = "transferring.wav";    text = "正在为您转接，请稍候。" },
    @{ file = "goodbye.wav";         text = "感谢您的来电，再见。" }
)

Add-Type -AssemblyName System.Speech

$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
$installed = @($synth.GetInstalledVoices() | Where-Object { $_.Enabled } | ForEach-Object { $_.VoiceInfo.Name })
if ($installed -notcontains $Voice) {
    Write-Warning "未找到语音 '$Voice'，可用：$($installed -join ', ')；回退到系统默认语音"
} else {
    $synth.SelectVoice($Voice)
}
$synth.Rate   = 0
$synth.Volume = 100

# SAPI 直接输出 8k/mono/16bit PCM，避免后处理重采样
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(
    8000,
    [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen,
    [System.Speech.AudioFormat.AudioChannel]::Mono)

$ffmpeg = (Get-Command ffmpeg -ErrorAction SilentlyContinue)
foreach ($p in $prompts) {
    $raw = Join-Path $OutDir ("_raw_" + $p.file)
    $dst = Join-Path $OutDir $p.file
    $synth.SetOutputToWaveFile($raw, $fmt)
    $synth.Speak($p.text)
    $synth.SetOutputToNull()

    if ($ffmpeg) {
        & $ffmpeg.Source -y -loglevel error -i $raw `
            -af "highpass=f=120,loudnorm=I=-18:TP=-2:LRA=7" `
            -ar 8000 -ac 1 -c:a pcm_s16le $dst
        Remove-Item $raw -Force
    } else {
        Move-Item -Force $raw $dst
    }
    Write-Host ("[ok] {0}  {1}" -f $p.file, $p.text)
}

$synth.Dispose()
Write-Host ""
Write-Host "输出目录: $OutDir"
Write-Host "部署: 把该目录内容拷到 nsbcd 工作目录的 prompts/ivr/ 下（节点 prompt 填 ivr/xxx.wav）"
