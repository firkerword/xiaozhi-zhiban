# 小智·智伴 一键工具启动器（Windows）
# 功能：检测可用的 Python 3.8+；若未安装，从华为云国内镜像自动下载并静默安装；
#       然后运行 tool.py 并把命令行参数原样传入。

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$script:Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$script:Mirror = 'https://mirrors.huaweicloud.com/python'
# 运行目录切到 TEMP，避免 PowerShell/子进程的工作目录锁住工具目录
try { Set-Location $env:TEMP } catch { }

function Get-CommandPath {
    param([string]$Name)
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $cmd) { return $null }
    $p = $null
    if ($cmd.PSObject.Properties['Path'] -and $cmd.Path) { $p = $cmd.Path }
    elseif ($cmd.PSObject.Properties['Source'] -and $cmd.Source) { $p = $cmd.Source }
    if ($p -and (Test-Path -LiteralPath $p)) { return $p }
    return $null
}

function Test-PythonCandidate {
    param([string]$Exe, [string[]]$Prefix)
    if (-not $Exe -or -not (Test-Path -LiteralPath $Exe)) { return $null }
    # 注意：PowerShell 5.1 向原生 exe 传参会剥离双引号，代码字符串内不要使用引号
    $code = 'import sys; print(sys.version_info[0], sys.version_info[1])'
    $out = $null
    try {
        if ($Prefix -and $Prefix.Count -gt 0) {
            $out = & $Exe $Prefix[0] '-c' $code 2>$null
        } else {
            $out = & $Exe '-c' $code 2>$null
        }
        if ($LASTEXITCODE -ne 0 -or -not $out) { return $null }
        $line = ($out | Select-Object -First 1).ToString().Trim()
        $parts = $line -split '\s+'
        if ($parts.Count -lt 2) { return $null }
        $major = [int]$parts[0]
        $minor = [int]$parts[1]
        if ($major -eq 3 -and $minor -ge 8) {
            return @{ Exe = $Exe; Prefix = $Prefix; Version = "$major.$minor" }
        }
    } catch {
        return $null
    }
    return $null
}

function Find-Python {
    $candidates = New-Object System.Collections.ArrayList

    $pyCmd = Get-CommandPath 'python'
    if ($pyCmd -and ($pyCmd -notmatch '\\Microsoft\\WindowsApps\\')) {
        [void]$candidates.Add(@{ Exe = $pyCmd; Prefix = @() })
    }
    $pyLauncher = Get-CommandPath 'py'
    if ($pyLauncher) {
        [void]$candidates.Add(@{ Exe = $pyLauncher; Prefix = @('-3') })
    }

    $searchDirs = New-Object System.Collections.ArrayList
    if ($env:LOCALAPPDATA) {
        $localPy = Join-Path $env:LOCALAPPDATA 'Programs\Python'
        if (Test-Path -LiteralPath $localPy) {
            Get-ChildItem -LiteralPath $localPy -ErrorAction SilentlyContinue |
                Where-Object { $_.PSIsContainer } |
                Sort-Object Name -Descending |
                ForEach-Object {
                    $exe = Join-Path $_.FullName 'python.exe'
                    if (Test-Path -LiteralPath $exe) { [void]$searchDirs.Add($exe) }
                }
        }
    }
    $bases = @()
    if ($env:ProgramFiles) { $bases += $env:ProgramFiles }
    if (${env:ProgramFiles(x86)}) { $bases += ${env:ProgramFiles(x86)} }
    $bases += 'C:\'
    $names = @('Python314', 'Python313', 'Python312', 'Python311', 'Python310', 'Python39', 'Python38')
    foreach ($base in $bases) {
        if (-not $base) { continue }
        foreach ($name in $names) {
            $exe = Join-Path (Join-Path $base $name) 'python.exe'
            if (Test-Path -LiteralPath $exe) { [void]$searchDirs.Add($exe) }
        }
    }
    foreach ($exe in $searchDirs) {
        [void]$candidates.Add(@{ Exe = $exe; Prefix = @() })
    }

    foreach ($c in $candidates) {
        $info = Test-PythonCandidate -Exe $c.Exe -Prefix $c.Prefix
        if ($info) { return $info }
    }
    return $null
}

function Install-PythonFromMirror {
    $os = [Environment]::OSVersion.Version
    $version = '3.12.10'
    if ($os.Major -lt 10) {
        # Windows 7 / 8.1 使用仍支持旧系统的 Python 3.8.10
        $version = '3.8.10'
    }
    $amd64 = $false
    try { $amd64 = [Environment]::Is64BitOperatingSystem } catch { $amd64 = ($env:PROCESSOR_ARCHITECTURE -eq 'AMD64') }
    if ($amd64) {
        $fileName = "python-$version-amd64.exe"
    } else {
        $fileName = "python-$version.exe"
    }
    $url = "$script:Mirror/$version/$fileName"
    $dest = Join-Path $env:TEMP $fileName

    Write-Host ""
    Write-Host "[一键工具] 未检测到可用的 Python 3.8+。"
    Write-Host "[一键工具] 将从华为云国内镜像自动下载并安装 Python $version ..."
    Write-Host "[一键工具] 下载地址: $url"
    Write-Host "[一键工具] 安装方式: 仅当前用户静默安装，无需管理员权限，请稍候（约 1-2 分钟）..."

    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    } catch { }

    $downloaded = $false
    for ($i = 1; $i -le 3; $i++) {
        try {
            if (Test-Path -LiteralPath $dest) { Remove-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue }
            $wc = New-Object System.Net.WebClient
            $wc.Headers.Add('User-Agent', 'xiaozhi-tool')
            $wc.DownloadFile($url, $dest)
            if ((Test-Path -LiteralPath $dest) -and ((Get-Item -LiteralPath $dest).Length -gt 10MB)) {
                $downloaded = $true
                break
            }
            Write-Host "[一键工具] 下载文件大小异常，准备重试 ($i/3)..."
        } catch {
            Write-Host "[一键工具] 下载失败 ($i/3): $($_.Exception.Message)"
            Start-Sleep -Seconds 2
        }
    }
    if (-not $downloaded) {
        throw "Python 安装包下载失败。请检查网络，或手动从国内镜像下载安装：$script:Mirror/"
    }

    $sizeMb = [math]::Round((Get-Item -LiteralPath $dest).Length / 1MB, 1)
    Write-Host "[一键工具] 下载完成（$sizeMb MB），正在静默安装 Python $version ..."
    $installArgs = '/quiet InstallAllUsers=0 PrependPath=1 Include_launcher=1 Include_test=0 Include_doc=0 Shortcuts=0 AssociateFiles=0'
    $proc = Start-Process -FilePath $dest -ArgumentList $installArgs -Wait -PassThru
    if ($proc -and $proc.ExitCode -ne $null -and $proc.ExitCode -ne 0) {
        throw "Python 安装程序返回错误码 $($proc.ExitCode)。可手动下载安装：$url"
    }
    Remove-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue
    Write-Host "[一键工具] Python $version 安装完成，正在启动一键工具..."
}

try {
    $py = Find-Python
    if (-not $py) {
        Install-PythonFromMirror
        for ($i = 0; $i -lt 10 -and -not $py; $i++) {
            $py = Find-Python
            if (-not $py) { Start-Sleep -Milliseconds 800 }
        }
        if (-not $py) {
            throw "Python 安装完成但未找到 python.exe，请重新打开 tool.bat，或手动安装：$script:Mirror/"
        }
    }

    $toolPy = Join-Path $script:Root 'tool.py'
    if (-not (Test-Path -LiteralPath $toolPy)) {
        throw "找不到 tool.py：$toolPy"
    }

    $launchArgs = @()
    if ($py.Prefix -and $py.Prefix.Count -gt 0) {
        foreach ($a in $py.Prefix) { $launchArgs += $a }
    }
    $launchArgs += $toolPy
    if ($args -and $args.Count -gt 0) {
        foreach ($a in $args) { $launchArgs += $a }
    }

    & $py.Exe @launchArgs
    $code = $LASTEXITCODE
    exit $code
} catch {
    Write-Host "[一键工具] $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
