package service

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/json"
	"io"
	"log/slog"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/config"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/queue"
)

const maxConcurrentSends = 8
const maxMessageBytes = 1 << 20
const maxEnvelopeDepth = 32

type Publisher interface {
	Send(ctx context.Context, queueURL, body string) (string, error)
}

type Receiver interface {
	Receive(ctx context.Context, queueURL string, max, waitSeconds int32) ([]queue.Message, error)
	Delete(ctx context.Context, queueURL string, messages []queue.Message) error
}

type DeployRequest struct {
	RequestID RequestID         `json:"request_id,omitempty"`
	ReleaseID string            `json:"release_id"`
	Group     TargetGroup       `json:"group"`
	Artifacts []models.Artifact `json:"artifacts"`
}

type CommandRequest struct {
	Command string          `json:"command"`
	Group   TargetGroup     `json:"group"`
	Payload json.RawMessage `json:"payload"`
}

type Delivery struct {
	Queue     string `json:"queue"`
	QueueURL  string `json:"queue_url"`
	MessageID string `json:"message_id,omitempty"`
	Error     string `json:"error,omitempty"`
}

type PublishResult struct {
	RequestID  string     `json:"request_id,omitempty"`
	Command    string     `json:"command"`
	ReleaseID  string     `json:"release_id,omitempty"`
	Targeted   int        `json:"targeted"`
	Published  int        `json:"published"`
	Deliveries []Delivery `json:"deliveries"`
}

type ResultBatch struct {
	More    bool            `json:"more,omitempty"`
	Count   int             `json:"count"`
	Reports []models.Report `json:"reports"`

	Skipped int `json:"skipped,omitempty"`
}

type Service struct {
	history   resultHistory
	cfg       *config.Config
	publisher Publisher
	receiver  Receiver
	logger    *slog.Logger
}

func New(cfg *config.Config, publisher Publisher, receiver Receiver, logger *slog.Logger) *Service {
	senders := make(map[string]string)
	for _, device := range cfg.DeviceQueues {
		if device.SenderID != "" {
			senders[device.Name] = device.SenderID
		}
	}
	return &Service{history: resultHistory{path: cfg.ResultHistoryPath, senders: senders}, cfg: cfg, publisher: publisher, receiver: receiver, logger: logger}
}

func (s *Service) Deploy(ctx context.Context, request DeployRequest) (*PublishResult, error) {
	payload, err := downloadPayload(request.ReleaseID, request.Artifacts)
	if err != nil {
		return nil, err
	}

	s.logger.Info("publishing deployment", "component", "RestAPI", "release_id", request.ReleaseID, "stage", "publish")
	result, err := s.publish(ctx, models.CommandDownloadVersion, string(request.Group), payload, string(request.RequestID))
	if err != nil {
		return nil, err
	}
	result.ReleaseID = request.ReleaseID
	return result, nil
}

type commandFields map[string]json.RawMessage

func parseCommandFields(payload json.RawMessage) (commandFields, error) {
	fields := make(commandFields)
	if len(payload) == 0 {
		return fields, nil
	}
	decoder := json.NewDecoder(bytes.NewReader(payload))
	if token, err := decoder.Token(); err != nil || token != json.Delim('{') || !json.Valid(payload) {
		return nil, apierr.BadRequest("payload must be a JSON object")
	}
	for decoder.More() {
		token, err := decoder.Token()
		name, ok := token.(string)
		if err != nil || !ok {
			return nil, apierr.BadRequest("invalid payload field")
		}
		if strings.EqualFold(name, "request_id") && name != "request_id" {
			return nil, apierr.BadRequest("payload.request_id must be lowercase")
		}
		if _, exists := fields[name]; exists {
			return nil, apierr.BadRequest("duplicate payload field %q", name)
		}
		var value json.RawMessage
		if err := decoder.Decode(&value); err != nil {
			return nil, apierr.BadRequest("invalid payload field %q", name)
		}
		fields[name] = value
	}
	return fields, nil
}

func downloadPayload(releaseID string, artifacts []models.Artifact) (commandFields, error) {
	if len(artifacts) == 0 {
		return nil, apierr.BadRequest("artifacts must not be empty")
	}

	if err := validateReleaseID(releaseID); err != nil {
		return nil, err
	}
	seen := make(map[string]bool, len(artifacts))
	directories := make(map[string]bool)
	normalized := make([]models.Artifact, len(artifacts))
	for index, artifact := range artifacts {
		if !validRelativePath(artifact.InstallPath) {
			return nil, apierr.BadRequest("artifacts[%d].install_path must be a valid release-relative path", index)
		}
		name := strings.ToLower(artifact.InstallPath)
		if seen[name] || directories[name] {
			return nil, apierr.BadRequest("duplicate install_path in artifacts[%d]", index)
		}
		for end := range name {
			if name[end] == '/' {
				if seen[name[:end]] {
					return nil, apierr.BadRequest("file conflicts with directory in artifacts[%d]", index)
				}
				directories[name[:end]] = true
			}
		}
		seen[name] = true

		location, err := url.Parse(artifact.DownloadURL)
		if err != nil || location.Hostname() == "" || location.User != nil || location.Fragment != "" || (location.Scheme != "https" && location.Scheme != "http") {
			return nil, apierr.BadRequest("artifacts[%d].download_url must be an absolute HTTP(S) URL", index)
		}
		query := location.Query()
		if query.Get("X-Amz-Signature") == "" || query.Get("X-Amz-Date") == "" || query.Get("X-Amz-Expires") == "" {
			return nil, apierr.BadRequest("artifacts[%d].download_url must be presigned", index)
		}

		if !isSHA256(artifact.SHA256) {
			return nil, apierr.BadRequest("artifacts[%d].sha256 must be 64 hexadecimal characters", index)
		}

		normalized[index] = artifact
		normalized[index].SHA256 = strings.ToLower(artifact.SHA256)
	}

	encoded, err := json.Marshal(normalized)
	if err != nil {
		return nil, apierr.Internal(err, "cannot encode download payload")
	}

	id, _ := json.Marshal(releaseID)
	return commandFields{"release_id": id, "artifacts": encoded}, nil
}

func (s *Service) Command(ctx context.Context, request CommandRequest) (*PublishResult, error) {
	if !models.IsSupportedCommand(request.Command) {
		return nil, apierr.Unsupported(request.Command)
	}

	fields, err := parseCommandFields(request.Payload)
	if err != nil {
		return nil, err
	}
	var requestID RequestID
	if rawID, ok := fields["request_id"]; ok {
		if err := json.Unmarshal(rawID, &requestID); err != nil {
			return nil, err
		}
	}

	switch request.Command {
	case models.CommandDownloadVersion:
		var download models.DownloadPayload
		if json.Unmarshal(fields["release_id"], &download.ReleaseID) != nil || json.Unmarshal(fields["artifacts"], &download.Artifacts) != nil {
			return nil, apierr.BadRequest("download_version payload must be an object with release_id and artifacts")
		}

		validated, err := downloadPayload(download.ReleaseID, download.Artifacts)
		if err != nil {
			return nil, err
		}
		fields = validated

	case models.CommandApplyVersion, models.CommandRollbackVersion:
		var version models.VersionPayload
		if err := json.Unmarshal(fields["release_id"], &version.ReleaseID); err != nil || version.ReleaseID == "" {
			return nil, apierr.BadRequest("%s requires payload.release_id", request.Command)
		}
		if err := validateReleaseID(version.ReleaseID); err != nil {
			return nil, err
		}

	case models.CommandUpdateConfiguration:
		var configuration models.ConfigurationPayload
		configuration.Values = fields["values"]
		if err := json.Unmarshal(fields["path"], &configuration.Path); err != nil {
			return nil, apierr.BadRequest("update_configuration payload must be an object with path and values")
		}

		if !validRelativePath(configuration.Path) {
			return nil, apierr.BadRequest("payload.path must be a valid release-relative path")
		}

		var values map[string]json.RawMessage
		if json.Unmarshal(configuration.Values, &values) != nil || values == nil {
			return nil, apierr.BadRequest("update_configuration requires payload.values as a JSON object")
		}
	}

	return s.publish(ctx, request.Command, string(request.Group), fields, string(requestID))
}

func (s *Service) publish(ctx context.Context, command, group string, fields commandFields, requestID string) (*PublishResult, error) {
	targets := s.cfg.QueuesForGroup(group)
	if len(targets) == 0 {
		return nil, apierr.NoTargets(group)
	}

	if requestID != "" && !validRequestID(requestID) {
		return nil, apierr.BadRequest("request_id must contain 1-96 ASCII letters, digits, underscores or hyphens")
	}
	if command != models.CommandCurrentStatus {
		if requestID == "" {
			requestID = rand.Text()
		}
		fields["request_id"], _ = json.Marshal(requestID)
	}
	payload, err := json.Marshal(fields)
	if err != nil {
		return nil, apierr.Internal(err, "cannot encode command payload")
	}
	body, err := json.Marshal(models.AgentMessage{
		Command:       command,
		Payload:       payload,
		TargetGroup:   group,
		ReplyQueueURL: s.cfg.ResultQueueURL,
	})
	if err != nil {
		return nil, apierr.Internal(err, "cannot encode agent message")
	}

	if len(body) > maxMessageBytes {
		return nil, apierr.MessageTooLarge(maxMessageBytes)
	}

	if err := validateEnvelope(body); err != nil {
		return nil, err
	}

	deliveries := make([]Delivery, len(targets))
	slots := make(chan struct{}, min(maxConcurrentSends, len(targets)))

	var waiter sync.WaitGroup
	for index, target := range targets {
		waiter.Add(1)
		go func() {
			defer waiter.Done()

			slots <- struct{}{}
			defer func() { <-slots }()

			delivery := Delivery{Queue: target.Name, QueueURL: target.URL}
			messageID, sendErr := s.publisher.Send(ctx, target.URL, string(body))
			if sendErr != nil {
				delivery.Error = sendErr.Error()
			} else {
				delivery.MessageID = messageID
			}
			deliveries[index] = delivery
		}()
	}
	waiter.Wait()

	result := &PublishResult{RequestID: requestID, Command: command, Targeted: len(targets), Deliveries: deliveries}
	for _, delivery := range deliveries {
		if delivery.Error == "" {
			result.Published++
			continue
		}
		s.logger.Error("publish failed", "command", command, "queue", delivery.Queue, "error", delivery.Error)
	}

	if result.Published == 0 {
		return nil, apierr.AllTargetsFailed(result.Targeted, requestID)
	}

	return result, nil
}

func (s *Service) Results(ctx context.Context) (*ResultBatch, error) {
	if s.cfg.ResultQueueURL == "" {
		return nil, apierr.NoResultQueue()
	}

	messages, err := s.receiver.Receive(ctx, s.cfg.ResultQueueURL, int32(s.cfg.ResultBatchSize), s.cfg.ResultWaitSeconds)
	if err != nil {
		return nil, apierr.Internal(err, "cannot receive from the result queue")
	}

	batch := &ResultBatch{}
	records := make([]resultRecord, 0, len(messages))
	for _, message := range messages {
		var incoming struct {
			models.Report
			Success *bool `json:"success"`
		}
		if decodeErr := json.Unmarshal([]byte(message.Body), &incoming); decodeErr != nil || incoming.DeviceID == "" || incoming.Success == nil {
			batch.Skipped++
			s.logger.Warn("undecodable result message", "message_id", message.ID, "error", decodeErr)
			continue
		}
		sender, _, _ := strings.Cut(message.SenderID, ":")
		incoming.Report.Success = *incoming.Success
		record := resultRecord{MessageID: message.ID, SenderID: sender, Report: incoming.Report}
		if !s.history.trusted(record) {
			batch.Skipped++
			s.logger.Warn("unexpected SQS sender for result", "message_id", message.ID)
			continue
		}
		records = append(records, record)
	}
	s.history.mu.Lock()
	batch.Reports, err = s.history.update(time.Now(), records)
	s.history.mu.Unlock()
	if err != nil {
		return nil, apierr.Internal(err, "cannot persist received results")
	}
	batch.Count = len(batch.Reports)

	if deleteErr := s.receiver.Delete(ctx, s.cfg.ResultQueueURL, messages); deleteErr != nil {
		s.logger.Error("cannot acknowledge result messages", "count", len(messages), "error", deleteErr)
	}

	return batch, nil
}

func isSHA256(value string) bool {
	if len(value) != 64 {
		return false
	}
	for _, character := range value {
		switch {
		case character >= '0' && character <= '9':
		case character >= 'a' && character <= 'f':
		case character >= 'A' && character <= 'F':
		default:
			return false
		}
	}
	return true
}

type TargetGroup string

func (g *TargetGroup) UnmarshalJSON(data []byte) error {
	var group *string
	if err := json.Unmarshal(data, &group); err != nil {
		return err
	}
	if group == nil || strings.ContainsRune(*group, '\x00') {
		return apierr.BadRequest("group must be a string without null bytes")
	}
	*g = TargetGroup(*group)
	return nil
}

type RequestID string

func (id *RequestID) UnmarshalJSON(data []byte) error {
	var value string
	if err := json.Unmarshal(data, &value); err != nil || !validRequestID(value) {
		return apierr.BadRequest("request_id must contain 1-96 ASCII letters, digits, underscores or hyphens")
	}
	*id = RequestID(value)
	return nil
}

func validateEnvelope(body []byte) error {
	decoder := json.NewDecoder(bytes.NewReader(body))
	decoder.UseNumber()
	depth := 0
	for {
		token, err := decoder.Token()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return apierr.BadRequest("invalid command envelope")
		}
		if number, ok := token.(json.Number); ok && oversizedInteger(number.String()) {
			return apierr.BadRequest("command envelope contains an integer that does not fit in 64 bits")
		}
		switch token {
		case json.Delim('{'), json.Delim('['):
			depth++
			if depth > maxEnvelopeDepth {
				return apierr.BadRequest("command envelope exceeds %d levels of nesting", maxEnvelopeDepth)
			}
		case json.Delim('}'), json.Delim(']'):
			depth--
		}
	}
}

func oversizedInteger(number string) bool {
	if strings.ContainsAny(number, ".eE") {
		return false
	}
	_, signedErr := strconv.ParseInt(number, 10, 64)
	_, unsignedErr := strconv.ParseUint(number, 10, 64)
	return signedErr != nil && unsignedErr != nil
}
