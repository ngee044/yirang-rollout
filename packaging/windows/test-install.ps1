param([Parameter(Mandatory)][string] $Package)

$ErrorActionPreference = 'Stop'
$root = Join-Path $env:ProgramData 'YirangRollout'
$settings = Join-Path $root 'agent.json'
$binary = Join-Path $env:ProgramFiles 'Yirang Agent\yirang-agent.exe'
$packagePath = (Resolve-Path -LiteralPath $Package).Path

function Invoke-AgentInstaller([string] $Operation) {
    $process = Start-Process -FilePath msiexec.exe -Wait -PassThru -ArgumentList @(
        $Operation, ('"{0}"' -f $packagePath), '/qn', '/norestart'
    )
    if ($process.ExitCode -ne 0) { throw "Installer returned $($process.ExitCode)" }
}

function Assert-AgentAccess([string] $Path, [System.Security.AccessControl.FileSystemRights] $Required) {
    $acl = Get-Acl -LiteralPath $Path
    if (!$acl.AreAccessRulesProtected) { throw "ACL inherits parent permissions on $Path" }
    $rules = $acl.GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])
    $serviceRights = 0
    foreach ($rule in $rules) {
        $sid = $rule.IdentityReference.Value
        if ($sid -notin 'S-1-5-18', 'S-1-5-19', 'S-1-5-32-544' -or $rule.AccessControlType -ne 'Allow') {
            throw "Unexpected rule for $sid on $Path"
        }
        if ($sid -eq 'S-1-5-19') {
            $serviceRights = $serviceRights -bor [int] $rule.FileSystemRights
        }
    }
    $allowed = [int] $Required -bor [int] [System.Security.AccessControl.FileSystemRights]::Synchronize
    if (($serviceRights -band [int] $Required) -ne [int] $Required -or ($serviceRights -band (-bnot $allowed))) {
        throw "Unexpected LocalService permissions on $Path"
    }
}

if ((Test-Path $root) -or (Test-Path $binary) -or (Get-Service YirangAgent -ErrorAction SilentlyContinue)) {
    throw 'The MSI test requires a clean Windows runner'
}
if (Get-NetTCPConnection -LocalPort 9324 -State Listen -ErrorAction SilentlyContinue) {
    throw 'The MSI test requires an unused local port 9324'
}
$probe = Join-Path $PSScriptRoot '../../tests/e2e/installed_agent.py'
$workspace = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString())
New-Item -ItemType Directory -Path $workspace | Out-Null
$installed = $false
$queue = $null
try {
    $jar = Join-Path $workspace 'elasticmq.jar'
    Invoke-WebRequest -Uri 'https://s3-eu-west-1.amazonaws.com/softwaremill-public/elasticmq-server-1.6.11.jar' -OutFile $jar -TimeoutSec 90
    if ((Get-FileHash $jar -Algorithm SHA256).Hash -ne '074904593519864ea9aab45783d56000b247fabab19b41b57ae5bf1dc28d5269') {
        throw 'ElasticMQ checksum mismatch'
    }
    @'
include classpath("application.conf")
node-address.host = "127.0.0.1"
rest-sqs.bind-hostname = "127.0.0.1"
rest-sqs.bind-port = 9324
rest-stats.enabled = false
'@ | Set-Content (Join-Path $workspace 'elasticmq.conf') -Encoding utf8NoBOM
    $queue = Start-Process -FilePath java.exe -PassThru -NoNewWindow -WorkingDirectory $workspace -ArgumentList @(
        '-Dconfig.file=elasticmq.conf', '-jar', 'elasticmq.jar'
    )
    Invoke-AgentInstaller '/i'
    $installed = $true
    foreach ($file in 'yirang-agent.exe', 'LICENSE', 'THIRD-PARTY-NOTICES.txt') {
        if (!(Test-Path -LiteralPath (Join-Path $env:ProgramFiles "Yirang Agent\$file") -PathType Leaf)) { throw "Missing $file" }
    }
    $service = Get-CimInstance Win32_Service -Filter "Name = 'YirangAgent'"
    if ($service.StartName -ne 'NT AUTHORITY\LocalService' -or $service.StartMode -ne 'Auto' -or
        !$service.PathName.Contains('--service --config_path "' + $settings + '"')) {
        throw 'Unexpected service configuration'
    }
    Assert-AgentAccess $root ReadAndExecute
    Assert-AgentAccess $settings Read
    Assert-AgentAccess (Join-Path $root 'data') Modify
    $config = Get-Content -LiteralPath $settings -Raw | ConvertFrom-Json
    foreach ($path in 'version_root', 'service_root', 'log_root_path') {
        $resolved = [IO.Path]::GetFullPath($config.$path, $root)
        if (!$resolved.StartsWith((Join-Path $root 'data\'), [StringComparison]::OrdinalIgnoreCase)) {
            throw "Storage path $path is outside the protected directory"
        }
    }
    python $probe --prepare $settings
    if ($LASTEXITCODE -ne 0 -or $queue.HasExited) { throw 'Cannot prepare service queues' }
    $checksum = (Get-FileHash $settings).Hash
    New-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Services\YirangAgent' -Name Environment -PropertyType MultiString -Value @(
        'AWS_EC2_METADATA_DISABLED=true', 'AWS_ACCESS_KEY_ID=test', 'AWS_SECRET_ACCESS_KEY=test'
    ) | Out-Null
    Start-Service YirangAgent
    (Get-Service YirangAgent).WaitForStatus('Running', [TimeSpan]::FromSeconds(45))
    python $probe
    if ($LASTEXITCODE -ne 0 -or $queue.HasExited) { throw 'Installed service failed current_status' }
    Stop-Service YirangAgent
    (Get-Service YirangAgent).WaitForStatus('Stopped', [TimeSpan]::FromSeconds(120))
    Invoke-AgentInstaller '/x'
    $installed = $false
    if ((Test-Path $binary) -or (Get-Service YirangAgent -ErrorAction SilentlyContinue)) {
        throw 'The MSI did not remove the service or binary'
    }
    if ((Get-FileHash $settings).Hash -ne $checksum) { throw 'Uninstall changed the settings' }
    Invoke-AgentInstaller '/i'
    $installed = $true
    if ((Get-FileHash $settings).Hash -ne $checksum) { throw 'Reinstall changed the settings' }
    Assert-AgentAccess $settings Read
}
finally {
    try {
        if ($installed) { Invoke-AgentInstaller '/x' }
    }
    finally {
        if ($queue -and !$queue.HasExited) {
            $queue.Kill()
            $queue.WaitForExit()
        }
        Remove-Item -LiteralPath $workspace -Recurse -Force
    }
}
if ((Test-Path $binary) -or (Get-Service YirangAgent -ErrorAction SilentlyContinue)) {
    throw 'The MSI did not remove the service or binary'
}
if ((Get-FileHash $settings).Hash -ne $checksum) { throw 'The MSI did not preserve the settings' }
