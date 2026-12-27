# yirang-rollout

개발자 PC에서 키오스크에 파일을 배포하고 서비스를 교체합니다. **`deploy`로 파일을 내려받게 한 뒤 `apply_version`으로 적용 시점을 지정합니다.** 새 서비스가 시작되지 않거나 준비 확인에 실패하면 Agent가 직전 정상 릴리스를 복구하고 다시 확인합니다. 최초 설치처럼 복구할 버전이 없는 경우에는 실패를 보고합니다.

| 실행 단위 | 책임 | 필요한 권한 |
|---|---|---|
| [`yirang`](DeployCLI) · C++23 | 파일과 SHA-256 목록 게시, 임시 다운로드 URL 발급, REST 호출 | 배포 버킷의 릴리스와 매니페스트 읽기·쓰기 |
| [`RestAPI`](RestAPI/README.md) · Go | 기기·그룹 선택, 명령 발행, 결과 수집·보관 | 기기 큐 발행, 결과 큐 수신·삭제 |
| [`yirang-agent`](YirangAgent) · C++23 | 자기 큐 소비, 다운로드·설치·준비 확인·복구, 처리 결과 발행 | 자기 큐 수신·삭제, 결과 큐 발행 |

```mermaid
sequenceDiagram
    participant C as CLI
    participant S as S3
    participant A as 로컬 REST API
    participant Q as 기기별 SQS
    participant D as 기기 Agent
    participant R as 결과 SQS
    C->>S: 파일과 매니페스트 게시
    C->>A: deploy · 릴리스 ID와 서명 URL
    A->>Q: download_version
    Q-->>D: 명령 수신
    D->>S: 서명 URL로 파일 읽기
    D->>R: 다운로드 검증 결과
    C->>A: results
    A->>R: 수신 후 로컬 저장, 수신 확인
    A-->>C: 기기별 처리 결과
    C->>A: apply_version
    A->>Q: 적용 명령
    Q-->>D: 명령 수신
    D->>D: 설치 검증, 교체, 준비 확인, 필요 시 복구
    D->>R: 적용 결과
```

> **운영 전제**  REST API에는 인증이 없습니다. 신뢰하는 개인 개발자 PC에서 `127.0.0.1`로만 사용하십시오. 같은 호스트에서 접근할 수 있는 다른 사용자와 프로세스도 명령을 발행할 수 있습니다. CLI의 `api_token`은 이 서버의 접근을 통제하지 않습니다. 외부 공개와 공용 호스트 사용에는 별도의 인증·권한 설계가 필요합니다.

## 빠른 검증

저장소 루트에서 시작합니다. C++23을 지원하는 컴파일러, CMake 3.21 이상, Ninja, Git, vcpkg, Go 1.26.4 이상이 필요합니다. 서브모듈과 vcpkg 의존성을 처음 받으려면 네트워크 연결이 필요합니다. `VCPKG_ROOT`의 기본 경로는 `$HOME/vcpkg`입니다.

```bash
git submodule update --init --recursive
./build.sh -j4
(cd RestAPI && go build -o ../build/out/yirang-api ./cmd/api)
./build/out/yirang --version
(cd build && ctest --output-on-failure)
(cd RestAPI && gofmt -l . && go vet ./... && go build ./... && go test -race -count=1 ./...)
```

`gofmt -l .`의 출력도 비어 있어야 합니다. 기본 CTest에서는 외부 연결이 필요한 S3·SQS 시험 두 건을 건너뜁니다. macOS와 Linux에서 아래 명령을 실행하면 실제 바이너리와 로컬 스택을 이용해 검증할 수 있습니다.

```bash
python3 tests/e2e/transport.py build/out/yirang-api build/out/yirang-agent
export COMPOSE_PROJECT_NAME="yr-local-$(id -u)-$$"
./tests/e2e/run_integration.sh
./tests/e2e/run_scenarios.sh
./tests/e2e/stack.sh down
```

- 테스트용 Docker Compose, Python 3, `jq`, `curl`, `lsof`, Go가 필요합니다. 루프백 포트 8333, 9324, 18099를 비워 두십시오. API 포트는 `YIRANG_E2E_API_PORT`로 바꿀 수 있습니다.
- `transport.py`는 임시 포트에서 큐 호출별로 503 응답을 두 번 돌려주고 재시도와 종료 시한을 확인합니다. 실제 AWS 계정은 사용하지 않습니다.
- `run_scenarios.sh`는 지정된 로컬 시험 큐를 비우고 실제 서비스 프로세스를 종료·재시작합니다. **전용 스택과 일반 사용자 계정**을 사용하십시오. 재부팅 권한 거부를 확인하기 때문에 root 실행은 차단합니다. `--measure`는 별도의 성능 측정 모드입니다.
- 시험이 중단되면 같은 셸에서 `./tests/e2e/stack.sh down`을 실행하십시오. 이 명령은 해당 Compose 프로젝트의 컨테이너와 볼륨을 제거합니다. 실행별 로그와 상태 파일은 `build/e2e-workspace-*/` 아래에 남습니다.
- `./build.sh --debug`로 Debug 빌드를 지정할 수 있습니다. 의존성 변경 후 `./build.sh --clean -j4`를 사용하면 `build/`의 기존 패키지와 로그까지 삭제됩니다.

## 배포 준비

### 1. 큐와 버킷

기기마다 명령 큐 하나를 만들고 결과 큐 하나를 공유합니다. 세 프로그램은 같은 AWS 리전과 이름을 사용해야 합니다. S3와 SQS가 다른 리전이면 Agent에 `queue_region`을 별도로 설정하십시오. S3 버킷은 비공개로 두고 각 주체의 AWS 자격증명을 분리합니다.

| 주체 | 허용 범위 |
|---|---|
| CLI | 대상 버킷의 `releases/*`와 `manifests/*`에 `s3:PutObject`와 `s3:GetObject`. 서명 발급 주체의 읽기 권한이 필요합니다. |
| API | 등록한 명령 큐의 `sqs:SendMessage`, 결과 큐의 `sqs:ReceiveMessage`와 `sqs:DeleteMessage` |
| Agent | 자기 명령 큐의 `sqs:ReceiveMessage`와 `sqs:DeleteMessage`, 결과 큐의 `sqs:SendMessage` |

[큐 템플릿](packaging/aws/queues.yml)은 표준 큐 하나와 그 큐 전용 DLQ를 만듭니다. 각 명령 큐와 결과 큐에 따로 적용하십시오. `QueueName`은 1~76자의 영문·숫자·하이픈·밑줄이며, `SenderRoleArns`와 `ReceiverRoleArn`에는 실제 IAM 역할 ARN을 지정합니다. 명령 큐에는 API와 그 기기 역할을, 결과 큐에는 기기 역할 목록과 API 역할을 각각 발신자와 수신자로 지정합니다.

템플릿의 기본값은 가시성 제한 300초, 보관 기간 원본 4일과 DLQ 14일, 최대 수신 횟수 5회입니다. 서버 측 암호화와 TLS 정책이 설정됩니다. 삭제·교체 시 큐와 정책을 보존하므로 이전 리소스도 관리 대상입니다. 운영 전에 [SQS 권한 설계](https://docs.aws.amazon.com/AWSSimpleQueueService/latest/SQSDeveloperGuide/sqs-least-privilege-policy.html)와 [CloudFormation 큐 옵션](https://docs.aws.amazon.com/AWSCloudFormation/latest/TemplateReference/aws-resource-sqs-queue.html)을 대조하십시오.

### 2. 개발자 PC

기기 목록은 API가 관리합니다. 아래 예시의 큐 URL과 역할 ID, 기기 ID를 실제 등록값으로 바꾸고 API 전용 자격증명이 있는 셸에서 실행하십시오. `sender_id`는 결과 큐 발신자 검증용 IAM 고유 ID이며 ARN이나 세션 이름을 넣지 않습니다.

```bash
export AWS_REGION=ap-northeast-2
export DEVICE_QUEUES='[{"name":"kiosk-seoul-001","group":"kiosk","url":"https://sqs.ap-northeast-2.amazonaws.com/000000000000/yirang-kiosk-001","sender_id":"AROAEXAMPLEDEVICE01"}]'
export RESULT_QUEUE_URL="https://sqs.ap-northeast-2.amazonaws.com/000000000000/yirang-results"
export BIND_ADDRESS=127.0.0.1
./build/out/yirang-api
```

다른 셸에서 `curl -fsS http://127.0.0.1:8080/readyz`로 등록 정보를 확인합니다. 이 경로는 AWS 권한과 실제 큐 접근 성공까지 확인하지 않습니다. [API 설정과 계약](RestAPI/README.md)에 결과 저장 경로와 조회 옵션이 있습니다.

CLI는 [설정 예시](DeployCLI/yirang_deploy_configurations.sample.json)를 로컬 파일로 복사해 사용합니다. `s3_bucket`, `s3_region`, `target_group`, 업로드할 파일 경로를 채웁니다. `control_plane_url`은 로컬 REST API의 주소입니다. `target_group`을 비우면 등록된 모든 기기에 발행됩니다.

명령행 그룹 옵션은 `--target_group kiosk`처럼 밑줄로 씁니다. 등록되지 않은 옵션, 값이 빠진 옵션, 값을 여러 번 지정한 옵션은 발행 전에 거부합니다. 이력은 `yirang results history`로 조회합니다.

```bash
mkdir -p "$HOME/.config/yirang"
cp -n DeployCLI/yirang_deploy_configurations.sample.json "$HOME/.config/yirang/cli.json"
```

### 3. 기기

[Agent 설정 예시](YirangAgent/yirang_agent_configurations.sample.json)의 값은 예시 전용입니다. 설치 패키지가 배치한 `agent.json`에서 기기별 값을 편집하고 설치 경로와 권한은 유지하십시오.

| 설정 | 확인 사항 |
|---|---|
| `device_id`, `group` | API의 `name`, `group`과 동일하게 지정합니다. 기기에서도 대상 그룹을 대조합니다. |
| `queue_url`, `result_queue_url` | 자기 명령 큐와 공유 결과 큐를 각각 지정합니다. 명령 큐와 결과 큐가 같으면 시작을 거부합니다. |
| `s3_bucket`, `s3_region` | CLI와 일치시킵니다. 운영 AWS에서는 `s3_endpoint`와 `queue_endpoint`를 비웁니다. `queue_endpoint`와 `queue_region`은 비어 있으면 각각 `s3_endpoint`와 `s3_region`을 따릅니다. `queue_url`은 필수입니다. |
| `version_root`, `service_root` | 서로 독립적인 쓰기 가능한 경로를 사용합니다. 중첩과 링크를 통한 경로 중복을 피하십시오. |
| `service.executable`, `service.arguments` | 활성 릴리스 기준 상대 실행 파일명과 문자열 배열입니다. CLI는 파일의 마지막 이름만 설치 경로로 사용합니다. 같은 이름이 두 번 포함된 묶음은 거부합니다. |
| `health` | `process`, `tcp`, `http` 중 선택합니다. HTTP는 실제 준비 상태를 나타내는 호스트·포트·경로·예상 코드를 사용합니다. |
| `service.watchdog_enabled` | 배포용 기본 설정은 `false`입니다. 켜면 실행 중 비정상 종료를 감시합니다. 60초 내 3회 재시작 후 다음 장애에서 정상 복구판으로 한 번 전환을 시도합니다. |
| `poll_wait_seconds`, `visibility_timeout_seconds` | 기본 20초와 300초입니다. 가시성 제한은 가장 긴 다운로드, 중지, 준비 검사, 실패 복구와 결과 보고까지 고려해 정합니다. |

로컬 실행 시 `./build/out/yirang-agent --config_path /경로/agent.json`을 사용합니다. 기기에서는 서비스 계정으로 SQS에 접근할 수 있어야 합니다. 서비스에는 Agent의 AWS 환경 자격증명을 넘기지 않습니다. Agent가 담당할 프로그램은 신뢰하는 바이너리여야 하며 포그라운드에서 실행해야 합니다.

## 배포와 복구

### 첫 배포

CLI 전용 S3 자격증명을 사용하는 셸에서 작업합니다. 기기 설정의 `service.executable`이 `app.exe`이고 같은 그룹의 단일 기기가 등록된 예입니다. 경로와 그룹을 실제 값으로 변경하십시오.

```bash
cli=./build/out/yirang
cfg="$HOME/.config/yirang/cli.json"
"$cli" command current_status --config_path "$cfg" --target_group kiosk
"$cli" results --config_path "$cfg" --output_format json
```

상태 응답에 예상한 기기 ID가 보이면 파일을 게시합니다.

```bash
publication=$("$cli" deploy --config_path "$cfg" --target_group kiosk \
  --upload_file_list ./dist/app.exe,./dist/app.json --output_format json) &&
release_id=$(printf '%s' "$publication" | jq -er '.data.release_id') &&
printf '%s\n' "$publication" | jq '.data | {release_id,request_id,targeted,published}'
```

**큐 발행과 기기 적용은 별도 단계입니다.** CLI의 종료 코드가 0인지 확인하고 `targeted`와 `published`를 대조합니다. 일부 큐에서만 발행을 확인하면 CLI는 실패 코드로 종료합니다. 확인하지 못한 큐에도 명령이 전달됐을 수 있으므로, 다시 보내기 전에 결과를 먼저 확인합니다. `--output_format json`을 사용하면 진단은 표준 오류로 나가고 응답은 표준 출력에서 읽을 수 있습니다.

```bash
"$cli" results --config_path "$cfg" --output_format json |
  jq '.data.reports[]? | {device_id,request_id,command,success,detail}'
```

각 기기에 대해 발행 시 받은 `request_id`의 `download_version` 성공을 확인할 때까지 새 결과를 수집합니다. 결과 큐는 한 번에 최대 10건씩 읽습니다. 대상 기기가 모두 준비되면 적용을 요청합니다.

```bash
"$cli" command apply_version "$release_id" --config_path "$cfg" --target_group kiosk --output_format json
"$cli" results --config_path "$cfg" --output_format json
"$cli" results latest --config_path "$cfg" --output_format json
"$cli" results history --config_path "$cfg" --output_format json
```

적용 요청에서 받은 새 `request_id`로 `apply_version` 성공을 확인합니다. `results`는 새 결과를 로컬에 저장한 뒤 큐에서 수신 확인합니다. `latest`와 `history`는 이미 수집한 기록을 조회합니다. 120일은 수집 시점부터 계산합니다. 조회하지 않은 결과는 큐 보관 기간이 지나면 사라질 수 있으므로 정기적으로 수집하십시오.

### 명령 8종

표의 인자는 `yirang command` 뒤에 넣고 `--config_path`와 `--target_group`을 지정합니다.

| 인자 | 동작 |
|---|---|
| `current_status` | 기기 ID, 캐시 목록, 디스크 용량과 하드웨어 동시성 정보를 조회합니다. |
| `download_version <id>` | 게시된 `manifests/<id>.json`을 다시 읽고 새 서명 URL로 다운로드를 요청합니다. |
| `apply_version <id>` | 캐시를 다시 검증하고 적용합니다. 같은 설치 파일과 정상 프로세스가 확인되면 PID를 유지합니다. |
| `rollback_version <id>` | 보존된 설치본으로 복귀합니다. 복귀 대상이 기동·준비 확인에 실패하면 직전에 정상 동작한 서비스를 다시 기동합니다. |
| `update_configuration app.json --config_values '{"label":"new"}'` | 활성 릴리스에 있는 JSON 객체를 재귀 병합합니다. 변경 사항은 다음 서비스 기동에 반영됩니다. |
| `restart_service` | 활성 서비스만 재시작하고 준비 상태를 확인합니다. 실패해도 다른 버전으로 전환하지 않습니다. |
| `clean_old_version --confirm clean_old_version` | **다운로드 캐시 전체**를 정리합니다. 활성 서비스와 설치본은 유지됩니다. |
| `reboot_device --confirm reboot_device` | 권한이 있을 때 1분 뒤 기기 재부팅을 예약합니다. 성공 응답은 예약 결과입니다. |

마지막 두 명령은 대화형으로 명령명을 입력하거나 위와 같이 명시적으로 승인해야 합니다. 기본 Linux 설치 계정에는 재부팅 권한이 없습니다. 일반적인 배포를 위해 Agent에 관리자 권한을 부여하지 마십시오.

### 같은 요청 다시 보내기

큐가 명령을 받았는지 확인하지 못했다면 결과를 먼저 조회합니다. 결과가 없는 기기가 있으면 처음과 같은 인자에 `--request_id`를 붙여 다시 보냅니다. ID는 발행 오류나 응답에 표시됩니다.

```bash
"$cli" command apply_version "$release_id" --config_path "$cfg" --target_group kiosk --request_id "$request_id"
```

- 명령을 이미 처리한 기기는 다시 실행하지 않고 저장한 결과를 보고합니다. 실패한 결과도 그대로 보고하므로, 실패한 작업을 다시 실행하려면 이 옵션 없이 새로 요청합니다.
- 새 작업에는 이전 ID를 쓰지 마십시오. 기기는 처음 처리한 때부터 15일간 ID와 내용을 대조합니다. 내용이 같으면 실행하지 않고, 다르면 거부합니다.
- `deploy`와 `download_version`은 실행할 때마다 URL을 새로 서명하므로 이 옵션을 거부합니다. 발행을 확인하지 못했다면 처음과 같은 `--target_group`을 지정해 `command download_version <릴리스 ID>`로 새로 요청합니다. 그룹이 비어 있으면 등록된 모든 기기에 발행됩니다. `deploy`는 파일을 올린 뒤 요청이 실패하면 릴리스 ID와 대상 그룹을 넣은 이 명령을 오류에 표시합니다.
- CLI가 API의 응답을 받지 못하면 ID가 표시되지 않습니다. 이 경우까지 대비하려면 처음 보낼 때 새 ID를 직접 지정합니다. 영문·숫자·밑줄·하이픈 1~96자를 사용할 수 있습니다.

### 운영 중 문제가 생기면

| 증상 | 대응 |
|---|---|
| URL이 만료되거나 서명 확인 실패 | 버킷·리전, 엔드포인트, 기기 시각과 서명자 자격증명을 확인합니다. `command download_version <id>`로 새 URL을 발급합니다. 기본 수명은 1시간이며 [임시 자격증명 만료](https://docs.aws.amazon.com/AmazonS3/latest/userguide/using-presigned-url.html)가 더 빠를 수 있습니다. |
| 다운로드가 `Timeout was reached`로 실패 | 저장소에 5초 안에 연결하지 못했거나 파일 하나를 300초 안에 받지 못했습니다. 10 Mbps 회선에서는 약 375 MB가 넘는 파일을 받을 수 없습니다. 저장소 연결과 회선 속도를 확인합니다. Agent는 파일마다 세 번까지 시도하며, 그동안 다른 명령과 Agent 종료는 기다립니다. |
| 설치 파일·해시 불일치 | 기존 서비스를 유지하고 캐시를 다시 내려받습니다. `.yirang-checksums.json`은 Agent가 관리합니다. 수동으로 변경하지 마십시오. |
| 서비스가 준비되지 않음 | `service.startup_timeout_seconds` 안에 준비 검사와 프로세스 생존 확인을 마쳐야 합니다. `health.timeout_ms`가 더 길어도 기한 뒤에 도착한 HTTP 200 응답은 실패로 처리합니다. 결과의 `detail`에서 복구 여부를 확인하고, 최초 배포라면 실행 파일·인자·준비 확인 설정을 수정한 뒤 새 요청으로 재시도합니다. |
| `cannot record the stop` 또는 `the runtime record belongs to a different instance` | Agent가 중지를 요청하기 전에 작업을 중단했습니다. `runtime.json`을 삭제하지 말고 서비스 경로의 쓰기 권한과 여유 공간, 기록된 PID와 시작 시각이 실제 프로세스와 일치하는지 확인하십시오. |
| `service.executable` 오류로 명령이 거부됨 | 재시작할 때는 현재 릴리스에, 적용하거나 롤백할 때는 전환할 릴리스에 이 파일이 있어야 합니다. 파일이 없으면 실행 중인 서비스를 중지하지 않고 거부합니다. 실행 파일 이름은 버전이 바뀌어도 유지하는 것이 안전합니다. 이름을 바꾼 새 릴리스가 준비되지 않으면 이전 릴리스에는 그 파일이 없어 자동으로 복귀하지 못합니다. 서비스가 내려가면 `service.executable`을 이전 이름으로 되돌리고 Agent를 재시작하십시오. |
| `health.port` 또는 `service.working_directory` 오류로 명령이 거부됨 | 실행 중인 서비스는 중지하지 않습니다. 기기의 `agent.json`을 고치고 Agent를 재시작한 뒤 새 요청으로 재시도합니다. 작업 폴더는 릴리스 밖의 절대 경로가 안전합니다. 릴리스 안의 폴더가 필요하면 `<service_root>/current/<폴더>`의 절대 경로를 적고, `service_root`도 절대 경로이면 앞부분을 똑같이 적습니다. 이 폴더는 전환할 릴리스에도 있어야 합니다. CLI로 올린 릴리스에는 하위 폴더가 없고, 앱이 실행 중에 만든 폴더는 다음 릴리스로 옮겨지지 않습니다. `releases/<id>`를 직접 적으면 그 릴리스를 다시 적용할 때 서비스가 내려간 채 남을 수 있습니다. `current` 링크를 만들 수 없는 기기에서는 릴리스 밖의 폴더만 사용할 수 있습니다. |
| `.staging-discard-*` 폴더가 남음 | 앱이 만든 파일의 권한 때문에 Agent가 지우지 못한 이전 폴더입니다. 서비스 실행에는 쓰이지 않습니다. 디스크를 비우려면 권한을 확인하고 직접 삭제하십시오. |
| 이전 설치본이 정리됨 | 해당 릴리스를 `download_version`으로 다시 받고 성공 확인 후 `apply_version`을 요청합니다. |
| 복구용 설치본과 새 캐시의 내용이 다름 | 자동 복구에 쓰는 설치본을 보존하기 위해 교체를 거부합니다. 보관한 설치본으로 돌아가려면 `rollback_version`을, 변경한 파일을 배포하려면 새 릴리스 ID를 사용하십시오. |
| 같은 ID로 교체 중 준비 확인 결과를 저장하지 못함 | 저장 공간과 쓰기 권한을 복구하십시오. 서비스가 실행 중이면 같은 캐시로 `apply_version`을 다시 요청하고, 종료됐다면 Agent를 재시작해 복구 결과를 확인하십시오. 교체가 확정될 때까지 다른 릴리스로 전환할 수 없습니다. |
| 발행 오류에 `no queue confirmed the command` 또는 `publication was not confirmed`가 표시됨 | 큐가 명령을 받았지만 응답만 유실됐을 수 있습니다. 오류나 응답에 표시된 `request_id`의 결과를 먼저 확인합니다. 다시 보낼 때는 [같은 요청 다시 보내기](#같은-요청-다시-보내기)를 따르십시오. API를 직접 호출했다면 같은 `request_id`와 같은 본문을 사용합니다. |
| 명령이 중복 전달됨 | 상태 변경 요청의 ID와 내용을 15일간 대조합니다. 같은 ID로 다른 내용을 보내지 마십시오. 실행 여부가 불확실한 재부팅·정리는 기기 상태를 먼저 확인합니다. |
| 결과 누락 | 등록한 이름과 기기 ID, 발신자 ID, 결과 큐, 보관 기간과 API의 이력 파일 쓰기 권한을 확인합니다. 결과 보고 전송 실패만으로 명령을 다시 실행하지 않습니다. |
| DLQ에 메시지가 쌓임 | 원본 큐·기기 로그·요청 ID·실패 사유를 대조합니다. 만료 URL은 다시 발급하고, 복구가 확인된 메시지만 [재처리 절차](https://docs.aws.amazon.com/AWSSimpleQueueService/latest/SQSDeveloperGuide/sqs-configure-dead-letter-queue-redrive.html)에 따라 처리합니다. |

Agent는 잘못된 봉투나 영구 오류를 보고한 뒤 소비합니다. 일시 실패는 재수신 대상이며 같은 메시지가 연속으로 5회 실패하면 소비를 끝냅니다. DLQ에는 수신 확인이 되지 않아 큐의 재전달 한도에 이른 메시지가 들어갑니다. 실패 보고 수와 DLQ 메시지 수는 일치하지 않을 수 있습니다.

### 디스크와 설정의 수명

| 경로 | 내용 |
|---|---|
| `<version_root>/<id>/` | 다운로드 원본과 검증 목록 |
| `<service_root>/releases/<id>/` | 설치된 서비스 파일과 설치 시 확인한 해시 목록. 설정 병합은 이 사본만 바꿉니다. |
| `<service_root>/state.json` | 활성판, 이전판, 자동 복구 후보, 기동·복구 진행 상태 |
| `<service_root>/runtime.json` | 릴리스, 프로세스 ID, 시작 시각, 부팅 식별자와 중지 진행 여부 |
| `<service_root>/commands.json` | 요청 지문과 처리 결과. 설치 경로가 없으면 실제 캐시 폴더의 부모에 `.<캐시 폴더명>.commands.json`을 기록합니다. |

캐시의 부모 폴더도 신뢰할 수 있는 계정만 쓰도록 설정하십시오. 같은 캐시에 `service_root`를 처음 지정하면 Agent는 설치 이력에 없는 요청 ID를 기존 캐시 이력에서도 확인합니다. 새 결과는 설치 경로에 기록합니다. 사용 중인 설치 경로를 옮기거나 해제할 때는 Agent를 중지하고 처리 이력도 함께 이관하십시오.

구버전에서 `version_root=.`을 사용했다면 캐시 내부의 `...commands.json`을, 링크로 캐시를 지정했다면 링크 옆의 이력 파일을 확인하십시오. 별도 구버전 이력이 남아 있으면 Agent가 시작을 보류합니다. 원본을 백업하고 대상 파일이 없을 때만 실제 캐시 폴더 옆의 이력 경로로 옮기십시오. 양쪽에 파일이 있으면 덮어쓰지 말고 요청 ID별 내용과 결과를 대조해 보존하십시오.

Agent는 두 저장 경로를 잠급니다. 같은 경로를 공유하는 Agent를 중복 실행하지 마십시오. 서비스 설정을 변경한 뒤 같은 버전을 명시적으로 다시 적용하면 캐시의 원본 설정으로 돌아갈 수 있습니다. 영구적인 설정 변경은 다음 배포 파일에 반영하십시오. Agent가 중단된 뒤에는 남아 있는 서비스 프로세스를 확인해 인계하고, 적용 또는 복구가 미확정이면 준비 확인을 다시 수행합니다.

## 설치 패키지

### Linux

systemd가 있는 대상에서 사용합니다. Linux 빌드 환경에 CPack, `dpkg-dev`, `fakeroot`, RPM 빌드 도구가 있어야 합니다.

```bash
(cd build && cpack -G DEB && cpack -G RPM)
```

`build/packages/`에서 배포판에 맞는 패키지를 선택합니다. Debian 계열에서는 `sudo apt install ./build/packages/yirang-agent_0.1.0_amd64.deb`, RPM 계열에서는 `sudo dnf install ./build/packages/yirang-agent-0.1.0-1.x86_64.rpm`을 사용합니다. 대상 배포판의 런타임 라이브러리 호환성을 확인하십시오.

1. `/etc/yirang-agent/agent.json`의 기기 설정을 채웁니다. 소유자와 모드는 `root:yirang-agent`, `0640`을 유지합니다.
2. 서비스 계정에 기기별 권한을 제공합니다. 환경 파일이 필요하면 `/etc/yirang-agent/environment`를 root만 읽을 수 있게 관리합니다. 운영 자격증명을 소스와 JSON 예시에 넣지 마십시오.
3. 아래 명령으로 설치 상태를 확인하고 서비스를 활성화합니다.

```bash
sudo ./packaging/linux/verify.sh
sudo systemctl enable --now yirang-agent
systemctl is-active yirang-agent
sudo journalctl -u yirang-agent -n 50 --no-pager
```

상태는 `/var/lib/yirang-agent/`, 로그는 `/var/log/yirang-agent/`에 둡니다. 설정 변경 후에는 `sudo systemctl restart yirang-agent`를 실행합니다. 서비스는 `KillMode=process`로 Agent 재시작 시 기존 프로그램을 인계합니다. 큐에서 명령을 기다리던 Agent는 진행 중인 수신이 끝난 뒤 종료하므로 중지와 재시작에 20초 넘게 걸릴 수 있습니다. 패키지 제거 전에는 배포한 프로그램을 별도로 종료할지 확인하십시오. 제거 시 사용자 설정과 데이터가 남습니다.

배포한 프로그램은 호스트의 `/tmp`와 `/var/tmp`를 다른 프로세스와 함께 사용합니다. 다른 계정이 같은 이름의 파일이나 링크를 먼저 만들 수 있으므로, 프로그램은 임시 파일을 `mkstemp`처럼 배타적으로 생성해야 합니다. Agent를 재시작하거나 패키지를 갱신해도 임시 파일이 유지됩니다. 임시 폴더를 분리했던 이전 패키지에서 처음 갱신할 때는 실행 중인 프로그램의 임시 파일이 한 번 사라집니다. 갱신 직후 해당 기기에 `restart_service`를 실행하십시오.

### Windows x64

Visual Studio의 C++ 개발 환경과 vcpkg가 있는 개발자 명령 프롬프트에서 실행합니다. 정적 트리플릿 `x64-windows-static`을 사용합니다.

```bat
scripts\build.bat Release
ctest --test-dir build -C Release --output-on-failure
```

다중 구성 생성기의 산출물은 `build\out\Release\`에 있습니다. MSI는 [CI의 패키지 작업](.github/workflows/verify.yml)처럼 Linux의 `wixl`과 `msitools`로 만듭니다. Windows에서 생성한 `build/packaging/`의 `agent.json`, `version.txt`, `LICENSE.txt`, `THIRD-PARTY-NOTICES.txt`와 실행 파일을 같은 상대 경로로 옮긴 다음 `./packaging/windows/build.sh build build/out/Release/yirang-agent.exe`를 실행합니다.

관리자 권한으로 MSI를 설치한 후 `%ProgramData%\YirangRollout\agent.json`을 편집합니다. 서비스 모드에서 `data/` 상대 경로는 설정 파일 위치를 기준으로 합니다. `LocalService`가 필요한 SQS 권한과 네트워크에 접근할 수 있어야 합니다.

```powershell
Start-Service -Name YirangAgent
Get-Service -Name YirangAgent
```

Windows 서비스는 대화형 데스크톱을 제공하지 않습니다. 서비스는 자동 시작으로 등록되며, 사용자 설정과 데이터는 제거·재설치 때 보존됩니다. 실기에서 설치 ACL과 서비스 계정 접근을 별도로 확인하십시오.

## 버전 호환과 검증 범위

- 새 배포 메시지에는 파일별 `download_url`이 필요합니다. 기존 발행자의 메시지를 정리하고 CLI·API·Agent를 함께 갱신하십시오. 오래된 캐시는 새 CLI로 다시 다운로드합니다. 큐에 보관되는 서명 URL은 만료 전까지 비밀 정보로 다루십시오.
- [검증 워크플로](.github/workflows/verify.yml)에는 Linux와 Windows의 빌드·시험, Go 레이스 검사, Linux 호환 스택 배포, 패키지 생성·설치 검증이 등록돼 있습니다.
- macOS arm64와 Ubuntu 24.04 x86_64에서 로컬 통합 시험 및 배포 시나리오를 검증했습니다. Ubuntu 24.04의 DEB와 Fedora 44의 RPM은 각각 별도 가상 머신에서 설치, 서비스 재시작, 재설치, 재부팅 후 자동 시작, 제거 후 설정 보존을 확인했습니다. Ubuntu에서는 첫 적용 도중 전원을 차단한 뒤 같은 디스크에서 복구해 원래 요청의 성공 보고를 확인했습니다.
- Windows용 CLI·API와 MSI로 설치한 Agent를 함께 실행해 배포·설정·재시작·재적용·제거를 Wine에서 확인했습니다. 네이티브 MSVC 빌드, Windows 서비스와 설치 권한은 [커밋별 CI 결과](https://github.com/ngee044/yirang-rollout/actions/workflows/verify.yml)에서 확인하십시오. 실제 AWS IAM·TLS와 물리 기기 재부팅은 별도 검증 대상입니다.

공통 C++ 모듈은 [RolloutKit](RolloutKit), 통합 시험과 샘플 프로그램은 [tests/e2e](tests/e2e)에 있습니다.

### 라이선스

프로젝트 본체에는 [MIT 라이선스](LICENSE)가 적용됩니다. CLI와 Agent가 사용하는 [CppToolkit 라이선스](https://github.com/ngee044/CppToolkit/blob/fa32d37701f1bcda3422f61d5962844d055854c7/LICENSE)는 상업적 사용에 저자의 사전 서면 동의를 요구합니다. 상업적 사용 전 해당 동의를 확인하십시오. DEB와 RPM은 `/usr/share/doc/yirang-agent/copyright`에, MSI는 설치 폴더의 `LICENSE`와 `THIRD-PARTY-NOTICES.txt`에 해당 고지를 포함합니다.
