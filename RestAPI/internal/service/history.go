package service

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"time"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
)

const resultRetention = 120 * 24 * time.Hour

type ResultQuery struct {
	View     string
	DeviceID string
	Limit    int
	Offset   int
}

type resultRecord struct {
	SenderID  string        `json:"sender_id,omitempty"`
	MessageID string        `json:"message_id"`
	Report    models.Report `json:"report"`
}

type resultHistory struct {
	senders map[string]string
	mu      sync.Mutex
	path    string
	records []resultRecord
}

func (h *resultHistory) trusted(record resultRecord) bool {
	return len(h.senders) == 0 || (record.SenderID != "" && h.senders[record.Report.DeviceID] == record.SenderID)
}

func (h *resultHistory) load() error {
	if h.records != nil {
		return nil
	}
	if h.path == "" {
		return errors.New("result history path is empty")
	}
	data, err := os.ReadFile(h.path)
	if errors.Is(err, os.ErrNotExist) {
		h.records = []resultRecord{}
		return nil
	}
	if err != nil {
		return err
	}
	var records []resultRecord
	if err := json.Unmarshal(data, &records); err != nil {
		return err
	}
	if records == nil {
		return errors.New("invalid result history")
	}
	for _, record := range records {
		if record.Report.ReceivedAt.IsZero() || record.Report.DeviceID == "" {
			return errors.New("invalid result history record")
		}
	}
	h.records = records
	return nil
}

func (h *resultHistory) save(records []resultRecord) error {
	root := filepath.Dir(h.path)
	if err := os.MkdirAll(root, 0700); err != nil {
		return err
	}
	f, err := os.CreateTemp(root, ".yirang-results-*")
	if err != nil {
		return err
	}
	name := f.Name()
	defer os.Remove(name)
	if err = json.NewEncoder(f).Encode(records); err == nil {
		err = f.Sync()
	}
	closeErr := f.Close()
	if err != nil {
		return err
	}
	if closeErr != nil {
		return closeErr
	}
	if err := os.Rename(name, h.path); err != nil {
		return err
	}
	if runtime.GOOS != "windows" {
		dir, err := os.Open(root)
		if err != nil {
			return err
		}
		defer dir.Close()
		if err := dir.Sync(); err != nil {
			return err
		}
	}
	return nil
}

func (h *resultHistory) update(now time.Time, incoming []resultRecord) ([]models.Report, error) {
	if err := h.load(); err != nil {
		return nil, err
	}
	oldest := now.Add(-resultRetention)
	seen := make(map[string]bool, len(h.records)+len(incoming))
	next := make([]resultRecord, 0, len(h.records)+len(incoming))
	fresh := make([]models.Report, 0, len(incoming))
	for _, entry := range h.records {
		if !entry.Report.ReceivedAt.After(oldest) {
			continue
		}
		seen[entry.MessageID] = true
		next = append(next, entry)
	}
	for _, entry := range incoming {
		if entry.MessageID != "" && seen[entry.MessageID] {
			continue
		}
		seen[entry.MessageID] = true
		entry.Report.ReceivedAt = now.UTC()
		next = append(next, entry)
		fresh = append(fresh, entry.Report)
	}
	if len(fresh) > 0 || len(next) != len(h.records) {
		if err := h.save(next); err != nil {
			h.records = nil
			return nil, fmt.Errorf("persist results: %w", err)
		}
		h.records = next
	}
	return fresh, nil
}

func (h *resultHistory) latestReports() map[string]int {
	type request struct{ device, command, id string }
	outcomes := make(map[request]bool)
	latest := make(map[string]int)
	for i, record := range h.records {
		if !h.trusted(record) {
			continue
		}
		report := record.Report
		if report.Command != models.CommandCurrentStatus && report.RequestID != "" {
			key := request{report.DeviceID, report.Command, report.RequestID}
			if success, seen := outcomes[key]; seen && (success || !report.Success) {
				continue
			}
			outcomes[key] = report.Success
		}
		latest[report.DeviceID] = i
	}
	return latest
}

func (s *Service) StoredResults(ctx context.Context, q ResultQuery) (*ResultBatch, error) {
	if (q.View != "latest" && q.View != "history") || q.Limit < 1 || q.Limit > 1000 || q.Offset < 0 {
		return nil, apierr.BadRequest("expected view latest or history, limit 1-1000 and non-negative offset")
	}
	s.history.mu.Lock()
	defer s.history.mu.Unlock()
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if _, err := s.history.update(time.Now(), nil); err != nil {
		return nil, apierr.Internal(err, "cannot read result history")
	}
	batch := &ResultBatch{Reports: make([]models.Report, 0)}
	var latest map[string]int
	if q.View == "latest" {
		latest = s.history.latestReports()
	}
	for i := len(s.history.records) - 1; i >= 0; i-- {
		record := s.history.records[i]
		if !s.history.trusted(record) {
			continue
		}
		report := record.Report
		if q.DeviceID != "" && q.DeviceID != report.DeviceID {
			continue
		}
		if latest != nil && latest[report.DeviceID] != i {
			continue
		}
		if q.Offset > 0 {
			q.Offset--
			continue
		}
		if len(batch.Reports) == q.Limit {
			batch.More = true
			break
		}
		batch.Reports = append(batch.Reports, report)
	}
	batch.Count = len(batch.Reports)
	return batch, nil
}
