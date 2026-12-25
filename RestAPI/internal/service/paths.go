package service

import (
	"strings"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"
)

func validRequestID(id string) bool {
	if len(id) == 0 || len(id) > 96 {
		return false
	}
	for _, c := range id {
		if !(c >= 'A' && c <= 'Z' || c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '_' || c == '-') {
			return false
		}
	}
	return true
}

func validateReleaseID(id string) error {
	normalized := strings.ToLower(id)
	if !validSegment(id) || normalized == ".agent.lock" || strings.HasPrefix(normalized, ".staging-") || strings.HasPrefix(normalized, ".retired-") {
		return apierr.BadRequest("release_id must be a valid, non-reserved filename")
	}
	return nil
}

func validRelativePath(path string) bool {
	for segment := range strings.SplitSeq(path, "/") {
		normalized := strings.ToLower(segment)
		if !validSegment(segment) || normalized == ".yirang-checksums.json" || normalized == ".yirang-checksums.json.tmp" {
			return false
		}
	}
	return true
}

func validSegment(value string) bool {
	if value == "" || strings.HasSuffix(value, ".") || strings.HasSuffix(value, " ") || strings.ContainsAny(value, ":<>\"/\\|?*") {
		return false
	}
	for _, c := range value {
		if c < 32 {
			return false
		}
	}
	stem, _, _ := strings.Cut(strings.ToLower(value), ".")
	switch stem {
	case "con", "prn", "aux", "nul":
		return false
	}
	if strings.HasPrefix(stem, "com") || strings.HasPrefix(stem, "lpt") {
		suffix := stem[3:]
		if (len(suffix) == 1 && suffix[0] >= '1' && suffix[0] <= '9') || suffix == "¹" || suffix == "²" || suffix == "³" {
			return false
		}
	}
	return true
}
