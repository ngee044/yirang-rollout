#!/bin/bash
set -euo pipefail
export LC_ALL=C
export no_proxy=127.0.0.1 NO_PROXY=127.0.0.1

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build"
WORK_DIR="$(mktemp -d "$BUILD_DIR/e2e-workspace-XXXXXXXX")"

CLI="$BUILD_DIR/out/yirang"
AGENT="${YIRANG_E2E_AGENT:-$BUILD_DIR/out/yirang-agent}"

API_PORT="${YIRANG_E2E_API_PORT:-18099}"
API_URL="http://127.0.0.1:$API_PORT"

CLI_CONFIG="$WORK_DIR/cli.json"
REPORTS="$WORK_DIR/reports.jsonl"

API_PID=""
AGENT_PC001_PID=""
AGENT_PC002_PID=""
FIXTURE_PID=""
FIXTURE_ENDPOINT=""

PASSED=()
FAILED=()

unset AWS_SESSION_TOKEN AWS_PROFILE AWS_DEFAULT_PROFILE 2>/dev/null || true
export AWS_ACCESS_KEY_ID=test
export AWS_SECRET_ACCESS_KEY=test
export AWS_REGION=us-east-1
export AWS_EC2_METADATA_DISABLED=true

note() { echo "[run_scenarios.sh] $*"; }
abort() { echo "[run_scenarios.sh] $*" >&2; exit 1; }

require_port_free() {
	if lsof -nP -iTCP:"$1" -sTCP:LISTEN >/dev/null 2>&1; then
		abort "포트 $1 이 이미 사용 중입니다($2). 정리한 뒤 다시 실행하거나 YIRANG_E2E_${3}_PORT 로 다른 포트를 지정하십시오."
	fi
}

preflight() {
	[ -x "$CLI" ] || abort "$CLI 가 없습니다. ./build.sh 를 먼저 실행하십시오."
	[ -x "$AGENT" ] || abort "$AGENT 가 없습니다. ./build.sh 를 먼저 실행하십시오."

	local tool
	for tool in jq go curl lsof python3; do
		command -v "$tool" >/dev/null || abort "$tool 이 필요합니다."
	done

	if [ "$(id -u)" -eq 0 ]; then
		abort "root 로 실행하지 마십시오 — TC-E2E-15 가 reboot_device 를 발행하므로 root 권한에서는 이 기기가 실제로 재부팅됩니다."
	fi

	if [[ ! "$API_PORT" =~ ^[1-9][0-9]{0,4}$ ]] || (( API_PORT > 65535 )); then
		abort "API 포트가 잘못되었습니다."
	fi
	require_port_free "$API_PORT" "RestAPI" API
}

purge_queue() {
	if ! curl -sf -G -o /dev/null --max-time 5 \
		--data-urlencode "QueueUrl=$1" \
		"$SQS_ENDPOINT/?Action=PurgeQueue&Version=2012-11-05"; then
		abort "큐를 비우지 못했습니다: $1 — 이전 실행의 명령·보고가 남으면 판정이 오염됩니다."
	fi
}

stop_process() {
	local pid="$1"
	[ -n "$pid" ] || return 0
	owned_process "$pid" "$WORK_DIR/" || return 1
	kill -TERM "$pid" 2>/dev/null || return 1
	for _ in $(seq 1 100); do
		if ! kill -0 "$pid" 2>/dev/null; then
			wait "$pid"
			return $?
		fi
		sleep 0.25
	done
	note "PID $pid 정상 종료 시간 초과"
	if owned_process "$pid" "$WORK_DIR/"; then
		kill -KILL "$pid" 2>/dev/null || true
		wait "$pid" 2>/dev/null || true
	fi
	return 1
}

teardown() {
	local status=$? device pid
	set +e
	trap - EXIT INT TERM
	stop_process "$AGENT_PC001_PID" || status=1
	stop_process "$AGENT_PC002_PID" || status=1
	if [ -n "$FIXTURE_PID" ]; then
		kill -TERM "$FIXTURE_PID" 2>/dev/null
		wait "$FIXTURE_PID" 2>/dev/null
	fi
	for device in pc-001 pc-002; do
		pid="$(runtime_pid "$device")"
		if owned_process "$pid" "$WORK_DIR/devices/$device/service/releases/"; then
			kill -TERM "$pid" 2>/dev/null
		fi
	done
	stop_process "$API_PID" || status=1
	exit $status
}

write_cli_config() {
	cat > "$CLI_CONFIG" <<CONFIG
{
	"app_title": "yirang-e2e-cli",
	"control_plane_url": "$API_URL",
	"api_token": "",
	"request_timeout_seconds": 30,
	"output_format": "table",
	"upload_file_list": [],
	"target_group": "",
	"s3_bucket": "$BUCKET",
	"s3_region": "us-east-1",
	"s3_endpoint": "$S3_ENDPOINT",
	"allow_insecure_tls": false,
	"log_root_path": "$WORK_DIR/logs/",
	"write_file_log": 4,
	"write_interval": 100
}
CONFIG
}

write_agent_config() {
	local device="$1" group="$2" queue="$3" root="$WORK_DIR/devices/$1"

	mkdir -p "$root/versions" "$root/service" "$root/logs"

	cat > "$root/agent.json" <<CONFIG
{
	"main_title": "yirang-agent-$device",
	"write_file_log": 4,
	"write_console_log": 4,
	"write_interval": 100,
	"log_root_path": "$root/logs/",

	"device_id": "$device",
	"group": "$group",

	"queue_url": "$queue",
	"result_queue_url": "$QUEUE_RESULTS",
	"poll_wait_seconds": 1,
	"visibility_timeout_seconds": 8,

	"version_root": "$root/versions",
	"service_root": "$root/service",
	"keep_previous_releases": 2,

	"s3_bucket": "$BUCKET",
	"s3_region": "us-east-1",
	"s3_endpoint": "$S3_ENDPOINT",
	"allow_insecure_tls": false,

	"queue_region": "us-east-1",
	"queue_endpoint": "$SQS_ENDPOINT",

	"service": {
		"executable": "app.sh",
		"arguments": ["$root/marker"],
		"working_directory": "",
		"stop_timeout_seconds": 5,
		"startup_timeout_seconds": 15,
		"watchdog_enabled": true
	},

	"health": {
		"kind": "process",
		"host": "127.0.0.1",
		"port": 0,
		"path": "/",
		"expected_status": 200,
		"timeout_ms": 500,
		"interval_ms": 300,
		"success_threshold": 3,
		"failure_threshold": 1
	}
}
CONFIG
}

start_api() {
	(cd "$ROOT_DIR/RestAPI" && go build -o "$WORK_DIR/yirang-api" ./cmd/api) || abort "RestAPI 빌드 실패"

	DEVICE_QUEUES="[{\"name\":\"pc-001\",\"url\":\"$QUEUE_PC001\",\"group\":\"kiosk\"},{\"name\":\"pc-002\",\"url\":\"$QUEUE_PC002\",\"group\":\"backoffice\"}]" \
	RESULT_HISTORY_PATH="$WORK_DIR/results.json" \
	RESULT_QUEUE_URL="$QUEUE_RESULTS" \
	AWS_ENDPOINT_URL="$SQS_ENDPOINT" \
	BIND_ADDRESS=127.0.0.1 \
	PORT="$API_PORT" \
	"$WORK_DIR/yirang-api" > "$WORK_DIR/logs/restapi.log" 2>&1 &
	API_PID=$!

	local deadline=$((SECONDS + 20))
	while [ "$SECONDS" -lt "$deadline" ]; do
		if curl -sf -o /dev/null --max-time 2 "$API_URL/readyz"; then
			note "RestAPI 준비됨: $API_URL"
			return 0
		fi
		sleep 0.5
	done

	abort "RestAPI 가 뜨지 않았습니다. $WORK_DIR/logs/restapi.log 를 확인하십시오."
}

start_agents() {
	"$AGENT" --config_path "$WORK_DIR/devices/pc-001/agent.json" > "$WORK_DIR/logs/agent-pc-001.log" 2>&1 &
	AGENT_PC001_PID=$!

	"$AGENT" --config_path "$WORK_DIR/devices/pc-002/agent.json" > "$WORK_DIR/logs/agent-pc-002.log" 2>&1 &
	AGENT_PC002_PID=$!

	local deadline=$((SECONDS + 30))
	while [ "$SECONDS" -lt "$deadline" ]; do
		if grep -q "consuming" "$WORK_DIR/logs/agent-pc-001.log" 2>/dev/null \
			&& grep -q "consuming" "$WORK_DIR/logs/agent-pc-002.log" 2>/dev/null; then
			return 0
		fi
		sleep 0.5
	done

	abort "Agent 가 소비를 시작하지 못했습니다. $WORK_DIR/logs/agent-*.log 를 확인하십시오."
}

collect_results() {
	local output status=0

	output="$("$CLI" results --config_path "$CLI_CONFIG" --output_format json)" || status=$?
	if [ "$status" -ne 0 ]; then
		echo "[run_scenarios.sh] 결과 조회 실패(exit $status): $output" >&2
		return 1
	fi

	[ -n "$output" ] || return 0

	if ! printf '%s' "$output" | jq -e '.success == true' >/dev/null 2>&1; then
		echo "[run_scenarios.sh] 결과 조회 응답이 성공 봉투가 아닙니다: $output" >&2
		return 1
	fi

	printf '%s' "$output" | jq -c '.data.reports[]?' >> "$REPORTS" || return 1
}

matched() {
	jq -e -s "map(select($1)) | length > 0" "$REPORTS" >/dev/null 2>&1
}

wait_for_report() {
	local filter="$1" label="$2" timeout="${3:-90}"
	local deadline=$((SECONDS + timeout))

	while [ "$SECONDS" -lt "$deadline" ]; do
		collect_results || return 1
		if matched "$filter"; then
			return 0
		fi
		sleep 1
	done

	echo "[run_scenarios.sh] 보고 대기 시간초과: $label" >&2
	echo "[run_scenarios.sh] 수집된 보고:" >&2
	jq -c . "$REPORTS" >&2 2>/dev/null || true
	return 1
}

report_detail() {
	jq -r -s "map(select($1)) | last | .detail // \"\"" "$REPORTS" 2>/dev/null || printf ''
}

warm_up() {
	note "예열 — current_status 로 두 Agent 의 큐 도달을 확인합니다"

	http_proxy=http://127.0.0.1:1 no_proxy='' NO_PROXY='' send_command current_status "" "" || abort "예열 명령 발행 실패"
	wait_for_report ".device_id==\"pc-001\" and .command==\"current_status\"" "pc-001 예열 응답" 60 \
		|| abort "pc-001 이 명령을 받지 못했습니다(SQS 도달 실패는 Agent 로그에 남지 않습니다)."
	wait_for_report ".device_id==\"pc-002\" and .command==\"current_status\"" "pc-002 예열 응답" 60 \
		|| abort "pc-002 가 명령을 받지 못했습니다(SQS 도달 실패는 Agent 로그에 남지 않습니다)."

	: > "$REPORTS"
	note "Agent 2대 소비 확인됨 (pc-001/kiosk · pc-002/backoffice)"
}

deploy_release() {
	local payload="$1" group="$2" output id
	local files="$payload/app.sh"

	[ -f "$payload/app.json" ] && files="$files,$payload/app.json"
	[ -f "$payload/sample.bin" ] && files="$files,$payload/sample.bin"

	if ! output="$("$CLI" deploy --config_path "$CLI_CONFIG" --upload_file_list "$files" --target_group "$group" --output_format json)"; then
		echo "$output" >&2
		return 1
	fi

	id="$(printf '%s' "$output" | jq -er -s 'select(length==1) | .[0] | select(.success and (.data.targeted == .data.published)) | .data.release_id | select(test("^rel_[0-9]{8}_[0-9]{6}_[0-9a-f]{32}$"))')" || return 1
	if [ -z "$id" ]; then
		echo "$output" >&2
		return 1
	fi

	printf '%s' "$id"
}

send_command() {
	local name="$1" release_id="$2" group="$3" output
	shift 3
	local args=(command "$name")

	[ -n "$release_id" ] && args+=("$release_id")
	args+=(--config_path "$CLI_CONFIG" --output_format json)
	[ -n "$group" ] && args+=(--target_group "$group")
	args+=("$@")

	if ! output="$("$CLI" "${args[@]}" </dev/null)"; then
		echo "$output" >&2
		return 1
	fi

	printf '%s' "$output" | jq -es 'length==1 and .[0].success and (.[0].data.published == .[0].data.targeted)' >/dev/null || return 1
	LAST_REQUEST_ID="$(printf '%s' "$output" | jq -r '.data.request_id // empty')"
}

state_field() {
	local file="$WORK_DIR/devices/$1/service/state.json"
	[ -f "$file" ] || { printf ''; return 0; }
	jq -r ".$2 // \"\"" "$file" 2>/dev/null || printf ''
}

runtime_pid() {
	local file="$WORK_DIR/devices/$1/service/runtime.json"
	[ -f "$file" ] || { printf ''; return 0; }
	jq -r '.process_id // ""' "$file" 2>/dev/null || printf ''
}

marker_of() {
	local file="$WORK_DIR/devices/$1/marker"
	[ -f "$file" ] || { printf ''; return 0; }
	cat "$file" 2>/dev/null || printf ''
}

alive() {
	[ -n "$1" ] || { printf 'no-pid'; return 0; }
	kill -0 "$1" 2>/dev/null && printf 'alive' || printf 'dead'
}

check() {
	local label="$1" actual="$2" expected="$3"
	if [ "$actual" = "$expected" ]; then
		note "  ok   $label"
		return 0
	fi
	echo "[run_scenarios.sh]   FAIL $label — 기대 '$expected', 실제 '$actual'" >&2
	return 1
}

check_marker() {
	local file="$WORK_DIR/devices/$1/marker" pid="$2" version observed label deadline=$((SECONDS + 10))
	[[ "$pid" =~ ^[0-9]+$ ]] && [ "$pid" -gt 1 ] || return 1
	while [ "$SECONDS" -lt "$deadline" ] && kill -0 "$pid" 2>/dev/null; do
		if [ -s "$file" ] && read -r version observed label < "$file" && [ "$observed" = "$pid" ]; then
			check "$1 서비스와 runtime.json의 PID 일치" "$(runtime_pid "$1")" "$pid" || return 1
			check "$1 서비스 버전" "$version" "$3" || return 1
			if [ "$#" -eq 4 ]; then
				check "$1 서비스 설정" "$label" "$4" || return 1
			fi
			return 0
		fi
		sleep 0.1
	done
	echo "[run_scenarios.sh]   FAIL $1 서비스 PID $pid 의 표시 파일을 확인하지 못했습니다." >&2
	return 1
}

check_contains() {
	local label="$1" haystack="$2" needle="$3"
	case "$haystack" in
		*"$needle"*)
			note "  ok   $label"
			return 0
			;;
	esac
	echo "[run_scenarios.sh]   FAIL $label — '$needle' 를 찾지 못함: '$haystack'" >&2
	return 1
}

check_differs() {
	local label="$1" left="$2" right="$3"
	if [ -z "$left" ] || [ -z "$right" ]; then
		echo "[run_scenarios.sh]   FAIL $label — 비교할 값이 비었습니다 ('$left' vs '$right')" >&2
		return 1
	fi
	check "$label" "$([ "$left" != "$right" ] && echo different || echo same)" "different"
}

record() {
	if [ "$2" -eq 0 ]; then
		PASSED+=("$1")
		note "$1 통과"
	else
		FAILED+=("$1")
		echo "[run_scenarios.sh] $1 실패" >&2
	fi
}


sqs_request() {
	curl --noproxy '*' -fsS --max-time 10 -H 'Content-Type: application/x-amz-json-1.0' \
		-H "X-Amz-Target: AmazonSQS.$1" --data-binary @- "$SQS_ENDPOINT/"
}

queue_send() {
	jq -Rsc --arg queue "$1" '{QueueUrl:$queue, MessageBody:.}' |
		sqs_request SendMessage | jq -e '.MessageId != null' >/dev/null
}

queue_receive() {
	jq -cn --arg queue "$1" --argjson seconds "$2" '{QueueUrl:$queue, VisibilityTimeout:$seconds, MaxNumberOfMessages:1}' |
		sqs_request ReceiveMessage
}

verify_redrive() {
	local queue="$1" dead="$2" token="$3" attempt
	printf '%s' "$token" | queue_send "$queue" || return 1
	for attempt in 1 2 3 4 5; do
		queue_receive "$queue" 0 | jq -e --arg token "$token" '.Messages[0].Body==$token' >/dev/null || return 1
	done
	queue_receive "$queue" 0 | jq -e '(.Messages|length)==0' >/dev/null || return 1
	queue_receive "$dead" 1 | jq -e --arg token "$token" '.Messages[0].Body==$token' >/dev/null || return 1
	purge_queue "$dead"
}

scenario_13() {
	note "TC-E2E-13 미확인 명령과 결과를 5회 수신 후 각각 실패 큐로 이동"
	purge_queue "$YIRANG_E2E_QUEUE_DEAD_LETTERS"
	purge_queue "$YIRANG_E2E_QUEUE_RESULT_DEAD_LETTERS"
	verify_redrive "$QUEUE_PC001" "$YIRANG_E2E_QUEUE_DEAD_LETTERS" "unacked-001" || return 1
	verify_redrive "$QUEUE_PC002" "$YIRANG_E2E_QUEUE_DEAD_LETTERS" "unacked-002" || return 1
	verify_redrive "$QUEUE_RESULTS" "$YIRANG_E2E_QUEUE_RESULT_DEAD_LETTERS" "unacked-result" || return 1
}

scenario_11() {
	note "TC-E2E-11 대상 그룹을 재검사하여 다른 그룹의 요청은 거부"
	local body='{"command":"current_status","target_group":"kiosk","payload":{}}'
	printf '%s' "$body" | queue_send "$QUEUE_PC001" || return 1
	printf '%s' "$body" | queue_send "$QUEUE_PC002" || return 1
	wait_for_report '.device_id=="pc-001" and .command=="current_status" and .success==true' "대상 그룹 수락" 15 || return 1
	wait_for_report '.device_id=="pc-002" and .command=="current_status" and .success==false and (.detail|contains("targets group"))' "다른 그룹 거부" 15 || return 1
}

scenario_04() {
	note "TC-E2E-04 손상된 해시를 거부하고 기존 검증본과 서비스 유지"
	stop_process "$AGENT_PC002_PID" || return 1
	AGENT_PC002_PID=""
	send_command download_version "$V1_ID" backoffice || return 1
	local message
	message="$(queue_receive "$QUEUE_PC002" 30)" || return 1
	REISSUE="$(printf '%s' "$message" | jq -cer '.Messages[0].Body|fromjson|select(.command=="download_version")|.target_group="kiosk"')" || return 1
	printf '%s' "$message" | jq -c --arg queue "$QUEUE_PC002" '{QueueUrl:$queue,ReceiptHandle:.Messages[0].ReceiptHandle}' | sqs_request DeleteMessage >/dev/null || return 1
	printf '%s' "$REISSUE" | jq -c '.payload.request_id="corrupt-04"|.payload.artifacts[0].sha256=("0"*64)' | queue_send "$QUEUE_PC001" || return 1
	wait_for_report '.request_id=="corrupt-04" and .success==false and (.detail|contains("sha256 mismatch"))' "SHA-256 불일치" 15 || return 1
	cmp "$SCRIPT_DIR/releases/v1/app.sh" "$WORK_DIR/devices/pc-001/versions/$V1_ID/app.sh" || return 1
	check "잘못된 다운로드 후 같은 PID" "$(runtime_pid pc-001)" "$V1_PID" || return 1
	check "기존 서비스 정상" "$(alive "$V1_PID")" "alive" || return 1
}

scenario_06() {
	note "TC-E2E-06 서명 만료, 재발급, 일시적 HTTP 오류 후 재시도"
	printf '%s' "$REISSUE" | jq -c '.payload.request_id="expired-06"|.payload.artifacts[0].download_url |= sub("X-Amz-Date=[^&]+";"X-Amz-Date=20000101T000000Z")' |
		queue_send "$QUEUE_PC001" || return 1
	unset REISSUE
	wait_for_report '.request_id=="expired-06" and .success==false and (.detail|contains("expired"))' "서명 만료 사유" 15 || return 1
	send_command download_version "$V1_ID" kiosk || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .success==true" "URL 재발급" 15 || return 1

	python3 "$SCRIPT_DIR/transient_store.py" "$WORK_DIR" "$BUCKET" >"$WORK_DIR/logs/transient-store.log" 2>&1 &
	FIXTURE_PID=$!
	local deadline=$((SECONDS + 10))
	while [ ! -s "$WORK_DIR/port" ]; do
		[ "$SECONDS" -lt "$deadline" ] || return 1
		sleep 0.1
	done
	FIXTURE_ENDPOINT="http://127.0.0.1:$(cat "$WORK_DIR/port")"
	local config="$WORK_DIR/devices/pc-002/agent.json" path
	jq --arg endpoint "$FIXTURE_ENDPOINT" '.s3_endpoint=$endpoint' "$config" > "$config.local" || return 1
	"$AGENT" --config_path "$config.local" >>"$WORK_DIR/logs/agent-pc-002.log" 2>&1 &
	AGENT_PC002_PID=$!
	path="$FIXTURE_ENDPOINT/$BUCKET/releases/retry-v1/app?X-Amz-Date=$(date -u +%Y%m%dT%H%M%SZ)&X-Amz-Expires=60&X-Amz-Signature=fixture"
	jq -cn --arg url "$path" '{command:"download_version",target_group:"backoffice",payload:{request_id:"transient-06",release_id:"retry-v1",artifacts:[{install_path:"app",download_url:$url,sha256:"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]}}' |
		queue_send "$QUEUE_PC002" || return 1
	wait_for_report '.request_id=="transient-06" and .success==true' "503 두 번 후 성공" 15 || return 1
	check "다운로드 실제 시도 횟수" "$(cat "$WORK_DIR/attempts")" "3" || return 1
	check "검증 파일 내용" "$(cat "$WORK_DIR/devices/pc-002/versions/retry-v1/app")" "abc" || return 1
}

scenario_08() {
	note "TC-E2E-08 각 배포 단계에서 릴리스 식별자 확인, 서명은 저장하지 않음"
	local format='^\[[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{6}\]\[INFORMATION\] '
	sed -nE "s/${format}([{])/\\1/p" "$WORK_DIR"/logs/yirang-e2e-cli_*.log |
		jq -se --arg id "$V1_ID" 'any(.[]; .release_id==$id and .component=="yirang" and .stage=="upload")' >/dev/null || return 1
	jq -se --arg id "$V1_ID" 'any(.[]; .release_id==$id and .component=="RestAPI" and .stage=="publish" and .level=="INFO" and (.time | test("^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}")))' \
		"$WORK_DIR/logs/restapi.log" >/dev/null || return 1
	sed -nE "s/${format}([{])/\\1/p" "$WORK_DIR/logs/agent-pc-001.log" |
		jq -se --arg id "$V1_ID" '["download", "verified", "install", "stop", "activate", "launch", "ready"]
			- [.[] | select(.component=="yirang-agent" and .release_id==$id) | .stage] == []' >/dev/null || return 1
	if grep -F 'X-Amz-Signature' "$WORK_DIR"/logs/*.log "$REPORTS" "$WORK_DIR/results.json" "$WORK_DIR/devices/pc-001/service/commands.json" >/dev/null; then
		note "서명 URL이 로그 또는 영속 기록에 남았습니다."
		return 1
	fi
}


V1_ID=""
V2_ID=""
VBAD_ID=""
V1_PID=""
V2_PID=""

owned_process() {
	local pid="$1" expected="$2"
	[[ "$pid" =~ ^[0-9]+$ ]] && [ "$pid" -gt 1 ] && ps -p "$pid" -o command= | grep -F -- "$expected" >/dev/null
}

scenario_03() {
	note "TC-E2E-03 적용 중 Agent 종료, 프로세스 인계와 미확인 명령 재수신"
	local root="$WORK_DIR/devices/pc-001" pid="" deadline=$((SECONDS + 15))
	send_command apply_version "$V1_ID" kiosk || return 1
	while [ "$SECONDS" -lt "$deadline" ]; do
		pid="$(jq -er --arg rel "$V1_ID" 'select(.release_id==$rel) | .process_id' "$root/service/runtime.json" 2>/dev/null || true)"
		if [ -n "$pid" ] && [ "$(marker_of pc-001 | cut -d' ' -f2)" = "$pid" ]; then break; fi
		sleep 0.03
	done
	[ -n "$pid" ] && [ "$(marker_of pc-001 | cut -d' ' -f2)" = "$pid" ] || return 1
	owned_process "$AGENT_PC001_PID" "$root/agent.json" || return 1
	kill -KILL "$AGENT_PC001_PID" || return 1
	wait "$AGENT_PC001_PID" 2>/dev/null || true
	AGENT_PC001_PID=""
	jq -e --arg id "$LAST_REQUEST_ID" '.[$id] | type=="object" and (has("success")|not)' "$root/service/commands.json" >/dev/null || return 1
	jq -e '.pending_readiness==true' "$root/service/state.json" >/dev/null || return 1
	check "Agent 종료 후 서비스 생존" "$(alive "$pid")" "alive" || return 1
	printf 'partial' > "$root/service/commands.json.tmp"
	mkdir -p "$root/versions/.staging-incomplete" "$root/service/releases/.staging-incomplete"
	"$AGENT" --config_path "$root/agent.json" > "$WORK_DIR/logs/agent-pc-001-resume.log" 2>&1 &
	AGENT_PC001_PID=$!
	local interrupted="$LAST_REQUEST_ID"
	send_command update_configuration app.json kiosk --config_values '{"after_restart":true}' || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .success==true" "인계 후 설정 변경" 15 || return 1
	wait_for_report ".request_id==\"$interrupted\" and .success==true and (.detail|contains(\"confirmed\"))" "미확인 명령 재수신" 30 || return 1
	jq -e '.after_restart == true' "$root/service/releases/$V1_ID/app.json" >/dev/null || return 1
	jq -e '.pending_readiness==false' "$root/service/state.json" >/dev/null || return 1
	check "인계 후 동일 PID" "$(runtime_pid pc-001)" "$pid" || return 1
	check "실제 서비스 PID 일치" "$(marker_of pc-001 | cut -d' ' -f2)" "$pid" || return 1
	grep -F "adopted the running instance" "$WORK_DIR/logs/agent-pc-001-resume.log" >/dev/null || return 1
	[ ! -e "$root/service/commands.json.tmp" ] && [ ! -d "$root/versions/.staging-incomplete" ] && [ ! -d "$root/service/releases/.staging-incomplete" ]
}

scenario_07() {
	note "TC-E2E-07 대상 프로세스 종료 후 재시작, 반복 장애 시 이전 릴리스 복구"
	local old pid deadline attempt version
	for attempt in 1 2 3 4; do
		old="$(runtime_pid pc-001)"
		owned_process "$old" "$WORK_DIR/devices/pc-001/service/releases/$V1_ID/app.sh" || return 1
		kill -KILL "$old" || return 1
		version=v1
		[ "$attempt" -eq 4 ] && version=v2
		deadline=$((SECONDS + 15))
		while [ "$SECONDS" -lt "$deadline" ]; do
			pid="$(runtime_pid pc-001)"
			if [ -n "$pid" ] && [ "$pid" != "$old" ] && [ "$(marker_of pc-001 | cut -d' ' -f1,2)" = "$version $pid" ]; then
				break
			fi
			sleep 0.1
		done
		check_differs "장애 $attempt 회 후 새 PID" "$old" "$pid" || return 1
		check "장애 $attempt 회 후 버전" "$(marker_of pc-001 | cut -d' ' -f1,2)" "$version $pid" || return 1
		check "복구 프로세스 생존" "$(alive "$pid")" "alive" || return 1
		sleep 1
	done
	check "자동 롤백 후 활성 릴리스" "$(state_field pc-001 active)" "$V2_ID" || return 1
	check "롤백 후 프로세스 유지" "$(runtime_pid pc-001)" "$pid" || return 1
}

scenario_12() {
	note "TC-E2E-12 비대화형 명령 확인과 명시적 승인"
	local before versions="$WORK_DIR/devices/pc-001/versions"
	before="$(runtime_pid pc-001)"
	[ -f "$versions/$V1_ID/app.sh" ] || return 1
	if send_command clean_old_version "" kiosk 2>/dev/null; then
		return 1
	fi
	[ -f "$versions/$V1_ID/app.sh" ] || return 1
	send_command clean_old_version "" kiosk --confirm clean_old_version || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .command==\"clean_old_version\" and .success==true" "명시적 정리 승인" || return 1
	[ ! -d "$versions/$V1_ID" ] || return 1
	check "정리 후 서비스 유지" "$(runtime_pid pc-001)" "$before" || return 1
	send_command download_version "$V1_ID" kiosk || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .success==true" "정리 후 재다운로드" || return 1
}

scenario_01() {
	note "TC-E2E-01 배포 해피 패스 — deploy → 발행 → 다운로드 → apply → 신규 버전 동작"

	V1_ID="$(deploy_release "$SCRIPT_DIR/releases/v1" kiosk)" || return 1
	note "  release_id = $V1_ID"

	wait_for_report ".device_id==\"pc-001\" and .command==\"download_version\" and .success==true and (.detail|contains(\"$V1_ID\"))" "pc-001 download_version($V1_ID)" || return 1
	send_command apply_version "$V1_ID" kiosk || return 1
	V1_REQUEST="$LAST_REQUEST_ID"
	wait_for_report ".device_id==\"pc-001\" and .command==\"apply_version\" and .success==true and (.detail|contains(\"$V1_ID\"))" "pc-001 apply_version($V1_ID)" || return 1

	V1_PID="$(runtime_pid pc-001)"

	check "state.json active 가 배포한 릴리스" "$(state_field pc-001 active)" "$V1_ID" || return 1
	check "runtime.json 의 pid 가 살아 있음" "$(alive "$V1_PID")" "alive" || return 1
	check_marker pc-001 "$V1_PID" v1 || return 1
	check "그룹이 다른 pc-002 에는 apply 가 가지 않음" "$(matched ".device_id==\"pc-002\" and .command==\"apply_version\"" && echo delivered || echo absent)" "absent" || return 1
	check "pc-002 에는 활성 릴리스가 없음" "$(state_field pc-002 active)" "" || return 1
}

scenario_09() {
	note "TC-E2E-09 버전 교체 — v1 → v2, pid 변경과 state.json 전환"

	sleep 2
	V2_ID="$(deploy_release "$SCRIPT_DIR/releases/v2" kiosk)" || return 1
	note "  release_id = $V2_ID"

	check_differs "release_id 가 v1 과 다름" "$V2_ID" "$V1_ID" || return 1

	wait_for_report ".device_id==\"pc-001\" and .command==\"download_version\" and .success==true and (.detail|contains(\"$V2_ID\"))" "pc-001 download_version($V2_ID)" || return 1
	send_command apply_version "$V2_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .command==\"apply_version\" and .success==true and (.detail|contains(\"$V2_ID\"))" "pc-001 apply_version($V2_ID)" || return 1

	V2_PID="$(runtime_pid pc-001)"

	check "state.json active = v2" "$(state_field pc-001 active)" "$V2_ID" || return 1
	check "state.json previous = v1" "$(state_field pc-001 previous)" "$V1_ID" || return 1
	check_differs "pid 가 교체됨" "$V2_PID" "$V1_PID" || return 1
	check "이전 프로세스는 종료됨" "$(alive "$V1_PID")" "dead" || return 1
	check "새 프로세스가 살아 있음" "$(alive "$V2_PID")" "alive" || return 1
	check_marker pc-001 "$V2_PID" v2 || return 1
}

scenario_02() {
	note "TC-E2E-02 자동 롤백 — 즉시 종료하는 릴리스 적용 시 이전 버전으로 복귀"
	local before detail rolled_pid

	sleep 2
	VBAD_ID="$(deploy_release "$SCRIPT_DIR/releases/vbad" kiosk)" || return 1
	note "  release_id = $VBAD_ID"

	check_differs "release_id 가 v2 와 다름" "$VBAD_ID" "$V2_ID" || return 1

	wait_for_report ".device_id==\"pc-001\" and .command==\"download_version\" and .success==true and (.detail|contains(\"$VBAD_ID\"))" "pc-001 download_version($VBAD_ID)" || return 1
	before="$(runtime_pid pc-001)"
	check_marker pc-001 "$before" v2 || return 1
	send_command apply_version "$VBAD_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .command==\"apply_version\" and .success==false and (.detail|contains(\"$VBAD_ID\"))" "pc-001 apply_version($VBAD_ID) 실패 보고" || return 1

	detail="$(report_detail ".device_id==\"pc-001\" and .command==\"apply_version\" and .success==false and (.detail|contains(\"$VBAD_ID\"))")"
	rolled_pid="$(runtime_pid pc-001)"

	check_contains "실패 사유가 readiness 미확정" "$detail" "did not become ready" || return 1
	check_contains "롤백 대상이 보고에 남음" "$detail" "rolled back to '$V2_ID'" || return 1
	check "state.json active 가 v2 로 복귀" "$(state_field pc-001 active)" "$V2_ID" || return 1
	check "state.json previous 가 실패한 릴리스" "$(state_field pc-001 previous)" "$VBAD_ID" || return 1
	check "롤백 후 pid 가 살아 있음" "$(alive "$rolled_pid")" "alive" || return 1
	check_differs "롤백으로 프로세스가 재기동됨" "$rolled_pid" "$before" || return 1
	check "롤백 전 프로세스는 종료됨" "$(alive "$before")" "dead" || return 1
	check_marker pc-001 "$rolled_pid" v2 || return 1
}

scenario_17() {
	note "TC-E2E-17 수동 롤백 실패 시 이전 서비스 복구"
	local before after detail
	before="$(runtime_pid pc-001)"
	send_command rollback_version "$VBAD_ID" kiosk || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .command==\"rollback_version\" and .success==false" "수동 롤백 실패 보고" || return 1
	detail="$(report_detail ".request_id==\"$LAST_REQUEST_ID\"")"
	check_contains "복구 준비 상태 확인" "$detail" "confirmed readiness" || return 1
	after="$(runtime_pid pc-001)"
	check "직전 릴리스 복구" "$(state_field pc-001 active)" "$V2_ID" || return 1
	check_differs "서비스 재기동" "$after" "$before" || return 1
	check_marker pc-001 "$after" v2 || return 1
	check "복구 후 서비스 정상" "$(alive "$after")" "alive" || return 1
}

scenario_05() {
	note "TC-E2E-05 같은 버전의 재발행과 이전 명령 재전송"
	local reissued
	send_command apply_version "$V2_ID" kiosk || return 1
	reissued="$LAST_REQUEST_ID"
	wait_for_report ".request_id==\"$reissued\" and .success==true" "동일 버전 재발행" || return 1
	check "재발행 전후 PID 유지" "$(runtime_pid pc-001)" "$V2_PID" || return 1
	send_command apply_version "$V1_ID" kiosk --request_id "$V1_REQUEST" || return 1
	: > "$REPORTS"
	wait_for_report ".request_id==\"$V1_REQUEST\" and .success==true" "이전 명령 재전송 확인" || return 1
	check "이전 명령 재전송 후 v2 유지" "$(state_field pc-001 active)" "$V2_ID" || return 1
	check "재전송 전후 PID 유지" "$(runtime_pid pc-001)" "$V2_PID" || return 1
	"$CLI" results latest --config_path "$CLI_CONFIG" --output_format json \
		| jq -e --arg id "$reissued" 'any(.data.reports[]; .device_id=="pc-001" and .request_id==$id and .success)' >/dev/null || return 1
}

scenario_18() {
	note "TC-E2E-18 API 재기동 후 기기별 최신 결과와 120일 이력 조회"
	stop_process "$API_PID" || return 1
	API_PID=""
	start_api
	local latest history
	latest="$("$CLI" results latest --config_path "$CLI_CONFIG" --output_format json)" || return 1
	history="$("$CLI" results history --config_path "$CLI_CONFIG" --output_format json)" || return 1
	printf '%s' "$latest" | jq -e '.data.count==2 and ([.data.reports[].device_id]|sort==["pc-001","pc-002"])' >/dev/null || return 1
	printf '%s' "$history" | jq -e '.data.count>2 and all(.data.reports[]; .received_at!=null)' >/dev/null || return 1
}

scenario_10() {
	note "TC-E2E-10 수동 롤백 — rollback_version 으로 v1 복귀"

	local before after
	before="$(runtime_pid pc-001)"

	send_command rollback_version "$V1_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .command==\"rollback_version\" and .success==true and (.detail|contains(\"$V1_ID\"))" "pc-001 rollback_version($V1_ID)" || return 1

	after="$(runtime_pid pc-001)"

	check "state.json active = v1" "$(state_field pc-001 active)" "$V1_ID" || return 1
	check_differs "pid 가 교체됨" "$after" "$before" || return 1
	check "이전 프로세스는 종료됨" "$(alive "$before")" "dead" || return 1
	check "롤백된 프로세스가 살아 있음" "$(alive "$after")" "alive" || return 1
	check_marker pc-001 "$after" v1 || return 1
}

scenario_14() {
	note "TC-E2E-14 원격 설정 갱신 — update_configuration 뒤 restart_service 로 적용, 이전 갱신의 재전송"

	local before after updated config="$WORK_DIR/devices/pc-001/service/releases/$V1_ID/app.json"
	before="$(runtime_pid pc-001)"

	check_marker pc-001 "$before" v1 initial || return 1

	send_command update_configuration app.json kiosk --config_values '{"label":"updated"}' || return 1
	updated="$LAST_REQUEST_ID"
	wait_for_report ".device_id==\"pc-001\" and .command==\"update_configuration\" and .success==true and .request_id==\"$updated\"" "pc-001 update_configuration" || return 1

	check_marker pc-001 "$before" v1 initial || return 1
	check "갱신이 프로세스를 건드리지 않음" "$(runtime_pid pc-001)" "$before" || return 1

	send_command restart_service "" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .command==\"restart_service\" and .success==true and .request_id==\"$LAST_REQUEST_ID\"" "pc-001 restart_service" || return 1

	after="$(runtime_pid pc-001)"

	check_differs "재시작으로 pid 가 교체됨" "$after" "$before" || return 1
	check "이전 프로세스는 종료됨" "$(alive "$before")" "dead" || return 1
	check "재시작한 프로세스가 살아 있음" "$(alive "$after")" "alive" || return 1
	check "state.json active 도 그대로" "$(state_field pc-001 active)" "$V1_ID" || return 1
	check_marker pc-001 "$after" v1 updated || return 1

	send_command update_configuration app.json kiosk --config_values '{"label":"later"}' || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .success==true" "pc-001 다음 설정 갱신" || return 1
	: > "$REPORTS"
	send_command update_configuration app.json kiosk --config_values '{"label":"updated"}' --request_id "$updated" || return 1
	wait_for_report ".request_id==\"$updated\" and .success==true" "이전 설정 갱신 재전송 확인" || return 1
	check "재전송한 이전 갱신이 나중 설정을 덮어쓰지 않음" "$(jq -r .label "$config")" "later" || return 1
}

scenario_19() {
	note "TC-E2E-19 설치 직전 캐시 손상 거부, 재다운로드 후 같은 버전의 설정 복원"
	local before after root
	root="$WORK_DIR/devices/pc-001"
	before="$(runtime_pid pc-001)"
	printf 'broken\n' > "$root/versions/$V1_ID/app.json" || return 1
	send_command apply_version "$V1_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .request_id==\"$LAST_REQUEST_ID\" and .success==false and (.detail|contains(\"changed file\"))" "변경된 다운로드 거부" || return 1
	check "검증 실패 시 기존 프로세스 유지" "$(runtime_pid pc-001)" "$before" || return 1
	check_marker pc-001 "$before" v1 updated || return 1
	send_command download_version "$V1_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .request_id==\"$LAST_REQUEST_ID\" and .success==true" "정상 파일 재다운로드" || return 1
	send_command apply_version "$V1_ID" kiosk || return 1
	wait_for_report ".device_id==\"pc-001\" and .request_id==\"$LAST_REQUEST_ID\" and .success==true" "같은 릴리스의 설치본 복원" || return 1
	after="$(runtime_pid pc-001)"
	check_differs "수정된 설정 복원 후 재기동" "$after" "$before" || return 1
	check_marker pc-001 "$after" v1 initial || return 1
	jq -se 'length==2 and .[0]==.[1] and (.[0] | keys)==["app.json","app.sh"]' \
		"$root/versions/$V1_ID/.yirang-checksums.json" "$root/service/releases/$V1_ID/.yirang-checksums.json" >/dev/null || return 1
}

scenario_15() {
	note "TC-E2E-15 재부팅 명령 — 확인 절차·전달 경로·권한 가드 (비-root 실행이라 기기는 내려가지 않는다)"

	local before_pid detail
	before_pid="$(runtime_pid pc-001)"

	if send_command reboot_device "" kiosk 2>/dev/null; then
		note "  확인 없이 발행됐습니다 — 파괴적 명령은 --confirm 없이 거부되어야 합니다"
		return 1
	fi

	send_command reboot_device "" kiosk --confirm reboot_device || return 1
	wait_for_report ".device_id==\"pc-001\" and .command==\"reboot_device\" and .success==false" "pc-001 reboot_device 실패 보고(권한 가드)" || return 1

	detail="$(report_detail ".device_id==\"pc-001\" and .command==\"reboot_device\"")"

	check_contains "권한 가드가 사유를 알려줌" "$detail" "root privileges" || return 1
	check "서비스가 계속 살아 있음" "$(alive "$before_pid")" "alive" || return 1
	check "pid 가 그대로 (재부팅되지 않음)" "$(runtime_pid pc-001)" "$before_pid" || return 1
}

scenario_16() {
	note "TC-E2E-16 받아둔 버전 정리 — clean_old_version (확인 필요 · 가동 중 서비스는 건드리지 않는다)"

	local before_pid versions
	before_pid="$(runtime_pid pc-001)"
	versions="$WORK_DIR/devices/pc-001/versions"

	check_differs "정리 전에는 받아둔 버전이 있음" "$(ls "$versions" 2>/dev/null | wc -l | tr -d ' ')" "0" || return 1

	send_command clean_old_version "" kiosk --confirm clean_old_version || return 1
	wait_for_report ".request_id==\"$LAST_REQUEST_ID\" and .device_id==\"pc-001\" and .command==\"clean_old_version\" and .success==true" "pc-001 clean_old_version" || return 1

	check "받아둔 버전이 비워짐" "$(ls "$versions" 2>/dev/null | wc -l | tr -d ' ')" "0" || return 1
	check "활성 릴리스는 그대로" "$(state_field pc-001 active)" "$V1_ID" || return 1
	check "가동 중 서비스가 살아 있음" "$(alive "$before_pid")" "alive" || return 1
	check "pid 가 그대로 (서비스 무영향)" "$(runtime_pid pc-001)" "$before_pid" || return 1
}

scenario_20() {
	note "TC-E2E-20 기본 수신 대기 시간으로 오래 쉰 뒤에도 다음 명령을 바로 처리"
	local config="$WORK_DIR/devices/pc-002/agent.json"
	stop_process "$AGENT_PC002_PID" || return 1
	AGENT_PC002_PID=""
	jq 'del(.poll_wait_seconds, .visibility_timeout_seconds)' "$config" > "$config.defaults" || return 1
	"$AGENT" --config_path "$config.defaults" >>"$WORK_DIR/logs/agent-pc-002.log" 2>&1 &
	AGENT_PC002_PID=$!
	sleep 25
	: > "$REPORTS"
	send_command current_status "" backoffice || return 1
	wait_for_report '.device_id=="pc-002" and .command=="current_status" and .success==true' "유휴 뒤 첫 명령" 15 || return 1
}

monotonic_ms() {
	python3 -c 'import time; print(time.monotonic_ns() // 1000000)'
}

measure_rollout() {
	local device="$WORK_DIR/devices/pc-001" sample="$WORK_DIR/sample" csv="$WORK_DIR/measurements.csv"
	local i mib bytes before downloaded after id
	mkdir "$sample"
	cp "$SCRIPT_DIR/releases/v1/app.sh" "$sample/app.sh"
	cp "$SCRIPT_DIR/releases/v1/app.json" "$sample/app.json"
	printf 'idle_sample,rss_kib,data_kib\n' > "$WORK_DIR/idle.csv"
	for i in 1 2 3 4 5; do
		sleep 1
		printf '%s,%s,%s\n' "$i" "$(ps -p "$AGENT_PC001_PID" -o rss= | tr -d ' ')" "$(du -sk "$device" | cut -f1)" >> "$WORK_DIR/idle.csv"
	done
	cat "$WORK_DIR/idle.csv"
	printf 'payload_bytes,trial,download_ms,apply_ms,total_ms\n' > "$csv"
	for mib in 0 1 8; do
		if [ "$mib" -gt 0 ]; then
			dd if=/dev/zero of="$sample/sample.bin" bs=1048576 count="$mib" 2>/dev/null
		fi
		bytes="$(cat "$sample/"* | wc -c | tr -d ' ')"
		for i in 1 2 3; do
			: > "$REPORTS"
			before="$(monotonic_ms)"
			id="$(deploy_release "$sample" kiosk)"
			wait_for_report ".device_id==\"pc-001\" and .command==\"download_version\" and .success and (.detail|contains(\"$id\"))" "다운로드 완료"
			downloaded="$(monotonic_ms)"
			send_command apply_version "$id" kiosk
			wait_for_report ".device_id==\"pc-001\" and .request_id==\"$LAST_REQUEST_ID\" and .success" "기동 완료"
			after="$(monotonic_ms)"
			[ "$(state_field pc-001 active)" = "$id" ] && [ "$(alive "$(runtime_pid pc-001)")" = alive ] || abort "배포 후 기동 상태 확인 실패"
			printf '%s,%s,%s,%s,%s\n' "$bytes" "$i" "$((downloaded-before))" "$((after-downloaded))" "$((after-before))" | tee -a "$csv"
		done
	done
}

main() {
	if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != "--measure" ]; }; then
		abort "사용법은 ./tests/e2e/run_scenarios.sh [--measure] 입니다."
	fi
	preflight

	note "격리 실행 경로 $WORK_DIR"
	mkdir -p "$WORK_DIR/logs"
	: > "$REPORTS"

	if [ "${YIRANG_E2E_EXTERNAL_STACK:-0}" != "1" ]; then
		"$SCRIPT_DIR/stack.sh" up
	fi

	local exports
	exports="$("$SCRIPT_DIR/stack.sh" env)" || abort "격리 스택에 연결할 수 없습니다."
	eval "$exports"

	S3_ENDPOINT="$YIRANG_E2E_S3_ENDPOINT"
	SQS_ENDPOINT="$YIRANG_E2E_SQS_ENDPOINT"
	BUCKET="$YIRANG_E2E_BUCKET"
	QUEUE_PC001="$YIRANG_E2E_QUEUE_PC001"
	QUEUE_PC002="$YIRANG_E2E_QUEUE_PC002"
	QUEUE_RESULTS="$YIRANG_E2E_QUEUE_RESULTS"

	note "명령·결과 큐 비우는 중"
	purge_queue "$QUEUE_PC001"
	purge_queue "$QUEUE_PC002"
	purge_queue "$QUEUE_RESULTS"

	write_cli_config
	write_agent_config pc-001 kiosk "$QUEUE_PC001"
	write_agent_config pc-002 backoffice "$QUEUE_PC002"

	trap teardown EXIT INT TERM

	if [ "${1:-}" = "--measure" ]; then
		start_api
		start_agents
		warm_up
		measure_rollout
		return
	fi

	local status=0
	scenario_13 || status=1
	record TC-E2E-13 "$status"
	[ "$status" -eq 0 ] || abort "실패 큐 분리 검증 실패"
	start_api
	start_agents
	warm_up

	status=0
	scenario_11 || status=1
	record TC-E2E-11 "$status"
	status=0
	scenario_01 || status=1
	record TC-E2E-01 "$status"

	if [ "$status" -eq 0 ]; then
		status=0; scenario_04 || status=1; record TC-E2E-04 "$status"
		[ "$status" -eq 0 ] || abort "손상 파일 검사 실패"
		status=0; scenario_06 || status=1; record TC-E2E-06 "$status"
		status=0; scenario_08 || status=1; record TC-E2E-08 "$status"
		status=0; scenario_09 || status=1; record TC-E2E-09 "$status"
		status=0; scenario_05 || status=1; record TC-E2E-05 "$status"
		status=0; scenario_03 || status=1; record TC-E2E-03 "$status"
		[ "$status" -eq 0 ] || abort "프로세스 인계 실패"
		status=0; scenario_07 || status=1; record TC-E2E-07 "$status"
		[ "$status" -eq 0 ] || abort "자동 복구 실패"
		status=0; scenario_02 || status=1; record TC-E2E-02 "$status"
		status=0; scenario_17 || status=1; record TC-E2E-17 "$status"
		status=0; scenario_10 || status=1; record TC-E2E-10 "$status"
		status=0; scenario_14 || status=1; record TC-E2E-14 "$status"
		status=0; scenario_19 || status=1; record TC-E2E-19 "$status"
		status=0; scenario_15 || status=1; record TC-E2E-15 "$status"
		status=0; scenario_12 || status=1; record TC-E2E-12 "$status"
		status=0; scenario_16 || status=1; record TC-E2E-16 "$status"
		status=0; scenario_18 || status=1; record TC-E2E-18 "$status"
		status=0; scenario_20 || status=1; record TC-E2E-20 "$status"
	else
		note "TC-E2E-01 이 실패해 후속 시나리오를 건너뜁니다(선행 릴리스가 없습니다)."
	fi

	echo
	note "통과 ${#PASSED[@]}건: ${PASSED[*]:-없음}"
	if [ "${#FAILED[@]}" -gt 0 ]; then
		note "실패 ${#FAILED[@]}건: ${FAILED[*]}"
		note "로그: $WORK_DIR/logs/"
		return 1
	fi

	note "시나리오 ${#PASSED[@]}건 전부 통과"
}

main "$@"
