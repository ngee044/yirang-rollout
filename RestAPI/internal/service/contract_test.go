package service

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"slices"
	"strings"
	"testing"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
)

func TestSharedCommandAndPathContract(t *testing.T) {
	input, err := os.ReadFile("../../../tests/contract.json")
	if err != nil {
		t.Fatal(err)
	}
	var cases map[string][]string
	if err := json.Unmarshal(input, &cases); err != nil {
		t.Fatal(err)
	}
	if !slices.Equal(models.SupportedCommands(), cases["commands"]) {
		t.Fatalf("command contract differs: %v", models.SupportedCommands())
	}
	for _, pair := range cases["conflict_pairs"] {
		first, second, ok := strings.Cut(pair, "|")
		if !ok {
			t.Fatal(pair)
		}
		request := validDeploy()
		request.Artifacts = append(request.Artifacts, request.Artifacts[0])
		request.Artifacts[0].InstallPath = first
		request.Artifacts[1].InstallPath = second
		svc, publisher, _ := newService(t, fleet(1))
		if _, err := svc.Deploy(context.Background(), request); !errors.Is(err, apierr.ErrBadRequest) || len(publisher.sent) != 0 {
			t.Errorf("accepted conflicting paths %q: %v", pair, err)
		}
	}
	for _, group := range []string{"valid", "invalid"} {
		valid := group == "valid"
		for _, id := range cases[group+"_ids"] {
			if (validateReleaseID(id) == nil) != valid {
				t.Errorf("release_id %q, want valid=%t", id, valid)
			}
			for _, command := range []string{models.CommandApplyVersion, models.CommandRollbackVersion} {
				svc, publisher, _ := newService(t, fleet(1))
				payload, _ := json.Marshal(models.VersionPayload{ReleaseID: id})
				_, err := svc.Command(context.Background(), CommandRequest{Command: command, Payload: payload})
				if (err == nil) != valid || (len(publisher.sent) > 0) != valid {
					t.Errorf("%s(%q) = %v, want valid=%t", command, id, err, valid)
				}
			}
		}
		for _, path := range cases[group+"_paths"] {
			if validRelativePath(path) != valid {
				t.Errorf("path %q, want valid=%t", path, valid)
			}
		}
		for _, integer := range cases[group+"_integers"] {
			if oversizedInteger(integer) == valid {
				t.Errorf("integer %s, want valid=%t", integer, valid)
			}
		}
	}
}

func TestCommandAssignsOneRequestIDPerFanoutAndAcceptsRetries(t *testing.T) {
	svc, publisher, _ := newService(t, fleet(2))
	result, err := svc.Command(context.Background(), CommandRequest{Command: models.CommandRestartService})
	if err != nil || !validRequestID(result.RequestID) {
		t.Fatalf("result=%+v, err=%v", result, err)
	}
	for _, body := range publisher.sent {
		var got struct {
			Payload struct {
				RequestID string `json:"request_id"`
			} `json:"payload"`
		}
		if err := json.Unmarshal([]byte(body), &got); err != nil || got.Payload.RequestID != result.RequestID {
			t.Fatalf("fanout request id mismatch, envelope=%s", body)
		}
	}
	retry, err := svc.Command(context.Background(), CommandRequest{Command: models.CommandRestartService, Payload: json.RawMessage(`{"request_id":"` + result.RequestID + `"}`)})
	if err != nil || retry.RequestID != result.RequestID {
		t.Fatalf("retry lost id: %+v %v", retry, err)
	}
	next, err := svc.Command(context.Background(), CommandRequest{Command: models.CommandRestartService})
	if err != nil || next.RequestID == result.RequestID {
		t.Fatalf("new command reused id: %+v %v", next, err)
	}
}

func TestCommandRejectsInvalidRequestIDs(t *testing.T) {
	for _, id := range []string{"", "bad id", "../../path", strings.Repeat("a", 97)} {
		svc, publisher, _ := newService(t, fleet(1))
		data, _ := json.Marshal(map[string]string{"request_id": id})
		_, err := svc.Command(context.Background(), CommandRequest{Command: models.CommandRebootDevice, Payload: data})
		if !errors.Is(err, apierr.ErrBadRequest) || len(publisher.sent) != 0 {
			t.Errorf("id=%q, err=%v", id, err)
		}
	}
}

func TestCommandsUseTheExactKeysReadByTheAgent(t *testing.T) {
	for _, tc := range []struct{ command, data string }{
		{models.CommandApplyVersion, `{"RELEASE_ID":"v1"}`},
		{models.CommandRollbackVersion, `{"release_ID":"v1"}`},
		{models.CommandUpdateConfiguration, `{"Path":"app.json","values":{}}`},
		{models.CommandUpdateConfiguration, `{"path":"app.json","VALUES":{}}`},
		{models.CommandUpdateConfiguration, `{"path":"app.json","values":null,"VALUES":{}}`},
		{models.CommandRestartService, `{"REQUEST_ID":"retry"}`},
		{models.CommandRestartService, `{"request_id":"one","Request_ID":"two"}`},
		{models.CommandRestartService, `{"request_id":"one","request_id":"two"}`},
	} {
		svc, publisher, _ := newService(t, fleet(1))
		_, err := svc.Command(context.Background(), CommandRequest{Command: tc.command, Payload: json.RawMessage(tc.data)})
		if !errors.Is(err, apierr.ErrBadRequest) || len(publisher.sent) != 0 {
			t.Errorf("invalid fields for %s: %s, %v", tc.command, tc.data, err)
		}
	}
}
