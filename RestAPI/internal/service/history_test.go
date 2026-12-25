package service

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
	"time"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/queue"
)

func TestResultsPersistBeforeDeleteAndDeduplicateAcrossRestart(t *testing.T) {
	cfg := fleet(2)
	svc, _, rx := newService(t, cfg)
	rx.messages = []queue.Message{
		{ID: "1", Body: `{"device_id":"one","command":"apply_version","success":true,"request_id":"a"}`},
		{ID: "2", Body: `{"device_id":"two","command":"current_status","success":true}`},
		{ID: "3", Body: `{"device_id":"one","command":"restart_service","success":false}`},
	}
	rx.deleteErr = errors.New("ack failed")
	batch, err := svc.Results(context.Background())
	if err != nil || batch.Count != 3 || batch.Reports[0].ReceivedAt.IsZero() {
		t.Fatalf("collect: %+v %v", batch, err)
	}
	info, err := os.Stat(cfg.ResultHistoryPath)
	if err != nil {
		t.Fatal(err)
	}
	if runtime.GOOS != "windows" && info.Mode().Perm()&0077 != 0 {
		t.Errorf("mode %o", info.Mode().Perm())
	}

	resumed, _, next := newService(t, cfg)
	next.messages = rx.messages
	dup, err := resumed.Results(context.Background())
	if err != nil || dup.Count != 0 || len(next.deleted) != 3 {
		t.Fatalf("replay: %+v %v", dup, err)
	}
	latest, err := resumed.StoredResults(context.Background(), ResultQuery{View: "latest", Limit: 10})
	if err != nil || latest.Count != 2 || latest.Reports[0].DeviceID != "one" || latest.Reports[0].Success || latest.Reports[1].DeviceID != "two" {
		t.Fatalf("latest: %+v %v", latest, err)
	}
	past, err := resumed.StoredResults(context.Background(), ResultQuery{View: "history", DeviceID: "one", Limit: 1})
	if err != nil || past.Count != 1 || !past.More || past.Reports[0].Command != "restart_service" {
		t.Fatalf("history: %+v %v", past, err)
	}
	past, err = resumed.StoredResults(context.Background(), ResultQuery{View: "history", DeviceID: "one", Limit: 1, Offset: 1})
	if err != nil || past.Count != 1 || past.More || past.Reports[0].RequestID != "a" {
		t.Fatalf("page 2: %+v %v", past, err)
	}
}

func TestResultHistoryPrunesExpiredRecordsOnRead(t *testing.T) {
	cfg := fleet(1)
	svc, _, _ := newService(t, cfg)
	now := time.Now().UTC()
	if _, err := svc.history.update(now.Add(-resultRetention), []resultRecord{{MessageID: "old", Report: models.Report{DeviceID: "one"}}}); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(cfg.ResultHistoryPath)
	if err != nil || len(before) <= 3 {
		t.Fatalf("missing persisted history: %v", err)
	}
	resumed, _, _ := newService(t, cfg)
	batch, err := resumed.StoredResults(context.Background(), ResultQuery{View: "history", Limit: 1})
	if err != nil || batch.Count != 0 {
		t.Fatalf("expired results: %+v %v", batch, err)
	}
	after, err := os.ReadFile(cfg.ResultHistoryPath)
	if err != nil || string(after) != "[]\n" {
		t.Fatalf("expired results left on disk: %s %v", after, err)
	}
}

func TestResultHistoryStorageFailureNeverAcknowledges(t *testing.T) {
	for _, corrupt := range []bool{false, true} {
		cfg := fleet(1)
		root := t.TempDir()
		path := filepath.Join(root, "broken")
		if err := os.WriteFile(path, []byte("{"), 0600); err != nil {
			t.Fatal(err)
		}
		cfg.ResultHistoryPath = path
		if !corrupt {
			cfg.ResultHistoryPath = filepath.Join(path, "results.json")
		}
		svc, _, rx := newService(t, cfg)
		rx.messages = []queue.Message{{ID: "a", Body: `{"device_id":"one","success":true}`}}
		_, err := svc.Results(context.Background())
		if !errors.Is(err, apierr.ErrInternal) || len(rx.deleted) != 0 {
			t.Fatalf("persist failure: %v deleted=%v", err, rx.deleted)
		}
		data, err := os.ReadFile(path)
		if err != nil || string(data) != "{" {
			t.Fatalf("overwrote damaged file: %v", err)
		}
	}
}

func TestConcurrentHistoryQueriesRemainConsistent(t *testing.T) {
	svc, _, rx := newService(t, fleet(1))
	rx.messages = []queue.Message{{ID: "a", Body: `{"device_id":"one","success":true}`}}
	var readers sync.WaitGroup
	for range 8 {
		readers.Add(1)
		go func() {
			defer readers.Done()
			for range 20 {
				batch, err := svc.StoredResults(context.Background(), ResultQuery{View: "history", Limit: 10})
				if err != nil || batch.Count > 1 {
					t.Errorf("concurrent history: %+v %v", batch, err)
				}
			}
		}()
	}
	for range 5 {
		if _, err := svc.Results(context.Background()); err != nil {
			t.Fatal(err)
		}
	}
	readers.Wait()
	data, err := os.ReadFile(svc.cfg.ResultHistoryPath)
	if err != nil || !json.Valid(data) {
		t.Fatalf("history is not valid JSON: %v", err)
	}
}

func TestLateReportsPreserveLatestAndAcceptEventualSuccess(t *testing.T) {
	ctx := context.Background()
	cfg := fleet(2)
	svc, _, rx := newService(t, cfg)
	rx.messages = []queue.Message{
		{ID: "1", Body: `{"device_id":"one","command":"apply_version","request_id":"v1","success":true}`},
		{ID: "2", Body: `{"device_id":"one","command":"apply_version","request_id":"v2","success":true}`},
		{ID: "3", Body: `{"device_id":"two","command":"apply_version","request_id":"v1","success":false}`},
	}
	if _, err := svc.Results(ctx); err != nil {
		t.Fatal(err)
	}
	resumed, _, next := newService(t, cfg)
	next.messages = []queue.Message{
		{ID: "4", Body: rx.messages[0].Body},
		{ID: "5", Body: `{"device_id":"two","command":"apply_version","request_id":"v1","success":true}`},
		{ID: "6", Body: rx.messages[2].Body},
	}
	if _, err := resumed.Results(ctx); err != nil {
		t.Fatal(err)
	}
	latest, err := resumed.StoredResults(ctx, ResultQuery{View: "latest", Limit: 10})
	if err != nil || latest.Count != 2 || !latest.Reports[0].Success || latest.Reports[0].DeviceID != "two" || latest.Reports[1].RequestID != "v2" {
		t.Fatalf("latest: %+v %v", latest, err)
	}
	history, err := resumed.StoredResults(ctx, ResultQuery{View: "history", Limit: 10})
	if err != nil || history.Count != 6 {
		t.Fatalf("history: %+v %v", history, err)
	}
}

func TestResultsVerifySenderBeforeStoringOrShowingReports(t *testing.T) {
	cfg := fleet(2)
	const first = `{"device_id":"pc-000","command":"current_status","success":true}`
	const second = `{"device_id":"pc-001","command":"current_status","success":true}`
	legacy, _, rx := newService(t, cfg)
	rx.messages = []queue.Message{{ID: "legacy", Body: first}}
	if batch, err := legacy.Results(context.Background()); err != nil || batch.Count != 1 {
		t.Fatalf("unrestricted receiver: %v", err)
	}
	cfg.DeviceQueues[0].SenderID = "ROLE1"
	cfg.DeviceQueues[1].SenderID = "USER2"
	svc, _, rx := newService(t, cfg)
	rx.messages = []queue.Message{
		{ID: "a", SenderID: "ROLE1:kiosk", Body: first},
		{ID: "b", SenderID: "USER2", Body: second},
		{ID: "c", SenderID: "USER2", Body: first},
		{ID: "d", SenderID: "ROLE10:other", Body: first},
		{ID: "e", Body: `{"device_id":"pc-000","command":"current_status","success":true,"sender_id":"ROLE1"}`},
		{ID: "f", SenderID: "USER2", Body: `{"device_id":"unknown","command":"current_status","success":true}`},
	}
	batch, err := svc.Results(context.Background())
	if err != nil || batch.Count != 2 || batch.Skipped != 4 || len(rx.deleted) != 6 {
		t.Fatalf("unexpected verified batch: %+v, %v", batch, err)
	}
	if len(svc.history.records) != 3 {
		t.Fatal("untrusted results must not be persisted")
	}
	cfg.DeviceQueues[0].SenderID = "ROTATED"
	reopened, _, _ := newService(t, cfg)
	for _, view := range []string{"history", "latest"} {
		stored, err := reopened.StoredResults(context.Background(), ResultQuery{View: view, Limit: 10})
		if err != nil || stored.Count != 1 || stored.Reports[0].DeviceID != "pc-001" {
			t.Fatalf("unexpected %s after role rotation: %+v, %v", view, stored, err)
		}
	}
}

func TestLatestRepeatsStatusEvenWithTheSameRequestID(t *testing.T) {
	svc, _, rx := newService(t, fleet(1))
	rx.messages = []queue.Message{
		{ID: "1", Body: `{"device_id":"one","command":"current_status","request_id":"probe","success":true,"detail":"old"}`},
		{ID: "2", Body: `{"device_id":"one","command":"current_status","request_id":"probe","success":true,"detail":"new"}`},
	}
	ctx := context.Background()
	if _, err := svc.Results(ctx); err != nil {
		t.Fatal(err)
	}
	latest, err := svc.StoredResults(ctx, ResultQuery{View: "latest", Limit: 10})
	if err != nil || latest.Count != 1 || latest.Reports[0].Detail != "new" {
		t.Fatalf("latest: %+v, %v", latest, err)
	}
}
