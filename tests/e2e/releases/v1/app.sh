#!/bin/sh
if [ -n "${AWS_ACCESS_KEY_ID:-}${AWS_SECRET_ACCESS_KEY:-}${AWS_SESSION_TOKEN:-}" ]; then
    exit 42
fi

marker="$1"
here="$(dirname "$0")"

label=""
if [ -f "$here/app.json" ]; then
	label="$(sed -n 's/.*"label"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$here/app.json" | head -1)"
fi

if [ -n "$marker" ]; then
	printf 'v1 %s %s\n' "$$" "$label" > "$marker"
fi

while :; do
	sleep 0.5
done
