package rest

import (
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/config"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/service"
)

type stubService struct {
	result *service.PublishResult
	batch  *service.ResultBatch
	err    error

	deployed     *service.DeployRequest
	panics       bool
	resultCalls  int
	commandCalls int
}

func (s *stubService) Deploy(_ context.Context, request service.DeployRequest) (*service.PublishResult, error) {
	if s.panics {
		panic("boom")
	}
	s.deployed = &request
	return s.result, s.err
}

func (s *stubService) Command(context.Context, service.CommandRequest) (*service.PublishResult, error) {
	s.commandCalls++
	return s.result, s.err
}

func (s *stubService) Results(context.Context) (*service.ResultBatch, error) {
	s.resultCalls++
	return s.batch, s.err
}

func (s *stubService) StoredResults(context.Context, service.ResultQuery) (*service.ResultBatch, error) {
	return s.batch, s.err
}

func newTestHandler(svc *stubService) http.Handler {
	cfg := &config.Config{
		DeviceQueues:   []config.DeviceQueue{{Name: "pc-001", URL: "https://sqs.test/pc-001", Group: "kiosk"}},
		ResultQueueURL: "https://sqs.test/results",
		BindAddress:    "127.0.0.1",
		RequestTimeout: 5 * 1e9,
	}
	return NewHandler(cfg, svc, slog.New(slog.NewTextHandler(io.Discard, nil)))
}

func call(t *testing.T, handler http.Handler, method, path, body string) *httptest.ResponseRecorder {
	t.Helper()

	request := httptest.NewRequest(method, path, strings.NewReader(body))
	if method == http.MethodPost {
		request.Header.Set("Content-Type", "application/json")
	}

	recorder := httptest.NewRecorder()
	handler.ServeHTTP(recorder, request)
	return recorder
}

func decodeEnvelope(t *testing.T, recorder *httptest.ResponseRecorder) envelope {
	t.Helper()

	var decoded envelope
	if err := json.Unmarshal(recorder.Body.Bytes(), &decoded); err != nil {
		t.Fatalf("response is not an envelope: %v (%s)", err, recorder.Body.String())
	}
	return decoded
}

func TestDeployAnswers202(t *testing.T) {
	svc := &stubService{result: &service.PublishResult{Command: models.CommandDownloadVersion, Targeted: 2, Published: 2}}

	recorder := call(t, newTestHandler(svc), http.MethodPost, "/api/v1/deployments",
		`{"release_id":"rel_1","group":"kiosk","artifacts":[{"install_path":"bin/app","sha256":"aa"}]}`)

	if recorder.Code != http.StatusAccepted {
		t.Fatalf("status = %d, want 202 (%s)", recorder.Code, recorder.Body.String())
	}
	if got := recorder.Header().Get("Content-Type"); !strings.HasPrefix(got, "application/json") {
		t.Errorf("Content-Type = %q", got)
	}
	if svc.deployed == nil || svc.deployed.ReleaseID != "rel_1" {
		t.Error("the request did not reach the service intact")
	}
}

func TestDeployRejectsUnknownField(t *testing.T) {
	recorder := call(t, newTestHandler(&stubService{}), http.MethodPost, "/api/v1/deployments",
		`{"release_id":"rel_1","artifact":[]}`)

	if recorder.Code != http.StatusBadRequest {
		t.Fatalf("status = %d, want 400", recorder.Code)
	}
	if decodeEnvelope(t, recorder).Error.Code != apierr.CodeBadRequest {
		t.Errorf("unexpected error body: %s", recorder.Body.String())
	}
}

func TestDeployRejectsMalformedAndEmptyBodies(t *testing.T) {
	tests := map[string]string{
		"not json":      `{ not json`,
		"empty body":    ``,
		"two documents": `{"release_id":"a"}{"release_id":"b"}`,
		"wrong type":    `{"release_id":123}`,
		"array not obj": `[]`,
	}

	for name, body := range tests {
		t.Run(name, func(t *testing.T) {
			recorder := call(t, newTestHandler(&stubService{}), http.MethodPost, "/api/v1/deployments", body)

			if recorder.Code != http.StatusBadRequest {
				t.Fatalf("status = %d, want 400 (%s)", recorder.Code, recorder.Body.String())
			}
		})
	}
}

func TestDeployRejectsOversizedBody(t *testing.T) {
	body := `{"release_id":"` + strings.Repeat("a", maxRequestBytes+1) + `"}`

	recorder := call(t, newTestHandler(&stubService{}), http.MethodPost, "/api/v1/deployments", body)

	if recorder.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("status = %d, want 413 (%s)", recorder.Code, recorder.Body.String())
	}
}

func TestWriteEndpointsValidateTheEntireBody(t *testing.T) {
	endpoints := []struct {
		path string
		body string
	}{
		{"/api/v1/deployments", `{"release_id":"rel_1"}`},
		{"/api/v1/commands", `{"command":"current_status"}`},
	}

	for _, endpoint := range endpoints {
		t.Run(endpoint.path, func(t *testing.T) {
			tests := []struct {
				name   string
				suffix string
				status int
			}{
				{"closing bracket", "]", http.StatusBadRequest},
				{"closing brace", "}", http.StatusBadRequest},
				{"invalid garbage", "invalid", http.StatusBadRequest},
				{"second object", "{}", http.StatusBadRequest},
				{"oversized whitespace", strings.Repeat(" ", maxRequestBytes), http.StatusRequestEntityTooLarge},
				{"trailing whitespace", " \t\r\n", http.StatusAccepted},
				{"whitespace at limit", strings.Repeat(" ", maxRequestBytes-len(endpoint.body)), http.StatusAccepted},
			}

			for _, test := range tests {
				t.Run(test.name, func(t *testing.T) {
					svc := &stubService{result: &service.PublishResult{}}
					recorder := call(t, newTestHandler(svc), http.MethodPost, endpoint.path, endpoint.body+test.suffix)

					if recorder.Code != test.status {
						t.Fatalf("status = %d, want %d (%s)", recorder.Code, test.status, recorder.Body.String())
					}
					called := svc.deployed != nil || svc.commandCalls != 0
					if called != (test.status == http.StatusAccepted) {
						t.Errorf("service called = %t, accepted = %t", called, test.status == http.StatusAccepted)
					}
				})
			}
		})
	}
}

func TestWriteEndpointsRejectBodiesThatAreNotUTF8(t *testing.T) {
	bodies := map[string]string{
		"/api/v1/deployments": "{\"release_id\":\"rel_\xb0\xa1\"}",
		"/api/v1/commands":    "{\"command\":\"update_configuration\",\"payload\":{\"path\":\"app.json\",\"values\":{\"title\":\"\xb0\xa1\"}}}",
	}

	for path, body := range bodies {
		t.Run(path, func(t *testing.T) {
			svc := &stubService{result: &service.PublishResult{}}
			recorder := call(t, newTestHandler(svc), http.MethodPost, path, body)

			if recorder.Code != http.StatusBadRequest || decodeEnvelope(t, recorder).Error.Code != apierr.CodeBadRequest {
				t.Fatalf("status = %d, want 400 (%s)", recorder.Code, recorder.Body.String())
			}
			if svc.deployed != nil || svc.commandCalls != 0 {
				t.Error("an unreadable body must not reach the service")
			}
		})
	}
}

type unansweredPublisher struct {
	bodies chan string
}

func (p unansweredPublisher) Send(ctx context.Context, _, body string) (string, error) {
	p.bodies <- body
	<-ctx.Done()
	return "", ctx.Err()
}

func TestUnconfirmedPublishReturnsTheRequestIDForASafeRetry(t *testing.T) {
	cfg := &config.Config{
		DeviceQueues:   []config.DeviceQueue{{Name: "pc-001", URL: "https://sqs.test/pc-001", Group: "kiosk"}},
		RequestTimeout: 20 * time.Millisecond,
	}
	logger := slog.New(slog.NewTextHandler(io.Discard, nil))
	publisher := unansweredPublisher{bodies: make(chan string, 1)}
	handler := NewHandler(cfg, service.New(cfg, publisher, nil, logger), logger)
	publish := func(body string) (*errorBody, string) {
		recorder := call(t, handler, http.MethodPost, "/api/v1/commands", body)
		if recorder.Code != http.StatusBadGateway {
			t.Fatalf("status = %d, want 502 (%s)", recorder.Code, recorder.Body.String())
		}
		var message struct {
			Payload struct {
				RequestID string `json:"request_id"`
			} `json:"payload"`
		}
		if err := json.Unmarshal([]byte(<-publisher.bodies), &message); err != nil {
			t.Fatalf("published body is not an envelope: %v", err)
		}
		return decodeEnvelope(t, recorder).Error, message.Payload.RequestID
	}

	failure, sent := publish(`{"command":"restart_service"}`)
	if sent == "" || failure.RequestID != sent || !strings.Contains(failure.Message, sent) {
		t.Fatalf("the queue may hold request_id %q but the caller was told %+v", sent, failure)
	}
	if failure.Code != apierr.CodePublishFailed || strings.Contains(failure.Message, "no queue accepted") {
		t.Errorf("an unconfirmed publish must not be described as refused: %+v", failure)
	}

	retried, resent := publish(`{"command":"restart_service","payload":{"request_id":"` + sent + `"}}`)
	if resent != sent || retried.RequestID != sent {
		t.Errorf("the retry used request_id %q and answered %q, want %q", resent, retried.RequestID, sent)
	}

	if status, id := publish(`{"command":"current_status"}`); id != "" || status.RequestID != "" {
		t.Errorf("a status query has no request_id to repeat: %q, %+v", id, status)
	}
}

func TestServiceErrorKeepsItsStatusAndCode(t *testing.T) {
	tests := []struct {
		err    error
		status int
		code   string
	}{
		{apierr.Unsupported("no_such"), http.StatusBadRequest, apierr.CodeUnsupported},
		{apierr.NoTargets("warehouse"), http.StatusNotFound, apierr.CodeNoTargets},
		{apierr.NoResultQueue(), http.StatusServiceUnavailable, apierr.CodeNoResultQueue},
		{apierr.Internal(io.EOF, "queue unreachable"), http.StatusInternalServerError, apierr.CodeInternal},
	}

	for _, test := range tests {
		t.Run(test.code, func(t *testing.T) {
			recorder := call(t, newTestHandler(&stubService{err: test.err}), http.MethodPost, "/api/v1/commands",
				`{"command":"current_status"}`)

			if recorder.Code != test.status {
				t.Fatalf("status = %d, want %d", recorder.Code, test.status)
			}

			decoded := decodeEnvelope(t, recorder)
			if decoded.Success {
				t.Error("an error response must not claim success")
			}
			if decoded.Error.Code != test.code {
				t.Errorf("code = %q, want %q", decoded.Error.Code, test.code)
			}
		})
	}
}

func TestInternalErrorDoesNotLeakItsCause(t *testing.T) {
	svc := &stubService{err: apierr.Internal(io.EOF, "cannot reach sqs at https://internal.host/queue")}

	recorder := call(t, newTestHandler(svc), http.MethodGet, "/api/v1/results", "")

	if strings.Contains(recorder.Body.String(), "internal.host") {
		t.Errorf("the response leaked an internal detail: %s", recorder.Body.String())
	}
}

func TestCommandsListsWhatTheAgentHandles(t *testing.T) {
	recorder := call(t, newTestHandler(&stubService{}), http.MethodGet, "/api/v1/commands", "")

	if recorder.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", recorder.Code)
	}
	for _, command := range models.SupportedCommands() {
		if !strings.Contains(recorder.Body.String(), command) {
			t.Errorf("%q is missing from %s", command, recorder.Body.String())
		}
	}
}

func TestResultsReturnsTheBatch(t *testing.T) {
	svc := &stubService{batch: &service.ResultBatch{
		Count:   1,
		Reports: []models.Report{{DeviceID: "pc-001", Success: true}},
	}}

	recorder := call(t, newTestHandler(svc), http.MethodGet, "/api/v1/results", "")

	if recorder.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", recorder.Code)
	}
	if !strings.Contains(recorder.Body.String(), "pc-001") {
		t.Errorf("the report is missing from %s", recorder.Body.String())
	}
	if svc.resultCalls != 1 {
		t.Errorf("Results calls = %d, want 1", svc.resultCalls)
	}
}

func TestResultsRejectsNonGetWithoutConsumingBatch(t *testing.T) {
	for _, method := range []string{http.MethodHead, http.MethodPost, http.MethodDelete} {
		t.Run(method, func(t *testing.T) {
			svc := &stubService{batch: &service.ResultBatch{Count: 1}}
			recorder := call(t, newTestHandler(svc), method, "/api/v1/results", "")

			if recorder.Code != http.StatusMethodNotAllowed {
				t.Errorf("status = %d, want 405", recorder.Code)
			}
			if allowed := recorder.Header().Get("Allow"); allowed != http.MethodGet {
				t.Errorf("Allow = %q, want GET", allowed)
			}
			if svc.resultCalls != 0 {
				t.Errorf("Results calls = %d, want 0", svc.resultCalls)
			}
		})
	}
}

func TestHealthEndpoints(t *testing.T) {
	handler := newTestHandler(&stubService{})

	for _, path := range []string{"/healthz", "/readyz"} {
		t.Run(path, func(t *testing.T) {
			recorder := call(t, handler, http.MethodGet, path, "")

			if recorder.Code != http.StatusOK {
				t.Fatalf("status = %d, want 200", recorder.Code)
			}
			if !decodeEnvelope(t, recorder).Success {
				t.Error("a healthy probe should report success")
			}
		})
	}
}

func TestWrongMethodIsRejected(t *testing.T) {
	recorder := call(t, newTestHandler(&stubService{}), http.MethodDelete, "/api/v1/deployments", "")

	if recorder.Code != http.StatusMethodNotAllowed {
		t.Fatalf("status = %d, want 405", recorder.Code)
	}
}

func TestUnknownPathIsJSON(t *testing.T) {
	recorder := call(t, newTestHandler(&stubService{}), http.MethodGet, "/api/v1/nope", "")

	if recorder.Code != http.StatusNotFound {
		t.Fatalf("status = %d, want 404", recorder.Code)
	}
	if decodeEnvelope(t, recorder).Error.Code != "NOT_FOUND" {
		t.Errorf("unexpected body: %s", recorder.Body.String())
	}
}

func TestPanicBecomesA500(t *testing.T) {
	recorder := call(t, newTestHandler(&stubService{panics: true}), http.MethodPost, "/api/v1/deployments", `{"release_id":"a"}`)

	if recorder.Code != http.StatusInternalServerError {
		t.Fatalf("status = %d, want 500", recorder.Code)
	}
	if decodeEnvelope(t, recorder).Success {
		t.Error("a recovered panic must not report success")
	}
}

func TestWriteEndpointsRejectBrowserFormPosts(t *testing.T) {
	handler := newTestHandler(&stubService{})

	for _, contentType := range []string{"text/plain", "application/x-www-form-urlencoded", "multipart/form-data; boundary=x", ""} {
		name := contentType
		if name == "" {
			name = "(none)"
		}

		t.Run(name, func(t *testing.T) {
			request := httptest.NewRequest(http.MethodPost, "/api/v1/commands", strings.NewReader(`{"command":"clean_old_version"}`))
			if contentType != "" {
				request.Header.Set("Content-Type", contentType)
			}

			recorder := httptest.NewRecorder()
			handler.ServeHTTP(recorder, request)

			if recorder.Code != http.StatusUnsupportedMediaType {
				t.Fatalf("status = %d, want 415 (%s)", recorder.Code, recorder.Body.String())
			}
			if decodeEnvelope(t, recorder).Error.Code != apierr.CodeUnsupportedMedia {
				t.Errorf("unexpected body: %s", recorder.Body.String())
			}
		})
	}
}

func TestJSONContentTypeAcceptsParameters(t *testing.T) {
	request := httptest.NewRequest(http.MethodPost, "/api/v1/commands", strings.NewReader(`{"command":"current_status"}`))
	request.Header.Set("Content-Type", "application/json; charset=utf-8")

	recorder := httptest.NewRecorder()
	newTestHandler(&stubService{result: &service.PublishResult{}}).ServeHTTP(recorder, request)

	if recorder.Code != http.StatusAccepted {
		t.Fatalf("status = %d, want 202 (%s)", recorder.Code, recorder.Body.String())
	}
}

func TestPathNormalizationRedirectKeepsItsLocation(t *testing.T) {
	handler := newTestHandler(&stubService{})

	request := httptest.NewRequest(http.MethodGet, "/api/v1//results", nil)
	recorder := httptest.NewRecorder()
	handler.ServeHTTP(recorder, request)

	if recorder.Code < 300 || recorder.Code >= 400 {
		t.Skipf("이 Go 버전은 %d 로 답한다 — 리다이렉트 경로가 아니다", recorder.Code)
	}
	if recorder.Header().Get("Location") == "" {
		t.Fatalf("리다이렉트에 Location 이 없다: %d %s", recorder.Code, recorder.Body.String())
	}
}

type countingPublisher struct {
	calls int
}

func (p *countingPublisher) Send(context.Context, string, string) (string, error) {
	p.calls++
	return "sent", nil
}

func TestUpdateConfigurationPublishesOnlyObjects(t *testing.T) {
	cfg := &config.Config{
		DeviceQueues:   []config.DeviceQueue{{Name: "pc-001", URL: "https://sqs.test/pc-001"}},
		RequestTimeout: 5 * 1e9,
	}
	logger := slog.New(slog.NewTextHandler(io.Discard, nil))
	for _, tc := range []struct {
		name   string
		values string
		status int
		calls  int
	}{
		{"missing", "", http.StatusBadRequest, 0},
		{"null", `,"values":null`, http.StatusBadRequest, 0},
		{"array", `,"values":[]`, http.StatusBadRequest, 0},
		{"scalar", `,"values":42`, http.StatusBadRequest, 0},
		{"empty object", `,"values":{}`, http.StatusAccepted, 1},
		{"nested object", `,"values":{"app":{"port":80}}`, http.StatusAccepted, 1},
	} {
		t.Run(tc.name, func(t *testing.T) {
			publisher := &countingPublisher{}
			handler := NewHandler(cfg, service.New(cfg, publisher, nil, logger), logger)
			body := `{"command":"update_configuration","payload":{"path":"app.json"` + tc.values + `}}`
			response := call(t, handler, http.MethodPost, "/api/v1/commands", body)
			if response.Code != tc.status || publisher.calls != tc.calls {
				t.Fatalf("status = %d, sends = %d, response = %s", response.Code, publisher.calls, response.Body.String())
			}
			if tc.status == http.StatusBadRequest && decodeEnvelope(t, response).Error.Code != apierr.CodeBadRequest {
				t.Error("expected BAD_REQUEST")
			}
		})
	}
}

func TestHistoryViewsDoNotConsumeMessages(t *testing.T) {
	svc := &stubService{batch: &service.ResultBatch{}}
	handler := newTestHandler(svc)
	for _, query := range []string{"view=latest", "view=history&device_id=pc-1&limit=1&offset=2"} {
		if r := call(t, handler, http.MethodGet, "/api/v1/results?"+query, ""); r.Code != http.StatusOK {
			t.Errorf("%s: %s", query, r.Body.String())
		}
	}
	for _, query := range []string{"view=invalid", "view=history&view=latest", "limit=1", "view=latest&bad=1", "view=history&offset=none"} {
		if r := call(t, handler, http.MethodGet, "/api/v1/results?"+query, ""); r.Code != http.StatusBadRequest {
			t.Errorf("%s: %s", query, r.Body.String())
		}
	}
	if svc.resultCalls != 0 {
		t.Fatalf("history triggered %d live polls", svc.resultCalls)
	}
}

func TestInvalidGroupCannotFallBackToTheWholeFleet(t *testing.T) {
	for _, path := range []string{"/api/v1/commands", "/api/v1/deployments"} {
		for _, value := range []string{"null", "42", `"kiosk\u0000"`, `"kiosk","group":""`, `"kiosk","GROUP":""`, `"","g\u0072oup":"kiosk"`} {
			stub := &stubService{}
			response := call(t, newTestHandler(stub), http.MethodPost, path, `{"group":`+value+"}")
			if response.Code != http.StatusBadRequest || stub.deployed != nil || stub.commandCalls != 0 {
				t.Fatalf("group %s circulated on %s, HTTP %d", value, path, response.Code)
			}
		}
	}
}

func TestDeployRejectsExplicitInvalidRequestID(t *testing.T) {
	for _, value := range []string{"null", `""`, `"bad id"`, "42"} {
		stub := &stubService{}
		response := call(t, newTestHandler(stub), http.MethodPost, "/api/v1/deployments", `{"request_id":`+value+"}")
		if response.Code != http.StatusBadRequest || stub.deployed != nil {
			t.Fatalf("request_id %s reached deployment, HTTP %d", value, response.Code)
		}
	}
}
