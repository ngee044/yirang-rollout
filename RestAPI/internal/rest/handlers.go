package rest

import (
	"net/http"
	"net/url"
	"strconv"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/apierr"

	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/models"
	"github.com/hyunkyu/yirang-rollout/RestAPI/internal/service"
)

func (s *Server) liveness(w http.ResponseWriter, _ *http.Request) {
	writeData(s.logger, w, http.StatusOK, map[string]any{"status": "ok"})
}

func (s *Server) readiness(w http.ResponseWriter, _ *http.Request) {
	writeData(s.logger, w, http.StatusOK, map[string]any{
		"device_queues":    len(s.cfg.DeviceQueues),
		"result_queue_set": s.cfg.ResultQueueURL != "",
	})
}

func (s *Server) deploy(w http.ResponseWriter, r *http.Request) {
	request, err := decodeJSON[service.DeployRequest](w, r)
	if err != nil {
		writeError(s.logger, w, r, err)
		return
	}

	result, err := s.svc.Deploy(r.Context(), request)
	if err != nil {
		writeError(s.logger, w, r, err)
		return
	}

	writeData(s.logger, w, http.StatusAccepted, result)
}

func (s *Server) command(w http.ResponseWriter, r *http.Request) {
	request, err := decodeJSON[service.CommandRequest](w, r)
	if err != nil {
		writeError(s.logger, w, r, err)
		return
	}

	result, err := s.svc.Command(r.Context(), request)
	if err != nil {
		writeError(s.logger, w, r, err)
		return
	}

	writeData(s.logger, w, http.StatusAccepted, result)
}

func (s *Server) commands(w http.ResponseWriter, _ *http.Request) {
	writeData(s.logger, w, http.StatusOK, map[string]any{"commands": models.SupportedCommands()})
}

func (s *Server) results(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		w.Header().Set("Allow", http.MethodGet)
		writeJSON(s.logger, w, http.StatusMethodNotAllowed, envelope{
			Success: false,
			Error:   &errorBody{Code: "METHOD_NOT_ALLOWED", Message: r.URL.Path + " accepts GET"},
		})
		return
	}

	var batch *service.ResultBatch
	var err error
	if r.URL.RawQuery == "" {
		batch, err = s.svc.Results(r.Context())
	} else {
		var query service.ResultQuery
		query, err = parseResultQuery(r.URL.RawQuery)
		if err == nil {
			batch, err = s.svc.StoredResults(r.Context(), query)
		}
	}
	if err != nil {
		writeError(s.logger, w, r, err)
		return
	}

	writeData(s.logger, w, http.StatusOK, batch)
}

func parseResultQuery(raw string) (service.ResultQuery, error) {
	q := service.ResultQuery{Limit: 100}
	params, err := url.ParseQuery(raw)
	if err != nil {
		return q, apierr.BadRequest("invalid results query")
	}
	for key, values := range params {
		if len(values) != 1 {
			return q, apierr.BadRequest("duplicate results parameter %q", key)
		}
		switch key {
		case "view":
			q.View = values[0]
		case "device_id":
			q.DeviceID = values[0]
		case "limit":
			q.Limit, err = strconv.Atoi(values[0])
		case "offset":
			q.Offset, err = strconv.Atoi(values[0])
		default:
			return q, apierr.BadRequest("unknown results parameter %q", key)
		}
		if err != nil {
			return q, apierr.BadRequest("invalid results parameter %q", key)
		}
	}
	if q.View != "latest" && q.View != "history" {
		return q, apierr.BadRequest("view must be latest or history")
	}
	return q, nil
}
