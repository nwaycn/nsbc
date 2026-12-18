# IVR 一键配置脚本（Windows PowerShell 5.1）
#
# 作用：
#   1) 登录 nsbc-web（验证码交互一次）
#   2) 创建/更新 IVR 菜单 main_menu（主菜单 + 销售/技术支持/总机三个子菜单 + 转分机）
#   3) 推送 reload 到 nsbcd（ivr 菜单生效）
#   4) 创建/更新拨号规则：^3000$ → target=local:ivr，app_chain=[{"app":"ivr","data":"main_menu"}]
#   5) 推送 dialplan reload
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File scripts\ivr_provision.ps1
#   powershell -ExecutionPolicy Bypass -File scripts\ivr_provision.ps1 -BaseUrl https://10.0.0.80/api/v1 -User admin
#
# 前置：
#   - nsbcd 工作目录下存在 prompts/ivr/*.wav（scripts\gen_ivr_prompts.ps1 生成）
#   - 分机 1001/1002/2001/2002/1008/1000 已注册（按需改下面的 $ext* 变量）

param(
    [string]$BaseUrl  = "https://nsbc.opensips.net.cn/api/v1",
    [string]$User     = "admin",
    [string]$Password = "",
    [string]$MenuName = "main_menu",
    [string]$RuleNumber = "3000",
    [int]$TenantId    = 1,
    [string]$ExtSales1 = "1001",
    [string]$ExtSales2 = "1002",
    [string]$ExtSupport1 = "2001",
    [string]$ExtSupport2 = "2002",
    [string]$ExtOper = "1008",
    [string]$ExtFront = "1000"
)

$ErrorActionPreference = "Stop"
[System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12

if ([string]::IsNullOrWhiteSpace($Password)) {
    $sec = Read-Host -AsSecureString "请输入 $User 的密码"
    $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec)
    try { $Password = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) }
    finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
}

function Invoke-Api {
    param(
        [string]$Method,
        [string]$Path,
        $Body = $null,
        [string]$Token = ""
    )
    $headers = @{ "Accept" = "application/json" }
    if ($Token) { $headers["Authorization"] = "Bearer $Token" }
    $args = @{ Method = $Method; Uri = "$BaseUrl$Path"; Headers = $headers; UseBasicParsing = $true }
    if ($null -ne $Body) {
        $args["ContentType"] = "application/json"
        $args["Body"] = ($Body | ConvertTo-Json -Depth 10 -Compress)
    }
    try {
        return Invoke-RestMethod @args
    } catch [System.Net.WebException] {
        $resp = $_.Exception.Response
        if ($resp) {
            $sr = New-Object System.IO.StreamReader($resp.GetResponseStream())
            $txt = $sr.ReadToEnd()
            throw "HTTP $([int]$resp.StatusCode) $Path : $txt"
        }
        throw
    }
}

# ---------- 1. 登录（验证码）----------
$cap = Invoke-Api -Method GET -Path "/auth/captcha"
$svgPath = Join-Path $env:TEMP ("nsbc_captcha_" + $cap.captcha_id + ".svg")
[System.IO.File]::WriteAllText($svgPath, $cap.svg)
Write-Host "验证码图片已保存并打开：$svgPath"
Start-Process $svgPath
$code = Read-Host "请输入验证码"

$login = Invoke-Api -Method POST -Path "/auth/login" -Body @{
    username = $User; password = $Password
    captcha_id = $cap.captcha_id; captcha_code = $code
}
$token = $login.access_token
if (-not $token) { throw "登录失败：$($login | ConvertTo-Json -Compress)" }
Write-Host "[ok] 登录成功（access_token 15 分钟有效）"

# ---------- 2. IVR 菜单树（与 prompts/ivr/*.wav 对应）----------
$nodes = @(
    @{
        name = "main"; prompt = "ivr/welcome.wav"
        initial_timeout_s = 5; interdigit_timeout_s = 3; max_retries = 2
        choices = @(
            @{ key = "1"; act = "submenu";  arg = "sales" },
            @{ key = "2"; act = "submenu";  arg = "support" },
            @{ key = "3"; act = "submenu";  arg = "operator" },
            @{ key = "0"; act = "transfer"; arg = $ExtFront },
            @{ key = "9"; act = "play";     arg = "ivr/goodbye.wav" },
            @{ key = "*"; act = "submenu";  arg = "main" }
        )
        timeout_action = @{ act = "play"; arg = "ivr/timeout.wav" }
        invalid_action = @{ act = "play"; arg = "ivr/invalid.wav" }
    },
    @{
        name = "sales"; prompt = "ivr/menu_sales.wav"
        initial_timeout_s = 5; interdigit_timeout_s = 3; max_retries = 2
        choices = @(
            @{ key = "1"; act = "transfer"; arg = $ExtSales1 },
            @{ key = "2"; act = "transfer"; arg = $ExtSales2 },
            @{ key = "0"; act = "submenu";  arg = "main" }
        )
        timeout_action = @{ act = "play"; arg = "ivr/timeout.wav" }
        invalid_action = @{ act = "play"; arg = "ivr/invalid.wav" }
    },
    @{
        name = "support"; prompt = "ivr/menu_support.wav"
        initial_timeout_s = 5; interdigit_timeout_s = 3; max_retries = 2
        choices = @(
            @{ key = "1"; act = "transfer"; arg = $ExtSupport1 },
            @{ key = "2"; act = "transfer"; arg = $ExtSupport2 },
            @{ key = "0"; act = "submenu";  arg = "main" }
        )
        timeout_action = @{ act = "play"; arg = "ivr/timeout.wav" }
        invalid_action = @{ act = "play"; arg = "ivr/invalid.wav" }
    },
    @{
        name = "operator"; prompt = "ivr/menu_operator.wav"
        initial_timeout_s = 5; interdigit_timeout_s = 3; max_retries = 2
        choices = @(
            @{ key = "1"; act = "transfer"; arg = $ExtOper },
            @{ key = "2"; act = "transfer"; arg = $ExtFront },
            @{ key = "0"; act = "submenu";  arg = "main" }
        )
        timeout_action = @{ act = "play"; arg = "ivr/timeout.wav" }
        invalid_action = @{ act = "play"; arg = "ivr/invalid.wav" }
    }
)
$nodesJson = $nodes | ConvertTo-Json -Depth 10 -Compress

$existing = Invoke-Api -Method GET -Path "/ivr-menus?keyword=$MenuName" -Token $token
$row = @($existing.items) | Where-Object { $_.name -eq $MenuName } | Select-Object -First 1
if ($row) {
    Invoke-Api -Method PUT -Path ("/ivr-menus/" + $row.id) -Token $token -Body @{
        enabled = $true; entry_node = "main"; nodes_json = $nodesJson
        description = "IVR 示例：主菜单 + 销售/技术支持/总机子菜单 + 转分机"
    } | Out-Null
    Write-Host "[ok] 已更新 IVR 菜单 $MenuName (id=$($row.id), nodes=$($nodes.Count))"
} else {
    $created = Invoke-Api -Method POST -Path "/ivr-menus" -Token $token -Body @{
        tenant_id = $TenantId; name = $MenuName; enabled = $true
        entry_node = "main"; nodes_json = $nodesJson
        description = "IVR 示例：主菜单 + 销售/技术支持/总机子菜单 + 转分机"
    }
    Write-Host "[ok] 已创建 IVR 菜单 $MenuName (id=$($created.id), nodes=$($nodes.Count))"
}
$rl = Invoke-Api -Method POST -Path "/ivr-menus/reload" -Token $token
Write-Host "[ok] IVR reload → core: $($rl | ConvertTo-Json -Compress)"

# ---------- 3. 拨号规则：3000 → 本地 IVR ----------
$appChain = '[{"app":"ivr","data":"' + $MenuName + '"}]'
$ruleBody = @{
    tenant_id = $TenantId
    name = "IVR-$MenuName-$RuleNumber"
    profile_name = "internal"
    src_ip_cidr = "0.0.0.0/0"
    match_expr = "^$RuleNumber$"
    caller_match = ""
    prio = 1
    strip = 0
    target = "local:ivr"
    action_json = "{}"
    app_chain = $appChain
    enabled = $true
    description = "IVR 入口：$RuleNumber → $MenuName（target=local:ivr：183 早期媒体放提示音，选键转分机时才接 B 腿/200 OK）"
}
$rules = Invoke-Api -Method GET -Path "/dialplan-rules?keyword=$RuleNumber" -Token $token
$r = @($rules.items) | Where-Object { $_.name -eq $ruleBody.name } | Select-Object -First 1
if ($r) {
    Invoke-Api -Method PUT -Path ("/dialplan-rules/" + $r.id) -Token $token -Body $ruleBody | Out-Null
    Write-Host "[ok] 已更新拨号规则 $($ruleBody.name) (id=$($r.id))"
} else {
    $cr = Invoke-Api -Method POST -Path "/dialplan-rules" -Token $token -Body $ruleBody
    Write-Host "[ok] 已创建拨号规则 $($ruleBody.name) (id=$($cr.id))"
}
$dr = Invoke-Api -Method POST -Path "/dialplan-rules/reload" -Token $token
Write-Host "[ok] dialplan reload → core: $($dr | ConvertTo-Json -Compress)"

Write-Host ""
Write-Host "完成。测试：内部分机拨打 $RuleNumber → 听欢迎语 → 按 1/2/3 进子菜单 → 按键转分机。"
Write-Host "提示：prompts/ivr/*.wav 必须已在 nsbcd 工作目录的 prompts/ivr/ 下（IVR 用相对路径解析）。"
