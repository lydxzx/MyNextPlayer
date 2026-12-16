<#
.SYNOPSIS
    仓库卫生自检：扫描 git tracked 文件里的密钥 / token / 私钥 / 内网 IP / 本机绝对路径。

.DESCRIPTION
    2026-12-16 仓库由 private 转 public => 任何入库内容对所有人可见。本脚本把
    docs/REPO_POLICY.md §7「敏感内容检查」落成可执行文件，每轮收尾跑一次。

    输出（机器只读首行汇总）：
      HYGIENE|OK|files=<N>|hits=0
      HYGIENE|FAIL|hits=<K>|rules=<rule,rule>
    命中明细逐行：
      HYGIENE|HIT|rule=<rule>|file=<path>|line=<n>|match=<最多 60 字符>
    退出码：OK 0 / FAIL 1 / -SelfTest 失败 2。

    规则表：
      github-token   gh[pousr]_ 或 github_pat_ 后跟 20+ 位 token 字符（真凭据）
      token-literal  裸 ghp_ / github_pat_ 字样（防半截泄漏）
      private-key    -----BEGIN ... PRIVATE KEY-----
      aws-key        AKIA + 16 位大写字母数字
      lan-ip         192.168.x.x / 10.x.x.x / 172.16-31.x.x
      abs-path       用户目录路径：X:\Users\<name> / /home/<user>/ / /Users/<user>/
                     （通用工具链路径如 C:\vcpkg 不报；盘符根 C:\\ 不报）

    白名单（固定豁免，改这里要写理由）：
      - docs/REPO_POLICY.md              §7 的扫描命令本身含 ghp_ / github_pat_ 字样
      - scripts/check_repo_hygiene.ps1   本脚本自身：规则表字面量 + -SelfTest 负样本（各规则都豁免）
      - third_party/fontconfig/*         第三方配置自带的 /home/admin/... 构建路径（非凭据）

.EXAMPLE
    pwsh scripts\check_repo_hygiene.ps1
    pwsh scripts\check_repo_hygiene.ps1 -SelfTest
#>

param(
    [string]$Repo = '',
    [switch]$SelfTest
)

$Rules = @(
    [pscustomobject]@{
        Name      = 'github-token'
        Regex     = '(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}'
        Whitelist = @('scripts/check_repo_hygiene.ps1')
    },
    [pscustomobject]@{
        Name      = 'token-literal'
        Regex     = 'ghp_|github_pat_'
        Whitelist = @('docs/REPO_POLICY.md', 'scripts/check_repo_hygiene.ps1')
    },
    [pscustomobject]@{
        Name      = 'private-key'
        Regex     = '-----BEGIN [A-Z ]*PRIVATE KEY-----'
        Whitelist = @('scripts/check_repo_hygiene.ps1')
    },
    [pscustomobject]@{
        Name      = 'aws-key'
        Regex     = 'AKIA[0-9A-Z]{16}'
        Whitelist = @('scripts/check_repo_hygiene.ps1')
    },
    [pscustomobject]@{
        Name      = 'lan-ip'
        Regex     = '\b192\.168\.[0-9]{1,3}\.[0-9]{1,3}\b|\b10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\b|\b172\.(1[6-9]|2[0-9]|3[01])\.[0-9]{1,3}\.[0-9]{1,3}\b'
        Whitelist = @('scripts/check_repo_hygiene.ps1')
    },
    [pscustomobject]@{
        Name      = 'abs-path'
        Regex     = '[A-Za-z]:\\Users\\[A-Za-z0-9._-]+|/home/[A-Za-z0-9._-]+/|/Users/[A-Za-z0-9._-]+/'
        Whitelist = @('third_party/fontconfig/*', 'scripts/check_repo_hygiene.ps1')
    }
)

function Test-Whitelisted {
    param([string]$Path, [string]$RuleName)
    foreach ($r in $script:Rules) {
        if ($r.Name -ne $RuleName) { continue }
        foreach ($w in $r.Whitelist) {
            if ($Path -like $w) { return $true }
        }
    }
    return $false
}

function Test-BinaryBytes {
    param([byte[]]$Bytes)
    $n = [Math]::Min($Bytes.Length, 8192)
    for ($i = 0; $i -lt $n; $i++) { if ($Bytes[$i] -eq 0) { return $true } }
    return $false
}

# 对一段文本按规则表逐行匹配（-SelfTest 走这里；主流程也复用同一判定）
function Get-TextHits {
    param([string]$Path, [string]$Text)
    $out = New-Object System.Collections.Generic.List[object]
    $lines = $Text -split "`n"
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $ln = $lines[$i]
        foreach ($r in $script:Rules) {
            if (Test-Whitelisted $Path $r.Name) { continue }
            if ([regex]::IsMatch($ln, $r.Regex)) {
                $m = ([regex]::Match($ln, $r.Regex)).Value
                if ($m.Length -gt 60) { $m = $m.Substring(0, 60) + '...' }
                $out.Add([pscustomobject]@{ Rule = $r.Name; File = $Path; Line = ($i + 1); Match = $m })
            }
        }
    }
    return $out
}

function Invoke-Scan {
    param([string]$Root)
    $files = & git -C $Root ls-files
    if ($LASTEXITCODE -ne 0) { throw "git ls-files failed in $Root" }
    $hits = New-Object System.Collections.Generic.List[object]
    $scanned = 0
    foreach ($rel in $files) {
        $full = Join-Path $Root $rel
        if (-not (Test-Path -LiteralPath $full -PathType Leaf)) { continue }
        $bytes = [System.IO.File]::ReadAllBytes($full)
        if (Test-BinaryBytes $bytes) { continue }
        $text = [System.Text.Encoding]::UTF8.GetString($bytes)
        $scanned++
        foreach ($h in (Get-TextHits $rel $text)) { $hits.Add($h) }
    }
    return [pscustomobject]@{ Files = $scanned; Hits = $hits }
}

function Invoke-SelfTest {
    $bad = @(
        @{ Path = 'src/x.cpp'; Text = 'const char* k = "ghp_' + ('A' * 36) + '";' },
        @{ Path = 'src/x.cpp'; Text = 'token=github_pat_' + ('B' * 30) },
        @{ Path = 'docs/key.txt'; Text = '-----BEGIN RSA PRIVATE KEY-----' },
        @{ Path = 'config.ini'; Text = 'aws = AKIA' + 'ABCDEFGHIJKLMNOP' },
        @{ Path = 'scripts/x.sh'; Text = 'export URL=http://192.168.1.10:8080/x' },
        @{ Path = 'src/x.cpp'; Text = 'open("C:\Users\admin\out.txt")' },
        @{ Path = 'src/x.cpp'; Text = 'open("/home/admin/work/a.txt")' }
    )
    $good = @(
        @{ Path = 'docs/REPO_POLICY.md'; Text = "git grep -nE '(ghp_|github_pat_)'" },   # 白名单文件
        @{ Path = 'scripts/check_repo_hygiene.ps1'; Text = "'ghp_|github_pat_'" },       # 白名单文件
        @{ Path = 'third_party/fontconfig/etc/fonts/fonts.conf'; Text = '<cachedir>/home/admin/Documents/x</cachedir>' }, # 白名单路径
        @{ Path = 'scripts/setup_windows_deps.sh'; Text = 'cmd.exe /c "cd /d C:\ && C:\vcpkg\vcpkg.exe"' }, # 盘符根/通用工具链路径，不是路径泄漏
        @{ Path = 'src/x.cpp'; Text = 'int n = 0x10000000; // 无地址' }
    )

    $ok = $true
    foreach ($c in $bad) {
        $h = @(Get-TextHits $c.Path $c.Text)
        if ($h.Count -eq 0) { Write-Host "HYGIENE|SELFTEST|MISS|$($c.Path)|$($c.Text)"; $ok = $false }
    }
    foreach ($c in $good) {
        $h = @(Get-TextHits $c.Path $c.Text)
        if ($h.Count -gt 0) { Write-Host "HYGIENE|SELFTEST|FALSEPOS|$($c.Path)|$($h[0].Rule)"; $ok = $false }
    }
    if ($ok) { Write-Host 'HYGIENE|SELFTEST|OK'; return 0 }
    Write-Host 'HYGIENE|SELFTEST|FAIL'; return 2
}

if ($SelfTest) { exit (Invoke-SelfTest) }

if ([string]::IsNullOrWhiteSpace($Repo)) {
    $Repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
}
$res = Invoke-Scan $Repo
if ($res.Hits.Count -eq 0) {
    Write-Host "HYGIENE|OK|files=$($res.Files)|hits=0"
    exit 0
}
$rules = ($res.Hits | ForEach-Object { $_.Rule } | Sort-Object -Unique) -join ','
Write-Host "HYGIENE|FAIL|hits=$($res.Hits.Count)|rules=$rules"
foreach ($h in $res.Hits) {
    Write-Host "HYGIENE|HIT|rule=$($h.Rule)|file=$($h.File)|line=$($h.Line)|match=$($h.Match)"
}
exit 1