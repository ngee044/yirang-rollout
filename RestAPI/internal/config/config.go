package config

import (
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/netip"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

type DeviceQueue struct {
	SenderID string `json:"sender_id,omitempty"`
	Name     string `json:"name"`
	URL      string `json:"url"`
	Group    string `json:"group"`
}

type Config struct {
	BindAddress string

	Port            int
	ReadTimeout     time.Duration
	WriteTimeout    time.Duration
	RequestTimeout  time.Duration
	ShutdownTimeout time.Duration

	AWSRegion   string
	AWSEndpoint string

	DeviceQueues      []DeviceQueue
	ResultQueueURL    string
	ResultHistoryPath string

	ResultBatchSize int

	ResultWaitSeconds int32
}

func Load() (*Config, error) {
	port, err := envInt("PORT", 8080)
	if err != nil {
		return nil, err
	}
	readTimeout, err := envSeconds("READ_TIMEOUT_SECONDS", 15)
	if err != nil {
		return nil, err
	}
	writeTimeout, err := envSeconds("WRITE_TIMEOUT_SECONDS", 30)
	if err != nil {
		return nil, err
	}
	requestTimeout, err := envSeconds("REQUEST_TIMEOUT_SECONDS", 20)
	if err != nil {
		return nil, err
	}
	shutdownTimeout, err := envSeconds("SHUTDOWN_TIMEOUT_SECONDS", 10)
	if err != nil {
		return nil, err
	}
	batchSize, err := envInt("RESULT_BATCH_SIZE", 10)
	if err != nil {
		return nil, err
	}
	waitSeconds, err := envInt("RESULT_WAIT_SECONDS", 1)
	if err != nil {
		return nil, err
	}
	queues, err := parseDeviceQueues(os.Getenv("DEVICE_QUEUES"))
	if err != nil {
		return nil, err
	}

	resultQueue := os.Getenv("RESULT_QUEUE_URL")
	historyPath := os.Getenv("RESULT_HISTORY_PATH")
	if historyPath == "" {
		base, err := os.UserConfigDir()
		if err != nil {
			return nil, fmt.Errorf("set RESULT_HISTORY_PATH: %w", err)
		}
		identity := sha256.Sum256([]byte(os.Getenv("AWS_ENDPOINT_URL") + "\n" + resultQueue))
		historyPath = filepath.Join(base, "yirang-rollout", fmt.Sprintf("results-%x.json", identity))
	}

	cfg := &Config{
		ResultHistoryPath: historyPath,
		BindAddress:       envString("BIND_ADDRESS", "127.0.0.1"),
		Port:              port,
		ReadTimeout:       readTimeout,
		WriteTimeout:      writeTimeout,
		RequestTimeout:    requestTimeout,
		ShutdownTimeout:   shutdownTimeout,
		AWSRegion:         envString("AWS_REGION", "us-east-1"),
		AWSEndpoint:       os.Getenv("AWS_ENDPOINT_URL"),
		DeviceQueues:      queues,
		ResultQueueURL:    resultQueue,
		ResultBatchSize:   batchSize,
		ResultWaitSeconds: int32(waitSeconds),
	}

	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	return cfg, nil
}

func (c *Config) Validate() error {
	if c.Port < 1 || c.Port > 65535 {
		return fmt.Errorf("PORT must be within 1-65535, got %d", c.Port)
	}
	if c.BindAddress == "" {
		return errors.New(`BIND_ADDRESS must not be empty: use "127.0.0.1" for local-only or "0.0.0.0" to expose deliberately`)
	}
	if len(c.DeviceQueues) == 0 {
		return errors.New("DEVICE_QUEUES is required: the API has no queue to publish to")
	}

	names := make(map[string]struct{}, len(c.DeviceQueues))
	urls := make(map[string]struct{}, len(c.DeviceQueues))
	senders := make(map[string]struct{})
	for index, queue := range c.DeviceQueues {
		if queue.Name == "" {
			return fmt.Errorf("DEVICE_QUEUES[%d].name is required", index)
		}
		if queue.URL == "" {
			return fmt.Errorf("DEVICE_QUEUES[%d].url is required", index)
		}
		if _, duplicated := names[queue.Name]; duplicated {
			return fmt.Errorf("DEVICE_QUEUES[%d].name %q is duplicated: a delivery report would be ambiguous", index, queue.Name)
		}
		if _, duplicated := urls[queue.URL]; duplicated {
			return fmt.Errorf("DEVICE_QUEUES[%d].url %q is duplicated", index, queue.URL)
		}
		if queue.SenderID != "" {
			if strings.ContainsAny(queue.SenderID, " \r\n\t:") {
				return fmt.Errorf("DEVICE_QUEUES[%d].sender_id must be an IAM principal ID without a session name", index)
			}
			if _, duplicated := senders[queue.SenderID]; duplicated {
				return fmt.Errorf("DEVICE_QUEUES[%d].sender_id is duplicated", index)
			}
			senders[queue.SenderID] = struct{}{}
		}
		names[queue.Name] = struct{}{}
		urls[queue.URL] = struct{}{}
	}

	if len(senders) != 0 && len(senders) != len(c.DeviceQueues) {
		return errors.New("DEVICE_QUEUES must specify sender_id on every queue when sender verification is enabled")
	}

	if c.ResultQueueURL != "" {
		if _, clash := urls[c.ResultQueueURL]; clash {
			return fmt.Errorf("RESULT_QUEUE_URL %q is also a device queue: draining results would delete pending commands", c.ResultQueueURL)
		}
	}

	if c.ResultBatchSize < 1 || c.ResultBatchSize > 10 {
		return fmt.Errorf("RESULT_BATCH_SIZE must be within 1-10, got %d", c.ResultBatchSize)
	}
	if c.ResultWaitSeconds < 0 || c.ResultWaitSeconds > 20 {
		return fmt.Errorf("RESULT_WAIT_SECONDS must be within 0-20, got %d", c.ResultWaitSeconds)
	}
	return nil
}

func (c *Config) QueuesForGroup(group string) []DeviceQueue {
	if group == "" {
		return c.DeviceQueues
	}

	matched := make([]DeviceQueue, 0, len(c.DeviceQueues))
	for _, queue := range c.DeviceQueues {
		if queue.Group == group {
			matched = append(matched, queue)
		}
	}
	return matched
}

func parseDeviceQueues(raw string) ([]DeviceQueue, error) {
	if raw == "" {
		return nil, nil
	}

	var queues []DeviceQueue
	decoder := json.NewDecoder(strings.NewReader(raw))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(&queues); err != nil {
		return nil, fmt.Errorf("DEVICE_QUEUES must be a JSON array of {name,url,group,sender_id}: %w", err)
	}
	if decoder.Decode(new(any)) != io.EOF {
		return nil, errors.New("unexpected data after DEVICE_QUEUES array")
	}
	return queues, nil
}

func envString(key, fallback string) string {
	if value := os.Getenv(key); value != "" {
		return value
	}
	return fallback
}

func envInt(key string, fallback int) (int, error) {
	raw := os.Getenv(key)
	if raw == "" {
		return fallback, nil
	}

	value, err := strconv.Atoi(raw)
	if err != nil {
		return 0, fmt.Errorf("%s must be an integer, got %q", key, raw)
	}
	return value, nil
}

func envSeconds(key string, fallback int) (time.Duration, error) {
	value, err := envInt(key, fallback)
	if err != nil {
		return 0, err
	}
	if value < 1 {
		return 0, fmt.Errorf("%s must be at least 1 second, got %d", key, value)
	}
	return time.Duration(value) * time.Second, nil
}

func (c *Config) IsLoopback() bool {
	address, err := netip.ParseAddr(c.BindAddress)
	if err != nil {
		return strings.EqualFold(c.BindAddress, "localhost")
	}
	return address.IsLoopback()
}
