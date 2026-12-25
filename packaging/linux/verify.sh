#!/bin/sh
set -eu

verify() {
    [ ! -L "$1" ]
    [ "$(stat -c '%U:%G %a' "$1")" = "$2" ] || {
        printf 'unexpected owner or mode for %s\n' "$1" >&2
        exit 1
    }
}

verify /etc/yirang-agent 'root:yirang-agent 750'
verify /etc/yirang-agent/agent.json 'root:yirang-agent 640'
verify /var/lib/yirang-agent 'yirang-agent:yirang-agent 750'
verify /var/log/yirang-agent 'yirang-agent:yirang-agent 750'
[ "$(id -u yirang-agent)" != 0 ]
[ -x /usr/bin/yirang-agent ]
grep -Fq 'MIT License' /usr/share/doc/yirang-agent/copyright
grep -Fq 'LicenseRef-CppToolkit' /usr/share/doc/yirang-agent/copyright
systemd-analyze verify /usr/lib/systemd/system/yirang-agent.service
