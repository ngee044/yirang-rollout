#!/bin/bash
set -euo pipefail
script_dir="$(cd "$(dirname "$0")" && pwd)"
build_dir="$(cd "$1" && pwd)"
agent="$2"
version="$(cat "$build_dir/packaging/version.txt")"
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
mkdir -p "$build_dir/packages"
workspace="$(mktemp -d "$build_dir/packaging/msi-XXXXXXXX")"
trap 'rm -rf -- "$workspace"' EXIT
cp "$agent" "$workspace/yirang-agent.exe"
cp "$build_dir/packaging/"{agent.json,LICENSE.txt,THIRD-PARTY-NOTICES.txt} "$script_dir/Agent.wxs" "$workspace/"
cd "$workspace"
G_DEBUG=fatal-warnings wixl -a x64 -D "AgentVersion=$version" -o package.msi Agent.wxs
awk '{printf "%s\r\n",$0}' "$script_dir/permissions.tsv" > MsiLockPermissionsEx.idt
msibuild package.msi -i MsiLockPermissionsEx.idt \
    -q "UPDATE \`Component\` SET \`Attributes\` = 400 WHERE \`Component\` = 'AgentSettings'" \
    -q "UPDATE \`Component\` SET \`Attributes\` = 272 WHERE \`Component\` = 'AgentStorage'" \
    -q "UPDATE \`ServiceInstall\` SET \`ErrorControl\` = 32769 WHERE \`ServiceInstall\` = 'InstallAgent'"
msiinfo export package.msi Component | awk -F '\t' '$1 == "AgentSettings" && $4 == 400 {config=1} $1 == "AgentStorage" && $4 == 272 {data=1} END {exit !(config && data)}'
msiinfo export package.msi ServiceInstall | awk -F '\t' '$2 == "YirangAgent" && $4 == 16 && $5 == 2 && $6 == 32769 {ok=1} END {exit !ok}'
msiinfo export package.msi ServiceInstall | grep -F 'NT AUTHORITY\LocalService' >/dev/null
msiinfo export package.msi ServiceInstall | grep -F -- '--service --config_path "[AgentConfig]agent.json"' >/dev/null
msiinfo export package.msi ServiceControl | grep -F YirangAgent >/dev/null
msiinfo export package.msi MsiLockPermissionsEx | grep -F AgentConfiguration >/dev/null
msiinfo export package.msi File | grep -F THIRD-PARTY-NOTICES.txt >/dev/null
mv package.msi "$build_dir/packages/yirang-agent-$version-x64.msi"
