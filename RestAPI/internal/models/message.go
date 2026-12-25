package models

import (
	"encoding/json"
	"slices"
	"time"
)

type AgentMessage struct {
	Command string `json:"command"`

	Payload json.RawMessage `json:"payload"`

	TargetGroup string `json:"target_group,omitempty"`

	ReplyQueueURL string `json:"reply_queue_url,omitempty"`
}

const (
	CommandDownloadVersion     = "download_version"
	CommandApplyVersion        = "apply_version"
	CommandCurrentStatus       = "current_status"
	CommandCleanOldVersion     = "clean_old_version"
	CommandRollbackVersion     = "rollback_version"
	CommandUpdateConfiguration = "update_configuration"
	CommandRestartService      = "restart_service"
	CommandRebootDevice        = "reboot_device"
)

var supportedCommands = []string{
	CommandDownloadVersion,
	CommandApplyVersion,
	CommandCurrentStatus,
	CommandCleanOldVersion,
	CommandRollbackVersion,
	CommandUpdateConfiguration,
	CommandRestartService,
	CommandRebootDevice,
}

func SupportedCommands() []string { return slices.Clone(supportedCommands) }

func IsSupportedCommand(command string) bool { return slices.Contains(supportedCommands, command) }

type Artifact struct {
	DownloadURL string `json:"download_url"`
	InstallPath string `json:"install_path"`
	SHA256      string `json:"sha256"`
	SizeBytes   uint64 `json:"size_bytes,omitempty"`
}

type DownloadPayload struct {
	ReleaseID string     `json:"release_id"`
	Artifacts []Artifact `json:"artifacts"`
}

type VersionPayload struct {
	ReleaseID string `json:"release_id"`
}

type ConfigurationPayload struct {
	Path   string          `json:"path"`
	Values json.RawMessage `json:"values"`
}

type Report struct {
	ReceivedAt time.Time `json:"received_at,omitzero"`
	RequestID  string    `json:"request_id,omitempty"`
	DeviceID   string    `json:"device_id"`
	Group      string    `json:"group"`
	Command    string    `json:"command"`
	Success    bool      `json:"success"`
	Detail     string    `json:"detail"`
}
