# RestAPI

개발자 PC에서 실행하는 Go 서버입니다. 등록된 기기와 그룹을 기준으로 SQS에 명령을 발행하고, 요청이 있을 때 결과 큐를 읽어 로컬에 저장합니다. 파일 본문은 CLI와 Agent가 S3를 통해 주고받습니다. [전체 배포·설치 절차](../README.md)도 참고하십시오.

**기본 바인딩은 `127.0.0.1:8080`이며 인증 기능은 없습니다.** 루프백 외 주소를 지정하면 경고를 기록하고 해당 주소에서 요청을 받습니다. 신뢰하는 단일 사용자 PC에서만 사용하십시오. 같은 호스트의 다른 프로세스가 모든 기기에 명령을 발행할 수 있습니다. `Authorization` 헤더를 보내도 이 API는 토큰을 검사하지 않습니다.

## 로컬 실행

저장소 루트에서 시작합니다. Go 버전은 [go.mod](go.mod)를 따릅니다. 아래 명령은 전용 로컬 스택의 테스트 계정을 사용합니다. `run_scenarios.sh`와 동시에 같은 큐를 사용하지 마십시오.

```bash
export COMPOSE_PROJECT_NAME="yr-api-$(id -u)-$$"
./tests/e2e/stack.sh up
exports=$(./tests/e2e/stack.sh env) && eval "$exports"
export AWS_REGION=us-east-1 AWS_ACCESS_KEY_ID=test AWS_SECRET_ACCESS_KEY=test
export AWS_EC2_METADATA_DISABLED=true AWS_ENDPOINT_URL="$YIRANG_E2E_SQS_ENDPOINT"
export RESULT_QUEUE_URL="$YIRANG_E2E_QUEUE_RESULTS"
export DEVICE_QUEUES="$(jq -cn --arg url "$YIRANG_E2E_QUEUE_PC001" \
  '[{name:"pc-001",group:"kiosk",url:$url}]')"
mkdir -p build/out
export RESULT_HISTORY_PATH="$PWD/build/$COMPOSE_PROJECT_NAME-results.json"
(cd RestAPI && go build -o ../build/out/yirang-api ./cmd/api)
./build/out/yirang-api
```

다른 터미널에서 `curl -fsS http://127.0.0.1:8080/readyz`와 `curl -fsS http://127.0.0.1:8080/api/v1/commands`로 확인하십시오. `readyz`는 등록 큐 수와 결과 큐 지정 여부를 보여 줍니다. 실제 명령 수신에는 기기 Agent가 필요합니다. 시험이 끝나면 서버를 Ctrl+C로 종료하고 시작했던 셸에서 `./tests/e2e/stack.sh down`으로 전용 스택을 정리하십시오.

## 환경변수

| 변수 | 기본값 | 동작 |
|---|---|---|
| `BIND_ADDRESS`, `PORT` | `127.0.0.1`, `8080` | 수신 주소와 1~65535 사이의 포트 |
| `DEVICE_QUEUES` | 필수 | 하나 이상의 기기를 담은 JSON 배열 |
| `AWS_REGION` | `us-east-1` | SQS 리전 |
| `AWS_ENDPOINT_URL` | 미지정 | SQS 호환 서비스 주소. AWS 사용 시 생략합니다. |
| `RESULT_QUEUE_URL` | 미지정 | 공유 결과 큐. 기기 큐와 같은 URL을 거부합니다. |
| `RESULT_HISTORY_PATH` | 사용자 설정 디렉터리 아래 `yirang-rollout/results-<해시>.json` | 해시는 엔드포인트와 결과 큐 URL로 계산합니다. |
| `RESULT_BATCH_SIZE` | `10` | 한 번에 수신할 최대 보고 수. 1~10입니다. |
| `RESULT_WAIT_SECONDS` | `1` | 결과 큐 대기 시간. 0~20초입니다. |
| `READ_TIMEOUT_SECONDS`, `WRITE_TIMEOUT_SECONDS` | `15`, `30` | HTTP 읽기와 쓰기 제한 시간 |
| `REQUEST_TIMEOUT_SECONDS` | `20` | 요청 처리 시한. 큐 대기와 네트워크 재시도를 고려하십시오. |
| `SHUTDOWN_TIMEOUT_SECONDS` | `10` | SIGTERM·SIGINT 이후 진행 중인 요청의 종료를 기다리는 시간 |
| `LOG_LEVEL` | `INFO` | `slog` 로그 수준. 표준 출력에 JSON으로 기록합니다. |

`DEVICE_QUEUES`의 `name`과 `url`은 각각 필수이고 중복할 수 없습니다. `group`은 선택입니다. 기기 목록을 변경한 뒤 서버를 재시작하십시오. 운영 예시의 URL과 `sender_id`는 모두 자리표시자입니다.

```json
[
  {
    "name": "kiosk-seoul-001",
    "group": "kiosk",
    "url": "https://sqs.ap-northeast-2.amazonaws.com/000000000000/yirang-kiosk-001",
    "sender_id": "AROAEXAMPLEDEVICE01"
  }
]
```

운영에서는 기기별 IAM 역할과 `sender_id`를 지정하십시오. 이 옵션은 모든 기기에 서로 다른 ID를 넣거나 전체를 생략해야 합니다. SQS가 제공한 [SenderId 시스템 속성](https://docs.aws.amazon.com/AWSSimpleQueueService/latest/APIReference/API_ReceiveMessage.html)에서 `:세션명`을 뗀 값과 보고의 `device_id`를 함께 대조합니다. `name`은 기기의 `device_id`와 같아야 합니다. 역할 변경 시 이전 발신자의 저장된 보고도 조회에서 제외될 수 있습니다. 검증을 끄면 호환 스택을 사용할 수 있으며 발신자와 기기의 대응을 보장하지 않습니다.

## HTTP 계약

| 경로 | 성공 | 용도 |
|---|---|---|
| `GET /healthz` | 200 | 서버 생존 확인 |
| `GET /readyz` | 200 | 등록된 기기 큐 수와 결과 큐 설정 여부 |
| `GET /api/v1/commands` | 200 | 지원 명령 이름 8개 |
| `POST /api/v1/deployments` | 202 | 준비된 파일 목록을 `download_version`으로 발행 |
| `POST /api/v1/commands` | 202 | 명령별 `payload`를 검증하고 발행 |
| `GET /api/v1/results` | 200 | 새 결과 수집 또는 이미 수집한 기록 조회 |

POST에는 `Content-Type: application/json`과 JSON 객체 하나가 필요합니다. 문자 인코딩 등의 미디어 타입 매개변수는 허용합니다. 본문은 UTF-8이어야 하며 다른 인코딩은 400으로 거부합니다. Agent가 정확히 표현할 수 없는 64비트 범위 밖의 정수(`-9223372036854775808` 미만 또는 `18446744073709551615` 초과)도 400으로 거부합니다. 요청 본문과 최종 직렬화한 큐 봉투는 각각 1MiB 이내여야 하며, 봉투를 포함한 객체·배열 중첩 한도는 32단계입니다. [SQS 메시지 제한](https://docs.aws.amazon.com/AWSSimpleQueueService/latest/SQSDeveloperGuide/quotas-messages.html)보다 작게 설정한 큐라면 해당 큐의 상한도 적용됩니다.

`group`을 생략하거나 빈 문자열을 주면 모든 등록 큐가 대상입니다. 명시적인 `null`, 문자열 이외 타입과 NUL 문자를 거부합니다. 두 POST 경로 모두 최상위 필드 이름이 대소문자만 다르거나 중복되면 400을 반환합니다. Agent는 봉투의 `target_group`을 자체 설정과 다시 대조합니다.

### 다운로드 요청

CLI가 S3에 파일과 매니페스트를 게시하고 파일마다 임시 URL을 발급합니다. 아래는 구조 설명용 예시이며 URL과 서명은 실제로 사용할 수 없습니다.

```json
{
  "release_id": "release_001",
  "request_id": "publish-001",
  "group": "kiosk",
  "artifacts": [
    {
      "install_path": "app.exe",
      "size_bytes": 3,
      "sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "download_url": "https://example-bucket.s3.ap-northeast-2.amazonaws.com/releases/release_001/app.exe?X-Amz-Date=20261225T000000Z&X-Amz-Expires=3600&X-Amz-Signature=EXAMPLE"
    }
  ]
}
```

- `release_id`는 예약 이름을 제외한 단일 디렉터리 이름입니다. 파일 목록은 비어 있을 수 없습니다. `install_path`는 `/`로 구분한 릴리스 내부 경로입니다. 절대 경로, 상위 이동, Windows 예약 이름, 대소문자가 다른 중복 경로와 파일·폴더 충돌을 거부합니다.
- `sha256`은 64자리 16진수입니다. `size_bytes`는 선택입니다. API는 HTTP(S) URL의 구조와 서명 관련 쿼리 필드를 검사합니다. Agent가 저장소 출처와 객체 경로, 유효 기간과 파일 해시를 확인하고 S3가 서명을 검증합니다.
- 다운로드가 성공한 기기만 적용하십시오. `POST /api/v1/deployments`만으로 실행 중인 서비스를 중단하지 않습니다.

### 명령 요청

```bash
curl -fsS -H 'Content-Type: application/json' \
  -d '{"command":"current_status","group":"kiosk","payload":{"request_id":"probe-01"}}' \
  http://127.0.0.1:8080/api/v1/commands
```

| `command` | `payload` 필드 |
|---|---|
| `download_version` | `release_id`와 배포 요청과 같은 `artifacts` |
| `apply_version`, `rollback_version` | `release_id` |
| `update_configuration` | 활성 릴리스의 상대 `path`와 JSON 객체 `values`. `null`·배열·스칼라를 `values`로 사용할 수 없습니다. |
| `current_status`, `restart_service`, `clean_old_version`, `reboot_device` | 추가 필드가 필요하지 않습니다. 빈 객체를 사용할 수 있습니다. |

파괴적 명령의 대화형 확인은 CLI에서 수행합니다. API를 직접 호출하면 별도 확인 없이 발행되므로 대상과 명령을 확인하십시오.

`request_id`는 배포 요청에서는 최상위, 명령 요청에서는 `payload`에 넣습니다. 명령의 `payload` 안에서는 `request_id`를 소문자로 한 번만 지정합니다. 생략 시 상태 변경 명령에 서버가 생성합니다. 직접 지정하면 ASCII 영문·숫자·밑줄·하이픈 1~96자여야 합니다. 전송 결과가 불확실한 요청을 재시도할 때만 같은 ID와 같은 본문을 사용하십시오. CLI에서는 `command`에 `--request_id`를 지정합니다. 서버가 ID를 생성했다면 오류 응답의 `error.request_id`에서 확인할 수 있습니다. Agent의 중복 방지는 최초 처리부터 15일간 유효하고, `latest`는 120일간 수집한 이력에서 중복을 구분합니다. 15일이 지난 뒤에도 새 작업, 새 서명 URL, 변경한 값에는 항상 새 ID를 사용하십시오. `current_status`는 매번 새 상태를 읽습니다.

발행에 성공하면 `success: true`와 `data`가 반환됩니다. `data`에는 `command`, `targeted`, `published`, `deliveries`가 들어갑니다. 요청 ID가 있으면 `request_id`, 배포 요청이면 `release_id`도 포함됩니다. 대상별로 `queue`, `queue_url`과 성공 시 `message_id`, 실패 시 `error`가 있습니다.

**하나 이상의 큐에서 발행을 확인하면 202입니다.** SQS가 성공 응답을 보내도 메시지 ID가 없거나 공백뿐이면 해당 큐는 `published`에 포함하지 않습니다. 모든 큐의 발행을 확인하지 못하면 502 `PUBLISH_FAILED`를 반환합니다. 응답만 유실됐을 수 있으므로 재시도 전에 요청 ID로 결과를 확인하십시오. 부분 실패는 `published < targeted`로 판정합니다.

### 결과와 이력

```bash
curl -fsS 'http://127.0.0.1:8080/api/v1/results'
curl -fsS 'http://127.0.0.1:8080/api/v1/results?view=latest'
curl -fsS 'http://127.0.0.1:8080/api/v1/results?view=history&device_id=pc-001&limit=25&offset=0'
```

- 쿼리가 없으면 실제 큐를 읽고 저장을 마친 뒤 수신 확인합니다. 저장이 실패하면 수신 확인을 보류합니다. 일괄 삭제 응답에 요청한 항목이 빠지면 서버가 오류를 기록하고 이미 저장한 결과를 반환합니다. 재전달된 결과는 SQS 메시지 ID로 중복을 제거합니다.
- 보고의 `success`는 필수 불리언입니다. `false`도 유효하며, 누락·`null`을 비롯한 잘못된 보고와 신원 불일치는 `skipped`에 포함하고 소비합니다.
- `view=latest`는 기기별 최신 보고를, `view=history`는 수집한 보고를 최신순으로 반환합니다. 이 두 요청은 큐를 읽지 않습니다. 쿼리가 있으면 `view`가 필요하며 `device_id`, `limit`(1~1000, 기본 100), `offset`(0 이상)을 함께 사용할 수 있습니다. `more`가 참이면 반환된 수만큼 `offset`을 늘립니다.
- `data.count`와 `data.reports`를 확인하십시오. 빈 결과는 `.data.reports[]?`로 안전하게 순회할 수 있습니다. 각 보고는 `received_at`, 선택적인 `request_id`, `device_id`, `group`, `command`, `success`, `detail`을 포함합니다. 상태 조회의 `detail`은 JSON 문자열입니다.
- `latest`는 같은 기기·명령·요청 ID의 지연된 중복 결과가 성공을 덮어쓰지 않게 합니다. 이전 실패 뒤에 성공한 결과는 반영합니다. 같은 ID로 상태를 여러 번 조회하면 가장 최근에 수집한 상태가 표시됩니다.
- 단일 서버 프로세스가 이력 파일 하나를 관리합니다. 수집 이후 120일이 지난 기록은 수집·조회 시 정리합니다. 환경별 경로와 파일 접근 권한을 분리하고, 파일 이동·백업 전에 서버를 중지하십시오.

### 오류 처리

```json
{"success":false,"error":{"code":"BAD_REQUEST","message":"..."}}
```

요청 ID가 있는 명령의 발행을 어느 큐에서도 확인하지 못하면 `error.request_id`에 그 ID를 함께 반환합니다. SQS가 명령을 받은 뒤 응답만 유실됐을 수 있습니다. 결과를 먼저 조회하고, 다시 보낼 때는 이 ID와 같은 본문을 사용하십시오. 새 ID로 보내면 같은 작업이 두 번 실행될 수 있습니다. CLI에서는 처음과 같은 명령에 `--request_id <ID>`를 붙입니다. `deploy`와 `download_version`에는 이 옵션을 쓸 수 없으므로 처음과 같은 `--target_group`을 지정해 `command download_version <릴리스 ID>`로 새로 요청하십시오.

| HTTP | 대표 코드 | 확인할 항목 |
|---|---|---|
| 400 | `BAD_REQUEST`, `UNSUPPORTED_COMMAND` | UTF-8 여부, JSON 형식, 정수 범위, 그룹, ID, 중첩 깊이와 명령별 필드 |
| 404 | `NO_TARGETS` | 그룹과 등록 목록 |
| 405 | `METHOD_NOT_ALLOWED` | 허용된 메서드. `results`는 GET만 수락합니다. |
| 413 | `REQUEST_TOO_LARGE` | 원본 본문과 이스케이프를 포함한 최종 봉투 크기 |
| 415 | `UNSUPPORTED_MEDIA_TYPE` | `Content-Type` |
| 499, 504 | `CLIENT_CLOSED`, `TIMEOUT` | 클라이언트 종료와 처리 시한 |
| 500 | `INTERNAL` | 서버 기록, 이력 파일 쓰기 권한, 큐 연결 상태 |
| 502, 503 | `PUBLISH_FAILED`, `NO_RESULT_QUEUE` | 발행이 확인된 대상 없음(`error.request_id` 확인) 또는 결과 수집용 큐 미지정 |

## 검증

```bash
cd RestAPI
gofmt -l .
go vet ./...
go build ./...
go test -race -count=1 ./...
```

일반 Go 검증에 AWS 자격증명은 필요하지 않습니다. [계약 데이터](../tests/contract.json)는 C++와 Go가 함께 사용합니다. [통신 시험](../tests/e2e/transport.py)은 로컬 API와 Agent 실행 파일로 일시 오류 재시도, 처리 중인 요청의 종료와 제한 시간 초과를 확인합니다.
